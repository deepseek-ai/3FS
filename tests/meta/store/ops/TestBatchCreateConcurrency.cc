#include <algorithm>
#include <fcntl.h>
#include <folly/ScopeGuard.h>
#include <folly/executors/ManualExecutor.h>
#include <folly/experimental/coro/Baton.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <unordered_set>
#include <vector>

#include "meta/store/FileSession.h"
#include "meta/store/Inode.h"
#include "meta/store/ops/BatchOperation.h"
#include "tests/GtestHelpers.h"
#include "tests/meta/MetaTestBase.h"
#include "tests/meta/UntrackedTestTransaction.h"

namespace hf3fs::meta::server {
namespace {

using TestTransaction = tests::UntrackedTestTransaction<kv::MemTransaction>;

// Capture reads before suspending, as two outstanding FDB reads can both return
// the inode value from before either coroutine writes its modified copy.
class PausedReadTransaction : public TestTransaction {
 public:
  PausedReadTransaction(kv::mem::MemKV &kv, String pausedKey)
      : TestTransaction(kv),
        pausedKey_(std::move(pausedKey)) {}

  CoTryTask<std::optional<String>> snapshotGet(std::string_view key) override {
    auto result = co_await TestTransaction::snapshotGet(key);
    if (key == pausedKey_) {
      ++pausedReads;
      co_await resume;
    }
    co_return result;
  }

  folly::coro::Baton resume;
  size_t pausedReads = 0;

 private:
  String pausedKey_;
};

struct DirectoryReadSchedule {
  struct Read {
    folly::coro::Baton resume;
    bool started = false;
    std::optional<Status> error;
  };

  explicit DirectoryReadSchedule(size_t count) {
    for (size_t i = 0; i < count; ++i) reads.try_emplace(key(i));
  }

  static String key(size_t index) { return DirEntry::packKey(InodeId::root(), fmt::format("file-{}", index)); }
  Read &at(size_t index) { return reads.at(key(index)); }
  void resumeAll() {
    for (auto &[key, read] : reads) read.resume.post();
  }

  std::map<String, Read, std::less<>> reads;
  size_t started = 0;
  size_t active = 0;
  size_t peak = 0;
  size_t commits = 0;
};

class GatedDirectoryTransaction : public TestTransaction {
 public:
  GatedDirectoryTransaction(kv::mem::MemKV &kv, DirectoryReadSchedule &schedule)
      : TestTransaction(kv),
        schedule_(schedule) {}

  CoTryTask<std::optional<String>> snapshotGet(std::string_view key) override {
    auto it = schedule_.reads.find(key);
    if (it == schedule_.reads.end()) co_return co_await TestTransaction::snapshotGet(key);
    auto &read = it->second;
    read.started = true;
    ++schedule_.started;
    ++schedule_.active;
    schedule_.peak = std::max(schedule_.peak, schedule_.active);
    SCOPE_EXIT { --schedule_.active; };
    co_await read.resume;
    if (read.error) co_return makeError(*read.error);
    co_return co_await TestTransaction::snapshotGet(key);
  }

  CoTryTask<void> commit() override {
    ++schedule_.commits;
    return TestTransaction::commit();
  }

 private:
  DirectoryReadSchedule &schedule_;
};

class TestBatchCreateConcurrency : public MetaTestBase<kv::mem::MemKV> {
 protected:
  void SetUp() override {
    MetaTestBase<kv::mem::MemKV>::SetUp();
    config_.set_num_meta(1);
    config_.mock_meta().set_otrunc_completion_hint(true);
  }

  kv::mem::MemKV &memory() { return dynamic_cast<kv::MemKVEngine &>(*kvEngine()).getKV(); }

