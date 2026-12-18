#include <folly/experimental/coro/BlockingWait.h>
#include <gtest/gtest.h>

#include "client/cli/admin/AdminEnv.h"
#include "client/cli/admin/GcQueue.h"
#include "client/cli/common/Dispatcher.h"
#include "client/mgmtd/MgmtdClientForAdmin.h"
#include "common/serde/Serde.h"
#include "meta/components/GcQueues.h"
#include "meta/store/DirEntry.h"
#include "meta/store/Inode.h"
#include "tests/GtestHelpers.h"
#include "tests/meta/UntrackedTestTransaction.h"
#include "tests/stubs/DummyMgmtdServiceStub.h"

namespace hf3fs::client::cli::tests {
namespace {

using meta::InodeId;
using meta::server::DirEntry;
using meta::server::GcQueues;
using meta::server::Inode;

struct RoutingState {
  flat::RoutingInfo info;
  size_t refreshes = 0;
};

class GcMoveStubFactory final : public MgmtdClient::MgmtdStubFactory {
 public:
  explicit GcMoveStubFactory(RoutingState &state)
      : state_(state) {}

  std::unique_ptr<mgmtd::IMgmtdServiceStub> create(net::AddressList addrs) override {
    auto stub = std::make_unique<mgmtd::DummyMgmtdServiceStub>();
    stub->set_getPrimaryMgmtdFunc([addr = addrs.front()](const mgmtd::GetPrimaryMgmtdReq &) {
      flat::PersistentNodeInfo primary;
      primary.nodeId = flat::NodeId(1);
      primary.serviceGroups.push_back(flat::ServiceGroupInfo{{"Mgmtd"}, {addr}});
      return mgmtd::GetPrimaryMgmtdRsp::create(std::move(primary));
    });
    stub->set_getRoutingInfoFunc([this](const mgmtd::GetRoutingInfoReq &) {
      ++state_.refreshes;
      ++state_.info.routingInfoVersion;
      return mgmtd::GetRoutingInfoRsp::create(std::make_shared<flat::RoutingInfo>(state_.info));
    });
    return stub;
  }

 private:
  RoutingState &state_;
};

class TestGcQueueCli : public ::testing::Test {
 protected:
  void SetUp() override {
    node(101).status = flat::NodeStatus::HEARTBEAT_FAILED;
    node(201).status = flat::NodeStatus::HEARTBEAT_CONNECTED;
    node(202).status = flat::NodeStatus::HEARTBEAT_CONNECTED;
    config_.set_mgmtd_server_addresses({net::Address::from("127.0.0.1:8000").value()});
    client_ = std::make_shared<MgmtdClientForAdmin>("test", std::make_unique<GcMoveStubFactory>(routing_), config_);
    env_.mgmtdClientGetter = [this] {
      ++mgmtdGets_;
      return client_;
    };
    env_.kvEngineGetter = [this] {
      ++engineGets_;
      return engine_;
    };
    env_.controlKvEngineGetter = [this] {
      ++controlGets_;
      return engine_;
    };
    env_.clientGetter = [this]() -> std::shared_ptr<net::Client> {
      ++networkGets_;
      ADD_FAILURE() << "implicit BYPASS writes must not initialize an RPC client";
      return nullptr;
    };
    ASSERT_OK(folly::coro::blockingWait(registerGcQueueHandlers(dispatcher_)));
  }

  flat::NodeInfo &node(uint32_t id) {
    auto &value = routing_.info.nodes[flat::NodeId(id)];
    value.app.nodeId = flat::NodeId(id);
    value.type = flat::NodeType::META;
    return value;
  }

  Result<Dispatcher::OutputTable> run(Dispatcher::Args options) {
    Dispatcher::Args args{"gc-queue-move"};
    args.insert(args.end(), options.begin(), options.end());
    return folly::coro::blockingWait([&]() -> CoTryTask<Dispatcher::OutputTable> {
      co_await client_->start();
      co_await folly::coro::co_scope_exit([&]() -> CoTask<void> { co_await client_->stop(); });
      co_return co_await dispatcher_.run(env_, args);
    }());
  }

