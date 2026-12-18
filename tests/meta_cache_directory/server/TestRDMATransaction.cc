#include <array>
#include <folly/ScopeGuard.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <vector>

#include "common/net/Client.h"
#include "fdb/FDBTransaction.h"
#include "meta_cache_directory/client/Writer.h"
#include "meta_cache_directory/server/DirectoryShard.h"
#include "meta_cache_directory/server/MetaCacheDirectoryService.h"
#include "tests/GtestHelpers.h"
#include "tests/common/kv/fdb/FDBTestBase.h"
#include "tests/meta_cache_directory/common/ControlTestHelpers.h"
#include "tests/meta_cache_directory/common/DirectoryTestHelpers.h"
#include "tests/meta_cache_directory/common/RdmaTestHelpers.h"
#include "tests/meta_cache_directory/common/WriterTestHelpers.h"

namespace hf3fs::meta_cache_directory::test {

class TestRDMATransaction : public CacheFDBTestBase {
 protected:
  void SetUp() override {
    CacheFDBTestBase::SetUp();
    if (HasFatalFailure() || IsSkipped()) return;
    auto started = rdma_.start();
    if (!started) GTEST_SKIP() << started.error().describe();
  }

  RdmaTestEnvironment rdma_;
};

TEST_F(TestRDMATransaction, RpcRegistersFdbCommitsAndRdmaReadsPublishedVersions) {
  const auto config = rdma_.serverConfig();
  net::Server server(config);
  ASSERT_OK(server.setup());
  // Keep the registered table alive until server sockets and services drain.
  auto state = server::DirectoryShard::create(net::AddressList::from(server.groups().front()->addressList()), {0});
  ASSERT_OK(state);
  const auto descriptor = (*state)->descriptor(0);
  server::MetaCacheDirectoryService::ShardMap shards;
  shards.emplace(descriptor.shard, *state);
  ASSERT_OK(server.addSerdeService(std::make_unique<server::MetaCacheDirectoryService>(std::move(shards)), true));
  for (const auto &device : net::IBDevice::all())
    EXPECT_TRUE(descriptor.memory.getRkey(device->id()).has_value()) << device->name();
  const auto prefix = "unittest.cache-rdma." + Uuid::random().toHexString() + "/";
  auto store = ControlStore::forTesting(db_, 5_s, 10_s);
  SCOPE_EXIT {
    auto retired = folly::coro::blockingWait(store.retireUnconfirmed(descriptor));
    EXPECT_TRUE(retired) << retired.error().describe();
    server.stopAndJoin();
  };
  ASSERT_OK(folly::coro::blockingWait(activate(store, descriptor)));
  ASSERT_OK(server.start());
  net::Client::Config clientConfig;
  net::Client client(clientConfig);
  ASSERT_OK(client.start());
  client::RpcDirectory directory(client);
  client::ControlView permits(store);
  ASSERT_OK(folly::coro::blockingWait(permits.refresh()));
  client::Writer earlier(directory, permits), later(directory, permits);

  folly::coro::blockingWait([&]() -> CoTask<void> {
    // Clients discover the descriptor from the FDB control record, not from an RPC:
    // the same record carries the mode that authorizes registering with it.
    auto observed = co_await store.read(descriptor.shard);
    CO_ASSERT_OK(observed);
    CO_ASSERT_TRUE(observed->has_value());
    EXPECT_EQ((*observed)->descriptor, descriptor);
    CO_ASSERT_OK(co_await probeOne(directory, descriptor));
    auto stale = descriptor;
    stale.instanceId = Uuid::random();
    CO_ASSERT_ERROR(co_await probeOne(directory, stale), StatusCode::kInvalidArg);
    const AttemptId rejected{Uuid::random(), 1};
    CO_ASSERT_ERROR(co_await beginOne(directory, stale, rejected, {0}), RPCCode::kRequestRefused);
    auto untouched = co_await readWord(directory, descriptor, 0);
    CO_ASSERT_OK(untouched);
    EXPECT_EQ(*untouched, 0);

    const std::array dependencies{inShard(Dependency::point(prefix + "entry-a")),
                                  inShard(Dependency::point(prefix + "entry-b"))};
    const auto buckets = Dependency::buckets(dependencies);
    kv::FDBTransaction first{kv::fdb::Transaction(db_)};
    for (const auto &dependency : dependencies) CO_ASSERT_OK(co_await first.set(dependency.key, "first"));
    // Delay this attempt's completion explicitly while another writer commits.
    auto earlierAttempt = co_await earlier.prepare(first, dependencies);
    CO_ASSERT_OK(earlierAttempt);
    const auto firstCommit = co_await first.commit();
    CO_ASSERT_OK(firstCommit);
    const auto firstVersion = uint64_t(first.getCommittedVersion());
    {
      const auto locked = co_await readOne(directory, descriptor, buckets);
      CO_ASSERT_OK(locked);
      EXPECT_EQ(locked->size(), buckets.size());
      for (auto word : *locked) EXPECT_EQ(word, kLocked) << "An attempt stays locked until its completion";
    }

    kv::FDBTransaction second{kv::fdb::Transaction(db_)};
    for (const auto &dependency : dependencies) CO_ASSERT_OK(co_await second.set(dependency.key, "second"));
    const auto secondCommit = co_await commitWith(later, second, dependencies);
    EXPECT_TRUE(secondCommit.commitStatus.isOK()) << secondCommit.commitStatus.describe();
    EXPECT_EQ(secondCommit.outcome, CommitOutcome::Committed);
    CO_ASSERT_TRUE(secondCommit.version.has_value());
    EXPECT_GT(*secondCommit.version, firstVersion);
    {
      const auto locked = co_await readOne(directory, descriptor, buckets);
      CO_ASSERT_OK(locked);
      EXPECT_EQ(locked->size(), buckets.size());
      for (auto word : *locked) EXPECT_EQ(word, kLocked) << "The earlier registration must retain its writer count";
    }
    EXPECT_EQ(co_await earlier.complete(std::move(*earlierAttempt), first, firstCommit), CommitOutcome::Committed);
    {
      const auto published = co_await readOne(directory, descriptor, buckets);
      CO_ASSERT_OK(published);
      EXPECT_EQ(published->size(), buckets.size());
      for (auto word : *published)
        EXPECT_EQ(word, *secondCommit.version) << "Late finish cannot regress the version upper bound";
    }
    kv::FDBTransaction reader{kv::fdb::Transaction(db_)};
    for (const auto &dependency : dependencies) {
      const auto value = co_await reader.get(dependency.key);
      CO_ASSERT_OK(value);
      CO_ASSERT_TRUE(value->has_value());
      EXPECT_EQ(**value, "second");
    }
    CO_ASSERT_OK(co_await store.drain(descriptor));
    const auto bypass = co_await store.deactivate(descriptor);
    CO_ASSERT_OK(bypass);
    EXPECT_EQ(bypass->mode, Control::Mode::Bypass);
    co_await earlier.stop();
    co_await later.stop();
  }());
}

TEST_F(TestRDMATransaction, BatchRegistersAndFinishesEveryServedShardIndependently) {
  const auto config = rdma_.serverConfig();
  net::Server server(config);
  ASSERT_OK(server.setup());
  // One instance serves two logical shards, so a batch can address both.
  auto state = server::DirectoryShard::create(net::AddressList::from(server.groups().front()->addressList()), {0, 1});
  ASSERT_OK(state);
  const auto first = (*state)->descriptor(0), second = (*state)->descriptor(1);
  server::MetaCacheDirectoryService::ShardMap shards;
  shards.emplace(0, *state);
  shards.emplace(1, *state);
  ASSERT_OK(server.addSerdeService(std::make_unique<server::MetaCacheDirectoryService>(std::move(shards)), true));
  auto store = ControlStore::forTesting(db_, 5_s, 10_s);
  SCOPE_EXIT {
    auto firstRetired = folly::coro::blockingWait(store.retireUnconfirmed(first));
    EXPECT_TRUE(firstRetired) << firstRetired.error().describe();
    auto secondRetired = folly::coro::blockingWait(store.retireUnconfirmed(second));
    EXPECT_TRUE(secondRetired) << secondRetired.error().describe();
    server.stopAndJoin();
  };
  ASSERT_OK(folly::coro::blockingWait(publishWriteOnly(store, first)));
  ASSERT_OK(folly::coro::blockingWait(publishWriteOnly(store, second)));
  ASSERT_OK(server.start());
  net::Client::Config clientConfig;
  net::Client client(clientConfig);
  ASSERT_OK(client.start());
  client::RpcDirectory directory(client);

  folly::coro::blockingWait([&]() -> CoTask<void> {
    // Aliasing local buckets exercise the shared state machine as well.
    const auto local = uint64_t{3};
    const auto zero = local;
    const auto one = Layout::bucketsPerShard() + local;
    const AttemptId attempt{Uuid::random(), 1};
    const auto fence = CommitFence::token(7);
    std::vector<client::Registration> registrations{{first, attempt, {zero}, fence}, {second, attempt, {one}, fence}};
    auto begun = co_await directory.beginBatch(std::move(registrations));
    CO_ASSERT_OK(begun);
    CO_ASSERT_EQ(begun->size(), 2);
    CO_ASSERT_OK((*begun)[0].status);
    CO_ASSERT_OK((*begun)[1].status);
    EXPECT_TRUE((*begun)[0].mayHaveRegistered);
    EXPECT_TRUE((*begun)[1].mayHaveRegistered);
    EXPECT_EQ((*state)->words()[local], kLocked);

    // A stale instance fails only its own item.
    auto stale = second;
    stale.instanceId = Uuid::random();
    const AttemptId partialAttempt{Uuid::random(), 2};
    std::vector<client::Registration> partial{{first, partialAttempt, {local + 1}, fence},
                                              {stale, partialAttempt, {one + 1}, fence}};
    auto mixed = co_await directory.beginBatch(std::move(partial));
    CO_ASSERT_OK(mixed);
    CO_ASSERT_EQ(mixed->size(), 2);
    CO_ASSERT_OK((*mixed)[0].status);
    EXPECT_EQ((*mixed)[1].status.error().code(), RPCCode::kRequestRefused);

    std::vector<client::Completion> completions{{first, attempt, 100}, {second, attempt, 200}};
    auto finished = co_await directory.finishBatch(std::move(completions));
    CO_ASSERT_OK(finished);
    CO_ASSERT_EQ(finished->size(), 2);
    CO_ASSERT_OK((*finished)[0]);
    CO_ASSERT_OK((*finished)[1]);
    EXPECT_EQ((*state)->words()[local], 200);
    CO_ASSERT_OK(co_await finishOne(directory, first, partialAttempt, std::nullopt));
  }());
}

}  // namespace hf3fs::meta_cache_directory::test