  CoTryTask<Inode> createAliases(MockCluster &cluster) {
    auto &meta = cluster.meta().getOperator();
    auto created = co_await meta.create({SUPER_USER, PathAt("alias-a"), {}, O_EXCL, Permission(06777)});
    CO_RETURN_ON_ERROR(created);
    CO_RETURN_ON_ERROR(co_await meta.hardLink({SUPER_USER, created->stat.id, PathAt("alias-b"), AtFlags(0)}));
    auto txn = kvEngine()->createReadWriteTransaction();
    auto inode = co_await Inode::load(*txn, created->stat.id);
    CO_RETURN_ON_ERROR(inode);
    if (!inode->has_value()) co_return makeError(MetaCode::kNotFound);
    inode->value().asFile().dynStripe = 1;
    CO_RETURN_ON_ERROR(co_await inode->value().store(*txn));
    CO_RETURN_ON_ERROR(co_await txn->commit());
    co_return std::move(inode->value());
  }

  static CreateReq openAlias(const char *name, const UserInfo &user, SessionInfo session, bool dynStripe, int flags) {
    CreateReq req(user, PathAt(InodeId::root(), name), session, flags, Permission(0644));
    req.client = session.client;
    req.dynStripe = dynStripe;
    return req;
  }

  const UserInfo nonOwner_{flat::Uid(42), flat::Gid(42), String()};
  MockCluster::Config config_;
};

TEST_F(TestBatchCreateConcurrency, HardLinkAliasesPreserveBothInodeUpdatesAndSessions) {
  auto cluster = createMockCluster(config_);
  auto inode = folly::coro::blockingWait(createAliases(cluster));
  ASSERT_OK(inode);
  ASSERT_GT(inode->asFile().layout.stripeSize, 1);
  auto ownerSession = MetaTestHelper::randomSession();
  auto otherSession = MetaTestHelper::randomSession();
  BatchedOp::Waiter<CreateReq, CreateRsp> owner(openAlias("alias-a", SUPER_USER, ownerSession, false, O_RDWR));
  BatchedOp::Waiter<CreateReq, CreateRsp> other(openAlias("alias-b", nonOwner_, otherSession, true, O_RDWR | O_TRUNC));
  BatchedOp batch(cluster.meta().getStore(), InodeId::root());
  batch.add(owner);
  batch.add(other);
  PausedReadTransaction txn(memory(), Inode::packKey(inode->id));
  folly::ManualExecutor executor;
  auto future = batch.run(txn).scheduleOn(&executor).start();
  SCOPE_EXIT {
    txn.resume.post();
    executor.drain();
  };
  executor.drain();
  EXPECT_GE(txn.pausedReads, 1);
  EXPECT_FALSE(future.isReady());
  // Do not wait for two inode reads: a correct implementation can load the
  // shared inode once while its second alias waits for that same inode state.
  txn.resume.post();
  executor.drain();
  ASSERT_TRUE(future.isReady());
  auto result = std::move(future).get();
  ASSERT_OK(result);
  ASSERT_OK(folly::coro::blockingWait(txn.commit()));
  batch.finish(result);
  ASSERT_OK(owner.getResult());
  ASSERT_OK(other.getResult());
  EXPECT_TRUE(other.getResult()->needTruncate);
  EXPECT_FALSE(other.getResult()->exclusiveWriteToken);

  auto reader = kvEngine()->createReadonlyTransaction();
  auto stored = folly::coro::blockingWait(Inode::snapshotLoad(*reader, inode->id));
  ASSERT_OK(stored);
  ASSERT_TRUE(stored->has_value());
  EXPECT_EQ(stored->value().asFile().dynStripe, 0);
  EXPECT_EQ(stored->value().acl.perm, Permission(0777));
  EXPECT_GT(stored->value().ctime, inode->ctime);
  EXPECT_EQ(stored->value().mtime, inode->mtime);
  EXPECT_FALSE(stored->value().asFile().exclusiveWriteToken);
  auto sessions = folly::coro::blockingWait(FileSession::list(*reader, inode->id, false));
  ASSERT_OK(sessions);
  ASSERT_EQ(sessions->size(), 2);
  std::unordered_set<Uuid> sessionIds;
  for (const auto &session : *sessions) sessionIds.insert(session.sessionId);
  EXPECT_TRUE(sessionIds.contains(ownerSession.session));
  EXPECT_TRUE(sessionIds.contains(otherSession.session));
}

TEST_F(TestBatchCreateConcurrency, RetryReloadsSharedInodeAndRechecksPermission) {
  auto cluster = createMockCluster(config_);
  auto inode = folly::coro::blockingWait(createAliases(cluster));
  ASSERT_OK(inode);
  auto ownerSession = MetaTestHelper::randomSession();
  auto otherSession = MetaTestHelper::randomSession();
  BatchedOp::Waiter<CreateReq, CreateRsp> owner(openAlias("alias-a", SUPER_USER, ownerSession, false, O_RDWR));
  BatchedOp::Waiter<CreateReq, CreateRsp> other(openAlias("alias-b", nonOwner_, otherSession, true, O_RDWR));
  BatchedOp batch(cluster.meta().getStore(), InodeId::root());
  batch.add(owner);
  batch.add(other);
  auto txn = kvEngine()->createReadWriteTransaction();
  auto first = folly::coro::blockingWait(batch.run(*txn));
  ASSERT_OK(first);
  ASSERT_TRUE(other.result.has_value());
  ASSERT_OK(*other.result);

  // Commit a permission change after the first attempt has read the inode.
  // The failed attempt's write sessions must also disappear on reset.
  auto writer = kvEngine()->createReadWriteTransaction();
  auto changed = folly::coro::blockingWait(Inode::load(*writer, inode->id));
  ASSERT_OK(changed);
  ASSERT_TRUE(changed->has_value());
  changed->value().acl.perm = Permission(0600);
  ASSERT_OK(folly::coro::blockingWait(changed->value().store(*writer)));
  ASSERT_OK(folly::coro::blockingWait(writer->commit()));
  auto committed = folly::coro::blockingWait(txn->commit());
  ASSERT_ERROR(committed, TransactionCode::kConflict);
  batch.retry(committed.error());
  txn->reset();
  auto second = folly::coro::blockingWait(batch.run(*txn));
  ASSERT_OK(second);
  ASSERT_OK(folly::coro::blockingWait(txn->commit()));
  batch.finish(second);
  ASSERT_OK(owner.getResult());
  EXPECT_EQ(owner.getResult()->stat.acl.perm, Permission(0600));
  ASSERT_ERROR(other.getResult(), MetaCode::kNoPermission);
  auto reader = kvEngine()->createReadonlyTransaction();
  auto sessions = folly::coro::blockingWait(FileSession::list(*reader, inode->id, false));
  ASSERT_OK(sessions);
  ASSERT_EQ(sessions->size(), 1);
  EXPECT_EQ(sessions->front().sessionId, ownerSession.session);
}

TEST_F(TestBatchCreateConcurrency, SlowNameDoesNotBlockStartingNamesBeyondConcurrencyWindow) {
  auto cluster = createMockCluster(config_);
  BatchedOp batch(cluster.meta().getStore(), InodeId::root());
  std::vector<std::unique_ptr<BatchedOp::Waiter<CreateReq, CreateRsp>>> waiters;
  for (size_t i = 0; i < 9; ++i) {
    const auto name = fmt::format("file-{}", i);
    auto created = folly::coro::blockingWait(
        cluster.meta().getOperator().create({SUPER_USER, PathAt(name), {}, O_EXCL, Permission(0644)}));
    ASSERT_OK(created);
    waiters.push_back(std::make_unique<BatchedOp::Waiter<CreateReq, CreateRsp>>(
        CreateReq(SUPER_USER, PathAt(InodeId::root(), name), {}, O_RDONLY, Permission(0644))));
    batch.add(*waiters.back());
  }
  DirectoryReadSchedule schedule(9);
  GatedDirectoryTransaction txn(memory(), schedule);
  folly::ManualExecutor executor;
  auto future = batch.run(txn).scheduleOn(&executor).start();
  SCOPE_EXIT {
    schedule.resumeAll();
    executor.drain();
  };
  executor.drain();
  EXPECT_EQ(schedule.started, 8);
  EXPECT_EQ(schedule.active, 8);
  EXPECT_EQ(schedule.peak, 8);
  EXPECT_FALSE(schedule.at(8).started);
  EXPECT_FALSE(future.isReady());

  // Releasing a name other than file-0 must refill its slot immediately,
  // without either exceeding the limit or waiting for the whole first wave.
  schedule.at(1).resume.post();
  executor.drain();
  EXPECT_TRUE(schedule.at(8).started);
  EXPECT_EQ(schedule.started, 9);
  EXPECT_EQ(schedule.active, 8);
  EXPECT_EQ(schedule.peak, 8);
  EXPECT_FALSE(schedule.at(0).resume.ready());
  EXPECT_FALSE(future.isReady());
  schedule.resumeAll();
  executor.drain();
  ASSERT_TRUE(future.isReady());
  auto result = std::move(future).get();
  ASSERT_OK(result);
  EXPECT_EQ(schedule.active, 0);
  EXPECT_EQ(schedule.peak, 8);
  ASSERT_OK(folly::coro::blockingWait(txn.commit()));
  batch.finish(result);
  for (const auto &waiter : waiters) ASSERT_OK(waiter->getResult());
}

TEST_F(TestBatchCreateConcurrency, TransactionErrorDrainsStartedGroupsAndDiscardsPendingSessions) {
  auto cluster = createMockCluster(config_);
  BatchedOp batch(cluster.meta().getStore(), InodeId::root());
  std::vector<InodeId> inodes;
  std::vector<std::unique_ptr<BatchedOp::Waiter<CreateReq, CreateRsp>>> waiters;
  for (size_t i = 0; i < 10; ++i) {
    const auto name = fmt::format("file-{}", i);
    auto created = folly::coro::blockingWait(
        cluster.meta().getOperator().create({SUPER_USER, PathAt(name), {}, O_EXCL, Permission(0644)}));
    ASSERT_OK(created);
    inodes.push_back(created->stat.id);
    if (i == 2) {
      auto writer = kvEngine()->createReadWriteTransaction();
      auto inode = folly::coro::blockingWait(Inode::load(*writer, created->stat.id));
      ASSERT_OK(inode);
      ASSERT_TRUE(inode->has_value());
      inode->value().asFile().dynStripe = 1;
      ASSERT_OK(folly::coro::blockingWait(inode->value().store(*writer)));
      ASSERT_OK(folly::coro::blockingWait(writer->commit()));
    }
    waiters.push_back(std::make_unique<BatchedOp::Waiter<CreateReq, CreateRsp>>(
        openAlias(name.c_str(), SUPER_USER, MetaTestHelper::randomSession(), false, O_RDWR)));
    batch.add(*waiters.back());
  }
  DirectoryReadSchedule schedule(10);
  schedule.at(1).error = Status(TransactionCode::kFailed);
  auto txn = std::make_unique<GatedDirectoryTransaction>(memory(), schedule);
  const Void request;
  OperationDriver driver(batch, request);
  folly::ManualExecutor executor;
  auto future = driver.run(std::move(txn), {}, false).scheduleOn(&executor).start();
  SCOPE_EXIT {
    schedule.resumeAll();
    executor.drain();
  };
  executor.drain();
  EXPECT_EQ(schedule.started, 8);
  EXPECT_EQ(schedule.active, 8);

  // One group has already staged a successful write-open before a different
  // group fails. The replacement ninth group is then still waiting for IO.
  schedule.at(2).resume.post();
  executor.drain();
  ASSERT_TRUE(waiters[2]->result.has_value());
  ASSERT_OK(*waiters[2]->result);
  EXPECT_EQ(waiters[2]->result->value().stat.asFile().dynStripe, 0);
  EXPECT_EQ(schedule.started, 9);
  EXPECT_TRUE(schedule.at(8).started);
  EXPECT_FALSE(schedule.at(9).started);
  schedule.at(1).resume.post();
  executor.drain();
  EXPECT_FALSE(future.isReady());
  EXPECT_EQ(schedule.active, 7);
  EXPECT_EQ(schedule.started, 9);
  EXPECT_FALSE(schedule.at(9).started);
  EXPECT_EQ(schedule.commits, 0);

  // The error must not return or destroy/reset the transaction while any of
  // its started operations still refer to it, and must not admit more reads.
  schedule.resumeAll();
  executor.drain();
  ASSERT_TRUE(future.isReady());
  auto result = std::move(future).get();
  ASSERT_ERROR(result, TransactionCode::kFailed);
  EXPECT_EQ(schedule.active, 0);
  EXPECT_EQ(schedule.peak, 8);
  EXPECT_EQ(schedule.started, 9);
  EXPECT_FALSE(schedule.at(9).started);
  EXPECT_EQ(schedule.commits, 0);
  for (const auto &waiter : waiters) {
    ASSERT_TRUE(waiter->baton.ready());
    ASSERT_ERROR(waiter->getResult(), TransactionCode::kFailed);
  }
  auto reader = kvEngine()->createReadonlyTransaction();
  for (const auto id : inodes) {
    auto stored = folly::coro::blockingWait(Inode::snapshotLoad(*reader, id));
    ASSERT_OK(stored);
    ASSERT_TRUE(stored->has_value());
    EXPECT_EQ(stored->value().asFile().dynStripe, id == inodes[2] ? 1 : 0);
    auto sessions = folly::coro::blockingWait(FileSession::list(*reader, id, false));
    ASSERT_OK(sessions);
    EXPECT_TRUE(sessions->empty());
  }
}

TEST_F(TestBatchCreateConcurrency, FailedBatchDoesNotPublishUncommittedOpenAsSuccess) {
  auto cluster = createMockCluster(config_);
  auto inode = folly::coro::blockingWait(createAliases(cluster));
  ASSERT_OK(inode);
  auto session = MetaTestHelper::randomSession();
  BatchedOp::Waiter<CreateReq, CreateRsp> opening(openAlias("alias-a", SUPER_USER, session, false, O_RDWR));
  BatchedOp::Waiter<CreateReq, CreateRsp> exclusive(
      CreateReq(SUPER_USER, PathAt(InodeId::root(), "alias-b"), {}, O_EXCL, Permission(0644)));
  BatchedOp batch(cluster.meta().getStore(), InodeId::root());
  batch.add(opening);
  batch.add(exclusive);
  auto txn = kvEngine()->createReadWriteTransaction();
  auto result = folly::coro::blockingWait(batch.run(*txn));
  ASSERT_OK(result);
  ASSERT_TRUE(opening.result.has_value());
  ASSERT_OK(*opening.result);
  ASSERT_TRUE(exclusive.result.has_value());
  ASSERT_ERROR(*exclusive.result, MetaCode::kExists);

  ASSERT_OK(folly::coro::blockingWait(txn->cancel()));
  batch.finish(makeError(TransactionCode::kConflict));
  ASSERT_ERROR(opening.getResult(), TransactionCode::kConflict);
  ASSERT_ERROR(exclusive.getResult(), MetaCode::kExists);
  auto reader = kvEngine()->createReadonlyTransaction();
  auto sessions = folly::coro::blockingWait(FileSession::list(*reader, inode->id, false));
  ASSERT_OK(sessions);
  EXPECT_TRUE(sessions->empty());
}

}  // namespace
}  // namespace hf3fs::meta::server