  std::string taskKey(uint32_t nodeId, uint8_t sequence) const {
    auto key = GcQueues::queuePrefix({flat::NodeId(nodeId), meta::GcQueueType::ExecDir, 0});
    key.push_back('\x01');
    key.append(14, '\0');
    key.back() = sequence;
    return key;
  }

  void seedV2(size_t count) {
    ASSERT_OK(folly::coro::blockingWait([&]() -> CoTryTask<void> {
      auto txn = engine_->createReadWriteTransaction();
      for (size_t i = 0; i < count; ++i) {
        meta::GcDirectory payload;
        payload.directories.push_back(meta::GcDirectoryItem{InodeId(1000 + i), {}});
        CO_RETURN_ON_ERROR(co_await txn->set(taskKey(101, i + 1), serde::serialize(payload)));
      }
      co_return co_await txn->commit();
    }()));
  }

  Result<std::optional<String>> get(std::string_view key) {
    return folly::coro::blockingWait(engine_->createReadonlyTransaction()->get(key));
  }

  std::shared_ptr<hf3fs::tests::UntrackedTestMemKVEngine> engine_ =
      std::make_shared<hf3fs::tests::UntrackedTestMemKVEngine>();
  RoutingState routing_;
  MgmtdClientForAdmin::Config config_;
  std::shared_ptr<MgmtdClientForAdmin> client_;
  AdminEnv env_;
  Dispatcher dispatcher_;
  size_t mgmtdGets_ = 0, engineGets_ = 0, controlGets_ = 0, networkGets_ = 0;
};

TEST_F(TestGcQueueCli, InvalidOptionsFailBeforeAccessingCluster) {
  const std::vector<Dispatcher::Args> invalid{
      {"--node", "101", "--to", "201"},
      {"--node", "101", "--to", "201", "--limit", "1", "--all"},
      {"--node", "101", "--to", "201", "--limit", "0"},
      {"--node", "101", "--to", "201", "--all", "--legacy-queue", "GC-Node-101.3", "--type", "exec-dir"},
      {"--node", "101", "--to", "201", "--all", "--legacy-queue", "GC-Node-101.3", "--shard", "0"},
      {"--node", "101", "--to", "201", "201", "--all"},
      {"--node", "101", "--to", "101", "--all"},
      {"--node", "101", "--to", "201", "--all", "--type", "invalid"},
      {"--node", "101", "--to", "201", "--all", "--type", "exec-dir", "--shard", "4"},
      {"--node", "101", "--to", "201", "--all", "--legacy-queue", "GC-Node-102.3"},
      {"--node", "101", "--all"},
      {"--node", "0", "--to", "201", "--all"},
      {"--node", "101", "--to", "0", "--all"}};
  for (const auto &args : invalid) {
    SCOPED_TRACE(fmt::format("{}", fmt::join(args, " ")));
    EXPECT_TRUE(run(args).hasError());
    EXPECT_EQ(mgmtdGets_, 0u);
    EXPECT_EQ(routing_.refreshes, 0u);
    EXPECT_EQ(engineGets_, 0u);
    EXPECT_EQ(controlGets_, 0u);
  }
}

TEST_F(TestGcQueueCli, RejectsActiveAndConnectingSourceBeforeOpeningKv) {
  for (auto status : {flat::NodeStatus::HEARTBEAT_CONNECTED, flat::NodeStatus::HEARTBEAT_CONNECTING}) {
    node(101).status = status;
    ASSERT_ERROR(run({"--node", "101", "--to", "201", "--all"}), StatusCode::kInvalidArg);
    EXPECT_EQ(engineGets_, 0u);
  }
  node(101).status = flat::NodeStatus::HEARTBEAT_FAILED;
  routing_.info.nodes[flat::NodeId(101)].type = flat::NodeType::STORAGE;
  ASSERT_ERROR(run({"--node", "101", "--to", "201", "--all"}), StatusCode::kInvalidArg);
  EXPECT_EQ(engineGets_, 0u);
}

TEST_F(TestGcQueueCli, RejectsUnavailableOrNonMetaDestinationBeforeOpeningKv) {
  for (auto status :
       {flat::NodeStatus::HEARTBEAT_FAILED, flat::NodeStatus::HEARTBEAT_CONNECTING, flat::NodeStatus::DISABLED}) {
    node(201).status = status;
    ASSERT_ERROR(run({"--node", "101", "--to", "201", "--all"}), StatusCode::kInvalidArg);
    EXPECT_EQ(engineGets_, 0u);
  }
  node(201).status = flat::NodeStatus::HEARTBEAT_CONNECTED;
  routing_.info.nodes[flat::NodeId(201)].type = flat::NodeType::STORAGE;
  ASSERT_ERROR(run({"--node", "101", "--to", "201", "--all"}), StatusCode::kInvalidArg);
  routing_.info.nodes.erase(flat::NodeId(201));
  ASSERT_ERROR(run({"--node", "101", "--to", "201", "--all"}), StatusCode::kInvalidArg);
  EXPECT_EQ(engineGets_, 0u);
}

TEST_F(TestGcQueueCli, UnregisteredSourceMovesLimitedV2RecordsToMultipleTargets) {
  seedV2(3);
  auto firstValue = get(taskKey(101, 1));
  auto secondValue = get(taskKey(101, 2));
  ASSERT_OK(firstValue);
  ASSERT_OK(secondValue);
  routing_.info.nodes.erase(flat::NodeId(101));
  auto result = run({"--node", "101", "--to", "201", "202", "--type", "exec-dir", "--shard", "0", "--limit", "2"});
  ASSERT_OK(result);
  auto first = get(taskKey(201, 1));
  auto second = get(taskKey(202, 2));
  auto remaining = get(taskKey(101, 3));
  ASSERT_OK(first);
  ASSERT_OK(second);
  ASSERT_OK(remaining);
  EXPECT_EQ(*first, *firstValue);
  EXPECT_EQ(*second, *secondValue);
  EXPECT_TRUE(remaining->has_value());
  for (uint8_t sequence : {1, 2}) {
    auto source = get(taskKey(101, sequence));
    ASSERT_OK(source);
    EXPECT_FALSE(source->has_value());
  }
  EXPECT_EQ(controlGets_, 0u);
  EXPECT_EQ(networkGets_, 0u);
}

TEST_F(TestGcQueueCli, DryRunAndMovePreserveOpaqueV2Values) {
  seedV2(3);
  const String opaque("\0unparsed\xff", 10);
  ASSERT_OK(folly::coro::blockingWait([&]() -> CoTryTask<void> {
    auto txn = engine_->createReadWriteTransaction();
    CO_RETURN_ON_ERROR(co_await txn->set(taskKey(101, 1), opaque));
    co_return co_await txn->commit();
  }()));
  const auto version = engine_->getKV().version();
  auto preview = run({"--node", "101", "--to", "201", "--type", "exec-dir", "--limit", "2", "--dry-run"});
  ASSERT_OK(preview);
  EXPECT_EQ(*preview,
            (Dispatcher::OutputTable{{"Source", "Format", "Target", "Would move"}, {"101", "v2", "201", "2"}}));
  EXPECT_EQ(engine_->getKV().version(), version);
  auto source = get(taskKey(101, 1));
  ASSERT_OK(source);
  EXPECT_EQ(*source, std::optional<String>(opaque));
  ASSERT_OK(run({"--node", "101", "--to", "201", "--type", "exec-dir", "--limit", "2"}));
  auto destination = get(taskKey(201, 1));
  auto remaining = get(taskKey(101, 3));
  ASSERT_OK(destination);
  ASSERT_OK(remaining);
  EXPECT_EQ(*destination, std::optional<String>(opaque));
  EXPECT_TRUE(remaining->has_value());
}

TEST_F(TestGcQueueCli, LegacyUsesTrackedWritesAndCreatesDestination) {
  std::string sourceKey;
  std::string originalValue;
  const auto inodeKey = Inode::packKey(InodeId(1000));
  ASSERT_OK(folly::coro::blockingWait([&]() -> CoTryTask<void> {
    auto txn = engine_->createReadWriteTransaction();
    auto root = Inode::newDirectory(InodeId::gcRoot(), InodeId::gcRoot(), "", meta::Acl::gcRoot(), {}, UtcTime::now());
    CO_RETURN_ON_ERROR(co_await root.store(*txn));
    auto queue =
        Inode::newDirectory(InodeId(100), InodeId::gcRoot(), "GC-Node-101.3", meta::Acl::gcRoot(), {}, UtcTime::now());
    CO_RETURN_ON_ERROR(co_await queue.store(*txn));
    CO_RETURN_ON_ERROR(
        co_await DirEntry::newDirectory(InodeId::gcRoot(), "GC-Node-101.3", queue.id, queue.acl).store(*txn));
    auto inode = Inode::newDirectory(InodeId(1000), InodeId(42), "removed", meta::Acl::gcRoot(), {}, UtcTime::now());
    inode.nlink = 0;
    CO_RETURN_ON_ERROR(co_await inode.store(*txn));
    auto entry = DirEntry::newDirectory(queue.id, "d-00000000000000123456-0x3e8", inode.id, inode.acl);
    entry.gcInfo = meta::GcInfo{flat::Uid(10), Path("/original/removed")};
    sourceKey = entry.packKey();
    originalValue = String("\0legacy\xff", 8);
    CO_RETURN_ON_ERROR(co_await txn->set(sourceKey, originalValue));
    co_return co_await txn->commit();
  }()));
  auto originalInode = get(inodeKey);
  ASSERT_OK(originalInode);

  ASSERT_OK(run({"--node", "101", "--to", "201", "--legacy-queue", "GC-Node-101.3", "--all", "--dry-run"}));
  auto sourceAfterPreview = get(sourceKey);
  auto targetAfterPreview = get(DirEntry::packKey(InodeId::gcRoot(), "GC-Node-201.1"));
  ASSERT_OK(sourceAfterPreview);
  ASSERT_OK(targetAfterPreview);
  EXPECT_EQ(*sourceAfterPreview, std::optional<String>(originalValue));
  EXPECT_FALSE(targetAfterPreview->has_value());
  EXPECT_EQ(controlGets_, 0u);

  ASSERT_OK(run({"--node", "101", "--to", "201", "--legacy-queue", "GC-Node-101.3", "--all"}));
  auto source = get(sourceKey);
  ASSERT_OK(source);
  EXPECT_FALSE(source->has_value());
  auto inodeAfter = get(inodeKey);
  ASSERT_OK(inodeAfter);
  EXPECT_EQ(*inodeAfter, *originalInode);
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto txn = engine_->createReadonlyTransaction();
    auto destination = co_await DirEntry::load(*txn, InodeId::gcRoot(), "GC-Node-201.1");
    CO_ASSERT_OK(destination);
    CO_ASSERT_TRUE(destination->has_value());
    auto moved = co_await txn->get(DirEntry::packKey((**destination).id, "d-00000000000000123456-0x3e8"));
    CO_ASSERT_OK(moved);
    CO_ASSERT_EQ(*moved, std::optional<String>(originalValue));
    auto v2prefix = GcQueues::queuePrefix({flat::NodeId(201), meta::GcQueueType::EntryDir, 0});
    auto v2 = co_await txn->getRange({v2prefix, true}, {kv::TransactionHelper::prefixListEndKey(v2prefix), false}, 1);
    CO_ASSERT_OK(v2);
    CO_ASSERT_TRUE(v2->kvs.empty());
  }());
  EXPECT_EQ(controlGets_, 1u);
  EXPECT_EQ(networkGets_, 0u);
}

}  // namespace
}  // namespace hf3fs::client::cli::tests
