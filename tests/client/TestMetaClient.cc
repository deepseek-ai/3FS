#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <fcntl.h>
#include <fmt/core.h>
#include <folly/Random.h>
#include <folly/ScopeGuard.h>
#include <folly/concurrency/UnboundedQueue.h>
#include <folly/executors/CPUThreadPoolExecutor.h>
#include <folly/experimental/coro/Baton.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/Collect.h>
#include <folly/experimental/coro/GtestHelpers.h>
#include <folly/experimental/coro/Sleep.h>
#include <folly/futures/Future.h>
#include <folly/json.h>
#include <folly/logging/xlog.h>
#include <functional>
#include <gtest/gtest.h>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <thread>
#include <utility>
#include <vector>

#include "client/meta/MetaClientImpl.h"
#include "client/meta/RecursiveDirectoryIterator.h"
#include "client/meta/ServerSelectionStrategy.h"
#include "client/mgmtd/ICommonMgmtdClient.h"
#include "client/mgmtd/RoutingInfo.h"
#include "client/storage/StorageClient.h"
#include "client/storage/StorageClientInMem.h"
#include "common/app/ClientId.h"
#include "common/app/NodeId.h"
#include "common/kv/mem/MemKVEngine.h"
#include "common/utils/CPUExecutorGroup.h"
#include "common/utils/Coroutine.h"
#include "common/utils/MagicEnum.hpp"
#include "common/utils/Result.h"
#include "common/utils/UtcTime.h"
#include "common/utils/Uuid.h"
#include "fbs/core/user/User.h"
#include "fbs/meta/Common.h"
#include "fbs/meta/FileOperation.h"
#include "fbs/meta/MockService.h"
#include "fbs/meta/Schema.h"
#include "fbs/meta/Service.h"
#include "fbs/meta/Utils.h"
#include "fbs/mgmtd/ChainRef.h"
#include "fbs/mgmtd/MgmtdTypes.h"
#include "fuse/FuseClients.h"
#include "meta/components/ChainAllocator.h"
#include "meta/service/MetaOperator.h"
#include "meta/service/MetaSerdeService.h"
#include "meta/store/FileSession.h"
#include "meta/store/Inode.h"
#include "meta/store/MetaStore.h"
#include "stubs/MetaService/MetaServiceStub.h"
#include "tests/FakeMgmtdClient.h"
#include "tests/GtestHelpers.h"
#include "tests/meta/UntrackedTestTransaction.h"

#define CO_ASSERT_INODE_DATA(expected, actual)                                                                        \
  do {                                                                                                                \
    const auto &_e = (expected);                                                                                      \
    const auto &_a = (actual);                                                                                        \
    CO_ASSERT_EQ(_e.getType(), _a.getType()) << "getType";                                                            \
    CO_ASSERT_EQ(_e.acl.uid, _a.acl.uid) << "getUid";                                                                 \
    CO_ASSERT_EQ(_e.acl.gid, _a.acl.gid) << "getGid";                                                                 \
    CO_ASSERT_EQ(_e.acl.perm, _a.acl.perm) << "getPermission";                                                        \
    switch (_e.getType()) {                                                                                           \
      case InodeType::File:                                                                                           \
        CO_ASSERT_EQ(_e.asFile(), _a.asFile()) << fmt::format("{} {}", _e.asFile(), _a.asFile());                     \
        break;                                                                                                        \
      case InodeType::Directory:                                                                                      \
        CO_ASSERT_EQ(_e.asDirectory(), _a.asDirectory()) << fmt::format("{} {}", _e.asDirectory(), _a.asDirectory()); \
        break;                                                                                                        \
      case InodeType::Symlink:                                                                                        \
        CO_ASSERT_EQ(_e.asSymlink(), _a.asSymlink()) << fmt::format("{} {}", _e.asSymlink(), _a.asSymlink());         \
        break;                                                                                                        \
    }                                                                                                                 \
  } while (false)

#define CO_ASSERT_STAT_EQ(inode, parent, path)                                     \
  do {                                                                             \
    auto r1 = co_await metaClient_->stat(rootUser, parent, path, true);            \
    CO_ASSERT_TRUE(!r1.hasError()) << "r1 has error " << r1.error().describe();    \
    CO_ASSERT_TRUE(inode == r1.value()) << "inode != r1";                          \
    auto r2 = co_await metaClient_->stat(rootUser, parent, path, false);           \
    CO_ASSERT_TRUE(!r2.hasError()) << "r2 has error " << r2.error().describe();    \
    CO_ASSERT_TRUE(inode == r2.value()) << "inode != r2";                          \
    auto r3 = co_await metaClient_->stat(rootUser, inode.id, std::nullopt, false); \
    CO_ASSERT_TRUE(!r3.hasError()) << "r3 has error " << r3.error().describe();    \
    CO_ASSERT_TRUE(inode == r3.value()) << "inode != r3";                          \
  } while (false)

#define CO_ASSERT_EXISTS_IMPL(result, userInfo, parent, path, followLastSymlink)            \
  do {                                                                                      \
    auto r = co_await metaClient_->stat((userInfo), (parent), (path), (followLastSymlink)); \
    if (result) {                                                                           \
      CO_ASSERT_OK(r);                                                                      \
    } else {                                                                                \
      CO_ASSERT_ERROR(r, MetaCode::kNotFound);                                              \
    }                                                                                       \
  } while (false)

#define CO_ASSERT_EXISTS(...) CO_ASSERT_EXISTS_IMPL(true, __VA_ARGS__)
#define CO_ASSERT_NOT_EXISTS(...) CO_ASSERT_EXISTS_IMPL(false, __VA_ARGS__)

namespace hf3fs::meta::client::tests {
namespace {
using flat::ChainId;
using flat::ChainRef;
using flat::ChainTableId;
using flat::ChainTableVersion;
using flat::Gid;
using flat::Uid;
using flat::UserInfo;
using meta::Permission;

using namespace stubs;

const UserInfo rootUser{Uid{0}, Gid{0}};
const UserInfo ua{Uid{1}, Gid{1}};
const UserInfo ub{Uid{2}, Gid{1}};
const UserInfo uc{Uid{3}, Gid{2}};
const Permission p777{0777};
const Permission p700{0700};
const Permission p644{0644};

const std::vector<std::tuple<ChainTableId, size_t, size_t>> kChainTables = {
    std::tuple<ChainTableId, size_t, size_t>(ChainTableId(1), 128, 1),
    std::tuple<ChainTableId, size_t, size_t>(ChainTableId(2), 512, 2),
    std::tuple<ChainTableId, size_t, size_t>(ChainTableId(3), 0, 1),
};

InodeData inodeDataWithoutLayout(InodeData d) {
  if (d.isFile()) {
    d.asFile().layout = {};
    d.asFile().dynStripe = 0;
  }
  if (d.isDirectory()) d.asDirectory().layout = {};
  return d;
}

class TruncateFailureStorage : public storage::client::StorageClientInMem {
 public:
  using StorageClientInMem::StorageClientInMem;

  CoTryTask<void> removeChunks(std::span<storage::client::RemoveChunksOp> ops,
                               const UserInfo &user,
                               const storage::client::WriteOptions &options,
                               std::vector<storage::client::RemoveChunksOp *> *failed) override {
    auto result = co_await StorageClientInMem::removeChunks(ops, user, options, failed);
    CO_RETURN_ON_ERROR(result);
    if (failAfterRemove) {
      for (auto &op : ops) removedChunks += op.result.numChunksRemoved;
      co_return makeError(StatusCode::kAccessDenied, "injected after deleting chunks");
    }
    if (afterRemove && std::all_of(ops.begin(), ops.end(), [](const auto &op) {
          return !op.result.statusCode.hasError() && !op.result.moreChunksInRange;
        })) {
      auto callback = std::exchange(afterRemove, {});
      co_await callback();
    }
    co_return Void{};
  }

  CoTryTask<void> queryLastChunk(std::span<storage::client::QueryLastChunkOp> ops,
                                 const UserInfo &user,
                                 const storage::client::ReadOptions &options,
                                 std::vector<storage::client::QueryLastChunkOp *> *failed) override {
    ++queries;
    co_return co_await StorageClientInMem::queryLastChunk(ops, user, options, failed);
  }

  std::function<CoTask<void>()> afterRemove;
  bool failAfterRemove = false;
  uint64_t removedChunks = 0;
  std::atomic<uint64_t> queries{0};
};

class TestMetaClient : public ::testing::Test {
 public:
  TestMetaClient() {
    metaConfig_.set_dynamic_stripe(true);
    metaConfig_.set_dynamic_stripe_initial(1);
    metaConfig_.set_dynamic_stripe_initial_file_size(0_B);
    metaConfig_.set_dynamic_stripe_growth(2);
    metaConfig_.set_test_random_layout_version(true);

    metaClientConfig_.set_dynamic_stripe(true);

    init();
    prepareEnv();
  }

 protected:
  struct SkipInit {};
  explicit TestMetaClient(SkipInit) {
    metaConfig_.set_dynamic_stripe(true);
    metaConfig_.set_dynamic_stripe_initial(1);
    metaConfig_.set_dynamic_stripe_initial_file_size(0_B);
    metaConfig_.set_dynamic_stripe_growth(2);
    metaConfig_.set_test_random_layout_version(true);

    metaClientConfig_.set_dynamic_stripe(true);
  }

  void init(int replicas = 3, bool dynStripe = true, bool injectTruncateFailure = false) {
    // These client tests exercise root recursive removes without peer IPs; keep
    // the root access IP policy out of the way.
    ASSERT_TRUE(metaConfig_.root_access().set_enable(std::vector<std::string>{}));
    mgmtdClient_ = hf3fs::tests::FakeMgmtdClient::create(kChainTables, replicas, 5);
    storageClientConfig_.set_implementation_type(storage::client::StorageClient::ImplementationType::InMem);
    if (injectTruncateFailure) {
      storageClient_ =
          std::make_shared<TruncateFailureStorage>(ClientId::random(), storageClientConfig_, *mgmtdClient_);
    } else {
      storageClient_ =
          storage::client::StorageClient::create(ClientId::random(), storageClientConfig_, *mgmtdClient_, {});
    }

    auto memKVEngine = std::make_shared<hf3fs::tests::UntrackedTestMemKVEngine>();
    kvEngine_ = memKVEngine;
    metaOperator_ = std::make_unique<meta::server::MetaOperator>(metaConfig_,
                                                                 flat::NodeId(50),
                                                                 memKVEngine,
                                                                 mgmtdClient_,
                                                                 storageClient_,
                                                                 std::vector{storageClient_},
                                                                 std::unique_ptr<meta::server::Forward>());
    folly::coro::blockingWait([&]() -> CoTask<void> {
      CO_AWAIT_ASSERT_OK(metaOperator_->init(Layout::newEmpty(flat::ChainTableId(1), 512 << 10, 64)));
    }());
    metaOperator_->start(exec_);
    serde::ClientMockContext ctx;
    ctx.setService(std::make_unique<meta::server::MetaSerdeService>(*metaOperator_));
    metaClient_ = std::make_unique<MetaClientImpl>(ClientId::random(),
                                                   metaClientConfig_,
                                                   std::make_unique<MetaClientImpl::StubFactory>(ctx),
                                                   mgmtdClient_,
                                                   storageClient_,
                                                   dynStripe);
  }

  ~TestMetaClient() override {
    metaOperator_->beforeStop();
    metaOperator_->afterStop();
  }

  void prepareEnv() {
    folly::coro::blockingWait([&]() -> CoTask<void> {
      CO_AWAIT_ASSERT_OK(metaClient_->mkdirs(rootUser, InodeId::root(), Path("a/b/c"), p777, true));
      CO_AWAIT_ASSERT_OK(metaClient_->create(rootUser, InodeId::root(), Path("a/b/d"), std::nullopt, p644, O_EXCL));
      CO_AWAIT_ASSERT_OK(metaClient_->create(rootUser, InodeId::root(), Path("a/b/c/d"), std::nullopt, p644, O_EXCL));
      CO_AWAIT_ASSERT_OK(metaClient_->symlink(rootUser, InodeId::root(), Path("a/d"), Path("/a/b/c")));
      CO_AWAIT_ASSERT_OK(metaClient_->symlink(rootUser, InodeId::root(), Path("a/d/e"), Path("../b/d")));
      CO_AWAIT_ASSERT_OK(metaClient_->symlink(rootUser, InodeId::root(), Path("a/d/f"), Path("../../b/d")));
      CO_AWAIT_ASSERT_OK(metaClient_->symlink(rootUser, InodeId::root(), Path("e"), Path("a/d")));
      CO_AWAIT_ASSERT_OK(metaClient_->mkdirs(rootUser, InodeId::root(), Path("e/g"), p777, false));
    }());
  }

  static InodeData newFile(uint32_t uid, uint32_t gid, Permission perm, Layout layout = {}) {
    return {File(layout), Acl(Uid(uid), Gid(gid), Permission(perm))};
  }

  static InodeData newDir(uint32_t uid,
                          uint32_t gid,
                          Permission perm,
                          const InodeId &parent,
                          std::string name,
                          Layout layout = {}) {
    return {Directory{parent, layout, name}, Acl(Uid(uid), Gid(gid), Permission(perm))};
  }

  static InodeData newSymlink(uint32_t uid, uint32_t gid, Permission perm, const Path &target) {
    return {Symlink{target}, Acl(Uid(uid), Gid(gid), Permission(perm))};
  }

  Inode getInode(const Path &path, bool followLastSymlink) {
    Inode res;
    folly::coro::blockingWait([&]() -> CoTask<void> {
      auto r = co_await metaClient_->stat(rootUser, InodeId::root(), path, followLastSymlink);
      CO_ASSERT_TRUE(!r.hasError()) << path.native() << " " << followLastSymlink << " " << r.error().describe();
      res = std::move(r.value());
    }());
    return res;
  }

  CoTryTask<std::vector<meta::server::FileSession>> sessions(InodeId inode) {
    auto txn = kvEngine_->createReadonlyTransaction();
    co_return co_await meta::server::FileSession::list(*txn, inode, true);
  }

  auto &storage() { return *storageClient_; }
  auto &config() { return metaClientConfig_; }

  meta::server::Config metaConfig_;
  storage::client::StorageClient::Config storageClientConfig_;
  MetaClientImpl::Config metaClientConfig_;

  CPUExecutorGroup exec_{2, "TestMetaClient"};
  std::shared_ptr<kv::IKVEngine> kvEngine_;
  std::unique_ptr<meta::server::MetaOperator> metaOperator_;
  std::unique_ptr<MetaClientImpl> metaClient_;
  std::shared_ptr<hf3fs::tests::FakeMgmtdClient> mgmtdClient_;
  std::shared_ptr<storage::client::StorageClient> storageClient_;
};

TEST_F(TestMetaClient, testTokenNotLeak) {
  UserInfo user(flat::Uid(1), flat::Gid(2), "secret-token");
  OpenReq req(user, InodeId::root(), std::nullopt, O_RDONLY);
  auto str = fmt::format("user {}, req {}", user, req);
  ASSERT_EQ(str.find("secret-token"), std::string::npos);
}

TEST_F(TestMetaClient, testStatFs) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto result = co_await metaClient_->statFs(rootUser);
    CO_ASSERT_OK(result);
    const auto &stat = result.value();
    // note: StorageClientInMem will generate fake info here.
    EXPECT_EQ(stat.capacity, 100ULL << 30);
    EXPECT_EQ(stat.used, 50ULL << 30);
    EXPECT_EQ(stat.free, 50ULL << 30);
  }());
}

TEST_F(TestMetaClient, testStat) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    Inode a;
    Inode ab;
    Inode abc;
    Inode abd;
    Inode ad;
    Inode ade;
    Inode e;
    {
      // authentication is disabled, always return success
      auto root = co_await metaClient_->authenticate(rootUser);
      CO_ASSERT_OK(root);
      CO_ASSERT_EQ(*root, rootUser);
      auto uaResult = co_await metaClient_->authenticate(ua);
      CO_ASSERT_OK(uaResult);
      CO_ASSERT_EQ(*uaResult, ua);
    }
    {
      auto r = co_await metaClient_->stat(rootUser, InodeId::root(), "a", false);
      CO_ASSERT_OK(r);
      a = r.value();
      CO_ASSERT_INODE_DATA(newDir(0, 0, p777, InodeId::root(), "a"), inodeDataWithoutLayout(a));

      CO_ASSERT_STAT_EQ(a, InodeId::root(), "a");
      CO_ASSERT_STAT_EQ(a, InodeId::root(), "./a");
      CO_ASSERT_STAT_EQ(a, InodeId::root(), "../a");
      CO_ASSERT_STAT_EQ(a, InodeId::root(), "a/.././a");
    }
    {
      auto r = co_await metaClient_->stat(rootUser, InodeId::root(), "a/b", false);
      CO_ASSERT_OK(r);
      ab = r.value();
      CO_ASSERT_INODE_DATA(newDir(0, 0, p777, a.id, "b"), inodeDataWithoutLayout(ab));

      CO_ASSERT_STAT_EQ(ab, InodeId::root(), "a/b");
      CO_ASSERT_STAT_EQ(ab, InodeId::root(), "a/b");
      CO_ASSERT_STAT_EQ(ab, a.id, "b");
      CO_ASSERT_STAT_EQ(ab, a.id, "./b");
      CO_ASSERT_STAT_EQ(ab, a.id, "../a/b");
    }
    {
      auto r = co_await metaClient_->stat(rootUser, InodeId::root(), "a/b/c", false);
      CO_ASSERT_OK(r);
      abc = r.value();
      CO_ASSERT_INODE_DATA(newDir(0, 0, p777, ab.id, "c"), inodeDataWithoutLayout(abc));

      CO_ASSERT_STAT_EQ(abc, InodeId::root(), "a/b/c");
      CO_ASSERT_STAT_EQ(abc, InodeId::root(), "a/b/c");
      CO_ASSERT_STAT_EQ(abc, a.id, "b/c");
      CO_ASSERT_STAT_EQ(abc, ab.id, "c");
    }
    {
      auto r = co_await metaClient_->stat(rootUser, InodeId::root(), "a/b/d", false);
      CO_ASSERT_OK(r);
      abd = r.value();
      CO_ASSERT_INODE_DATA(newFile(0, 0, p644), inodeDataWithoutLayout(abd));

      CO_ASSERT_STAT_EQ(abd, InodeId::root(), "a/b/d");
      CO_ASSERT_STAT_EQ(abd, InodeId::root(), "a/b/d");
      CO_ASSERT_STAT_EQ(abd, a.id, "b/d");
      CO_ASSERT_STAT_EQ(abd, ab.id, "d");
    }
    {
      auto r = co_await metaClient_->stat(rootUser, InodeId::root(), "a/d/e", false);
      CO_ASSERT_OK(r);
      ade = r.value();
      CO_ASSERT_INODE_DATA(newSymlink(0, 0, p777, "../b/d"), ade);

      r = co_await metaClient_->stat(rootUser, InodeId::root(), "a/d/e", true);
      CO_ASSERT_ERROR(r, MetaCode::kNotFound);
    }
    {
      auto r = co_await metaClient_->stat(rootUser, InodeId::root(), "a/d/f", false);
      CO_ASSERT_OK(r);
      auto adf = r.value();
      CO_ASSERT_INODE_DATA(newSymlink(0, 0, p777, "../../b/d"), adf);

      r = co_await metaClient_->stat(rootUser, InodeId::root(), "a/d/f", true);
      CO_ASSERT_OK(r);
      CO_ASSERT_EQ(abd, r.value());
    }
    {
      auto r = co_await metaClient_->stat(rootUser, InodeId::root(), "e", false);
      CO_ASSERT_OK(r);
      e = r.value();
      CO_ASSERT_INODE_DATA(newSymlink(0, 0, p777, "a/d"), e);

      r = co_await metaClient_->stat(rootUser, InodeId::root(), "e", true);
      CO_ASSERT_EQ(abc, r.value());
    }
    {
      auto r = co_await metaClient_->stat(rootUser, InodeId::root(), "e/d", false);
      CO_ASSERT_OK(r);
      auto ed = r.value();
      CO_ASSERT_INODE_DATA(newFile(0, 0, p644), inodeDataWithoutLayout(ed));

      CO_ASSERT_STAT_EQ(ed, InodeId::root(), "e/d");
      CO_ASSERT_STAT_EQ(ed, InodeId::root(), "a/b/c/d");
      CO_ASSERT_STAT_EQ(ed, a.id, "b/c/d");
      CO_ASSERT_STAT_EQ(ed, ab.id, "c/d");
      CO_ASSERT_STAT_EQ(ed, abc.id, "d");
    }
    { CO_ASSERT_STAT_EQ(abd, InodeId::root(), "e/g/../../c/./../d"); }
    {
      CO_AWAIT_ASSERT_OK(metaClient_->symlink(rootUser, InodeId::root(), "a/b/c/x", "/a/b/c/x"));
      auto r = co_await metaClient_->stat(rootUser, InodeId::root(), "a/b/c/x", false);
      CO_ASSERT_OK(r);
      CO_ASSERT_INODE_DATA(newSymlink(0, 0, p777, "/a/b/c/x"), r.value());

      CO_AWAIT_ASSERT_ERROR(MetaCode::kTooManySymlinks, metaClient_->stat(rootUser, InodeId::root(), "a/b/c/x", true));
    }
  }());
}

TEST_F(TestMetaClient, testExists) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    CO_ASSERT_EXISTS(rootUser, InodeId::root(), "/", false);
    CO_ASSERT_EXISTS(rootUser, InodeId::root(), ".", true);
    CO_ASSERT_EXISTS(rootUser, InodeId::root(), ".", false);
    CO_ASSERT_EXISTS(rootUser, InodeId::root(), "..", true);
    CO_ASSERT_EXISTS(rootUser, InodeId::root(), "..", false);

    CO_ASSERT_EXISTS(rootUser, InodeId::root(), "a", false);
    CO_ASSERT_EXISTS(rootUser, InodeId::root(), "a", true);
    CO_ASSERT_EXISTS(rootUser, InodeId::root(), "./a", false);
    CO_ASSERT_EXISTS(rootUser, InodeId::root(), "./a", true);
    CO_ASSERT_EXISTS(rootUser, InodeId::root(), "../a", false);
    CO_ASSERT_EXISTS(rootUser, InodeId::root(), "../a", true);

    CO_ASSERT_NOT_EXISTS(rootUser, InodeId::root(), "b", false);
    CO_ASSERT_NOT_EXISTS(rootUser, InodeId::root(), "b", true);

    Inode a = (co_await metaClient_->stat(rootUser, InodeId::root(), "a", false)).value();
    Inode ab = (co_await metaClient_->stat(rootUser, InodeId::root(), "a/b", false)).value();

    CO_ASSERT_EXISTS(rootUser, InodeId::root(), "a/b", false);
    CO_ASSERT_EXISTS(rootUser, InodeId::root(), "a/b", true);
    CO_ASSERT_EXISTS(rootUser, a.id, "b", false);
    CO_ASSERT_EXISTS(rootUser, a.id, "b", true);
    CO_ASSERT_EXISTS(rootUser, ab.id, ".", false);
    CO_ASSERT_EXISTS(rootUser, ab.id, ".", true);
    CO_ASSERT_EXISTS(rootUser, ab.id, "../b", false);
    CO_ASSERT_EXISTS(rootUser, ab.id, "../b", true);

    CO_ASSERT_EXISTS(rootUser, InodeId::root(), "a/b/c/d", false);
    CO_ASSERT_EXISTS(rootUser, InodeId::root(), "a/b/c/d", true);

    CO_ASSERT_EXISTS(rootUser, InodeId::root(), "a/d/e", false);
    CO_ASSERT_NOT_EXISTS(rootUser, InodeId::root(), "a/d/e", true);
  }());
}

TEST_F(TestMetaClient, testOpen) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    CO_AWAIT_ASSERT_OK(metaClient_->mkdirs(rootUser, InodeId::root(), "u", p777, false));
    CO_AWAIT_ASSERT_OK(metaClient_->mkdirs(ua, InodeId::root(), "u/a", Permission(0750), false));
    CO_AWAIT_ASSERT_OK(metaClient_->create(ua, InodeId::root(), "u/a/b", std::nullopt, Permission(0640), 0));

    {
      CO_AWAIT_ASSERT_ERROR(MetaCode::kIsDirectory,
                            metaClient_->open(ua, InodeId::root(), "u/a", SessionId::random(), O_WRONLY));
      CO_AWAIT_ASSERT_ERROR(MetaCode::kIsDirectory,
                            metaClient_->open(ua, InodeId::root(), "u/a", SessionId::random(), O_RDWR));
      CO_AWAIT_ASSERT_ERROR(MetaCode::kNoPermission, metaClient_->open(uc, InodeId::root(), "u/a", std::nullopt, 0));
      CO_AWAIT_ASSERT_ERROR(MetaCode::kNotDirectory,
                            metaClient_->open(ua, InodeId::root(), "u/a/b", std::nullopt, O_DIRECTORY));
      CO_AWAIT_ASSERT_ERROR(MetaCode::kNoPermission,
                            metaClient_->open(ub, InodeId::root(), "u/a/b", SessionId::random(), O_RDWR));
      CO_AWAIT_ASSERT_ERROR(MetaCode::kNoPermission,
                            metaClient_->open(uc, InodeId::root(), "u/a/b", SessionId::random(), O_RDONLY));
      CO_AWAIT_ASSERT_OK(metaClient_->open(rootUser, InodeId::root(), "u/a/b", std::nullopt, O_RDWR));
    }
    {
      auto r = co_await metaClient_->open(ua, InodeId::root(), "u/a", std::nullopt, 0);
      CO_ASSERT_OK(r);
      CO_ASSERT_STAT_EQ(r.value(), InodeId::root(), "u/a");

      r = co_await metaClient_->open(ua, r->id, std::nullopt, std::nullopt, 0);
      CO_ASSERT_OK(r);
      CO_ASSERT_STAT_EQ(r.value(), InodeId::root(), "u/a");
    }
    {
      auto r = co_await metaClient_->open(ub, InodeId::root(), "u/a", std::nullopt, 0);
      CO_ASSERT_OK(r);
      CO_ASSERT_STAT_EQ(r.value(), InodeId::root(), "u/a");

      r = co_await metaClient_->open(ub, r->id, std::nullopt, std::nullopt, 0);
      CO_ASSERT_OK(r);
      CO_ASSERT_STAT_EQ(r.value(), InodeId::root(), "u/a");
    }
    {
      auto r = co_await metaClient_->open(ua, InodeId::root(), "u/a/b", std::nullopt, 0);
      CO_ASSERT_OK(r);
      CO_ASSERT_STAT_EQ(r.value(), InodeId::root(), "u/a/b");

      r = co_await metaClient_->open(ua, r->id, std::nullopt, std::nullopt, 0);
      CO_ASSERT_OK(r);
      CO_ASSERT_STAT_EQ(r.value(), InodeId::root(), "u/a/b");
    }
    {
      auto r = co_await metaClient_->open(ua, InodeId::root(), "u/a/b", SessionId::random(), O_RDWR);
      CO_ASSERT_OK(r);
      CO_ASSERT_STAT_EQ(r.value(), InodeId::root(), "u/a/b");

      r = co_await metaClient_->open(ua, r->id, std::nullopt, SessionId::random(), O_RDWR);
      CO_ASSERT_OK(r);
      CO_ASSERT_STAT_EQ(r.value(), InodeId::root(), "u/a/b");
    }
    {
      auto r = co_await metaClient_->open(ub, InodeId::root(), "u/a/b", std::nullopt, O_RDONLY);
      CO_ASSERT_OK(r);
      CO_ASSERT_STAT_EQ(r.value(), InodeId::root(), "u/a/b");

      r = co_await metaClient_->open(ua, r->id, std::nullopt, std::nullopt, O_RDONLY);
      CO_ASSERT_OK(r);
      CO_ASSERT_STAT_EQ(r.value(), InodeId::root(), "u/a/b");
    }
  }());
}

TEST_F(TestMetaClient, SharedCreateInheritsLayoutAndLeaseOwnership) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto layout = Layout::newEmpty(ChainTableId(1), 4096, 111);
    auto parent =
        co_await metaClient_->mkdirs(rootUser, InodeId::root(), "managed-layout", Permission(0755), false, layout);
    CO_ASSERT_OK(parent);
    auto created = co_await metaClient_->createV2(rootUser, parent->id, "file", p644, O_RDWR | O_EXCL);
    CO_ASSERT_OK(created);
    CO_ASSERT_TRUE(created->lease != nullptr);
    CO_ASSERT_EQ(created->inode.asFile().layout.chunkSize, layout.chunkSize);
    CO_ASSERT_EQ(created->inode.asFile().layout.stripeSize, layout.stripeSize);
    CO_ASSERT_TRUE(created->inode.asFile().layout.valid(false));
    auto reopened = co_await metaClient_->createV2(rootUser, parent->id, "file", p644, O_WRONLY);
    CO_ASSERT_OK(reopened);
    CO_ASSERT_EQ(reopened->inode.id, created->inode.id);
    auto active = co_await sessions(created->inode.id);
    CO_ASSERT_OK(active);
    CO_ASSERT_EQ(active->size(), 2);
    CO_AWAIT_ASSERT_OK(metaClient_->closeV2(rootUser, std::move(created->lease), false, {}, {}));
    active = co_await sessions(reopened->inode.id);
    CO_ASSERT_OK(active);
    CO_ASSERT_EQ(active->size(), 1);
    CO_AWAIT_ASSERT_OK(metaClient_->closeV2(rootUser, std::move(reopened->lease), false, {}, {}));
    active = co_await sessions(created->inode.id);
    CO_ASSERT_OK(active);
    CO_ASSERT_TRUE(active->empty());
    auto readonly = co_await metaClient_->createV2(rootUser, parent->id, "readonly", p644, O_RDONLY | O_EXCL);
    CO_ASSERT_OK(readonly);
    CO_ASSERT_FALSE(readonly->lease);
    CO_ASSERT_EQ(readonly->inode.asFile().layout.stripeSize, layout.stripeSize);
    active = co_await sessions(readonly->inode.id);
    CO_ASSERT_OK(active);
    CO_ASSERT_TRUE(active->empty());
  }());
}

TEST_F(TestMetaClient, SharedAndLegacySessionsRemainIndependent) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto session = SessionId::random();
    auto legacy = co_await metaClient_->create(rootUser, InodeId::root(), "mixed-interfaces", session, p644, O_RDWR);
    CO_ASSERT_OK(legacy);
    auto first = co_await metaClient_->openV2(rootUser, legacy->id, O_RDWR);
    CO_ASSERT_OK(first);
    auto second = co_await metaClient_->openV2(rootUser, legacy->id, O_RDWR);
    CO_ASSERT_OK(second);
    auto active = co_await sessions(legacy->id);
    CO_ASSERT_OK(active);
    CO_ASSERT_EQ(active->size(), 2);
    CO_AWAIT_ASSERT_OK(metaClient_->close(rootUser, legacy->id, session, false, false));
    active = co_await sessions(legacy->id);
    CO_ASSERT_OK(active);
    CO_ASSERT_EQ(active->size(), 1);
    CO_ASSERT_NE(active->front().sessionId, session);
    CO_AWAIT_ASSERT_OK(metaClient_->closeV2(rootUser, std::move(first->lease), false, {}, {}));
    active = co_await sessions(legacy->id);
    CO_ASSERT_OK(active);
    CO_ASSERT_EQ(active->size(), 1);
    CO_AWAIT_ASSERT_OK(metaClient_->closeV2(rootUser, std::move(second->lease), false, {}, {}));
    active = co_await sessions(legacy->id);
    CO_ASSERT_OK(active);
    CO_ASSERT_TRUE(active->empty());
  }());
}

TEST_F(TestMetaClient, SharedWriteLeaseLifecycle) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto existingFile = co_await metaClient_->stat(rootUser, InodeId::root(), "a/b/d", true);
    CO_ASSERT_OK(existingFile);
    auto first = co_await metaClient_->openV2(rootUser, existingFile->id, O_RDWR);
    CO_ASSERT_OK(first);
    auto ino = first->inode.id;
    auto initial = co_await sessions(ino);
    CO_ASSERT_OK(initial);
    CO_ASSERT_EQ(initial->size(), 1);
    auto uuid = initial->front().sessionId;

    auto second = co_await metaClient_->openV2(rootUser, ino, O_WRONLY);
    CO_ASSERT_OK(second);
    auto both = co_await sessions(ino);
    CO_ASSERT_OK(both);
    CO_ASSERT_EQ(both->size(), 1);
    CO_ASSERT_EQ(both->front().sessionId, uuid);

    auto mtime = UtcTime::fromMicroseconds(UtcClock::now().toMicroseconds() + 60000000).castGranularity(1_s);
    auto closed = co_await metaClient_->closeV2(rootUser, std::move(first->lease), true, {}, mtime);
    CO_ASSERT_OK(closed);
    CO_ASSERT_EQ(closed->mtime, mtime);
    auto remaining = co_await sessions(ino);
    CO_ASSERT_OK(remaining);
    CO_ASSERT_EQ(remaining->size(), 1);
    CO_AWAIT_ASSERT_OK(metaClient_->closeV2(rootUser, std::move(second->lease), false, {}, {}));
    auto empty = co_await sessions(ino);
    CO_ASSERT_OK(empty);
    CO_ASSERT_TRUE(empty->empty());
    CO_AWAIT_ASSERT_ERROR(StatusCode::kInvalidArg,
                          metaClient_->closeV2(rootUser, std::move(second->lease), false, {}, {}));

    auto reopened = co_await metaClient_->openV2(rootUser, ino, O_RDWR);
    CO_ASSERT_OK(reopened);
    auto fresh = co_await sessions(ino);
    CO_ASSERT_OK(fresh);
    CO_ASSERT_EQ(fresh->size(), 1);
    CO_ASSERT_NE(fresh->front().sessionId, uuid);
    CO_AWAIT_ASSERT_OK(metaClient_->closeV2(rootUser, std::move(reopened->lease), false, {}, {}));
  }());
}

TEST_F(TestMetaClient, SessionlessWriteClosePublishesChangesAndPreservesOtherSessions) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    metaConfig_.set_allow_sessionless_write_open(false);
    auto denied = co_await metaClient_->createV2(rootUser,
                                                 InodeId::root(),
                                                 "sessionless.json",
                                                 p644,
                                                 O_WRONLY | O_CREAT | O_EXCL,
                                                 std::nullopt,
                                                 true);
    CO_ASSERT_ERROR(denied, StatusCode::kNotSupported);
    metaConfig_.set_allow_sessionless_write_open(true);

    auto created = co_await metaClient_->createV2(rootUser,
                                                  InodeId::root(),
                                                  "sessionless.json",
                                                  p644,
                                                  O_WRONLY | O_CREAT | O_EXCL,
                                                  std::nullopt,
                                                  true);
    CO_ASSERT_OK(created);
    CO_ASSERT_TRUE(created->lease != nullptr);
    auto ino = created->inode.id;
    auto opened = co_await metaClient_->openV2(rootUser, ino, O_RDWR | O_TRUNC, true);
    CO_ASSERT_OK(opened);
    CO_ASSERT_TRUE(opened->needTruncate);
    CO_ASSERT_FALSE(opened->exclusiveWriteToken.has_value());
    auto active = co_await sessions(ino);
    CO_ASSERT_OK(active);
    CO_ASSERT_TRUE(active->empty());

    // The zero UUID claims sole writing for any target; a real token completes O_TRUNC only.
    CO_AWAIT_ASSERT_OK(metaClient_->truncate(rootUser, opened->inode, 0, Uuid::zero()));
    auto truncated = co_await metaClient_->stat(rootUser, ino, std::nullopt, true);
    CO_ASSERT_OK(truncated);
    CO_AWAIT_ASSERT_OK(metaClient_->truncate(rootUser, *truncated, 4096, Uuid::zero()));
    CO_AWAIT_ASSERT_ERROR(StatusCode::kInvalidArg, metaClient_->truncate(rootUser, *truncated, 4096, Uuid::random()));

    // A session-based open of the same inode is independent of the sessionless leases.
    auto shared = co_await metaClient_->openV2(rootUser, ino, O_RDWR);
    CO_ASSERT_OK(shared);
    auto mtime = UtcTime::fromMicroseconds(UtcClock::now().toMicroseconds() + 60000000).castGranularity(1_s);
    auto closed = co_await metaClient_->closeV2(rootUser, std::move(created->lease), true, mtime, mtime);
    CO_ASSERT_OK(closed);
    CO_ASSERT_EQ(closed->mtime, mtime);
    CO_ASSERT_EQ(closed->atime, mtime);
    auto laterRead = UtcTime::fromMicroseconds(mtime.toMicroseconds() + 1000000);
    auto clean = co_await metaClient_->closeV2(rootUser, std::move(opened->lease), false, laterRead, {});
    CO_ASSERT_OK(clean);
    CO_ASSERT_EQ(clean->atime, mtime);
    active = co_await sessions(ino);
    CO_ASSERT_OK(active);
    CO_ASSERT_EQ(active->size(), 1);
    CO_AWAIT_ASSERT_OK(metaClient_->closeV2(rootUser, std::move(shared->lease), false, {}, {}));
    active = co_await sessions(ino);
    CO_ASSERT_OK(active);
    CO_ASSERT_TRUE(active->empty());
  }());
}

TEST_F(TestMetaClient, SharedWriteLeaseConcurrentOpenAndClose) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto inode = co_await metaClient_->stat(rootUser, InodeId::root(), "a/b/d", true);
    CO_ASSERT_OK(inode);
    std::vector<CoTryTask<OpenResult>> opens;
    for (size_t i = 0; i < 32; ++i) opens.push_back(metaClient_->openV2(rootUser, inode->id, O_RDWR));
    auto results = co_await folly::coro::collectAllRange(std::move(opens));
    for (auto &result : results) CO_ASSERT_OK(result);
    auto active = co_await sessions(inode->id);
    CO_ASSERT_OK(active);
    CO_ASSERT_EQ(active->size(), 1);
    std::vector<CoTryTask<Inode>> closes;
    for (auto &result : results)
      closes.push_back(metaClient_->closeV2(rootUser, std::move(result->lease), false, {}, {}));
    auto closed = co_await folly::coro::collectAllRange(std::move(closes));
    for (auto &result : closed) CO_ASSERT_OK(result);
    auto empty = co_await sessions(inode->id);
    CO_ASSERT_OK(empty);
    CO_ASSERT_TRUE(empty->empty());
  }());
}

TEST_F(TestMetaClient, SharedWriteLeaseThreadedLifecycle) {
  auto inode = getInode("a/b/d", true);
  folly::CPUThreadPoolExecutor exec(8);
  auto worker = [&]() -> CoTask<void> {
    for (size_t i = 0; i < 32; ++i) {
      auto opened = co_await metaClient_->openV2(rootUser, inode.id, O_RDWR);
      CO_ASSERT_OK(opened);
      auto active = co_await sessions(inode.id);
      CO_ASSERT_OK(active);
      // A retired UUID may still be closing while another worker opens a new one.
      CO_ASSERT_FALSE(active->empty());
      CO_AWAIT_ASSERT_OK(metaClient_->closeV2(rootUser, std::move(opened->lease), false, {}, {}));
    }
  };
  std::vector<folly::SemiFuture<Void>> tasks;
  for (size_t i = 0; i < 8; ++i) tasks.push_back(worker().scheduleOn(&exec).start());
  for (auto &task : tasks) std::move(task).get();
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto empty = co_await sessions(inode.id);
    CO_ASSERT_OK(empty);
    CO_ASSERT_TRUE(empty->empty());
  }());
}

TEST_F(TestMetaClient, SharedWriteLeaseChecksEachOpen) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto existingFile = co_await metaClient_->stat(rootUser, InodeId::root(), "a/b/d", true);
    CO_ASSERT_OK(existingFile);
    auto first = co_await metaClient_->openV2(rootUser, existingFile->id, O_RDWR);
    CO_ASSERT_OK(first);
    auto ino = first->inode.id;
    CO_AWAIT_ASSERT_ERROR(MetaCode::kNoPermission, metaClient_->openV2(ua, ino, O_RDWR));
    CO_AWAIT_ASSERT_ERROR(StatusCode::kInvalidArg, metaClient_->openV2(rootUser, ino, O_RDWR | O_DIRECTORY));
    CO_AWAIT_ASSERT_OK(metaClient_->setPermission(rootUser, ino, {}, false, {}, {}, Permission(0444)));
    CO_AWAIT_ASSERT_ERROR(MetaCode::kNoPermission, metaClient_->openV2(ua, ino, O_WRONLY));
    auto after = co_await sessions(ino);
    CO_ASSERT_OK(after);
    CO_ASSERT_EQ(after->size(), 1);
    CO_AWAIT_ASSERT_OK(metaClient_->closeV2(rootUser, std::move(first->lease), false, {}, {}));
    auto empty = co_await sessions(ino);
    CO_ASSERT_OK(empty);
    CO_ASSERT_TRUE(empty->empty());
  }());
}

TEST_F(TestMetaClient, SharedWriteLeaseCreateAndHardLink) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto first = co_await metaClient_->createV2(rootUser, InodeId::root(), "shared", p644, O_RDWR | O_EXCL);
    CO_ASSERT_OK(first);
    auto ino = first->inode.id;
    CO_AWAIT_ASSERT_OK(metaClient_->hardLink(rootUser, ino, {}, InodeId::root(), "shared-link", true));
    auto second = co_await metaClient_->createV2(rootUser, InodeId::root(), "shared-link", p644, O_RDWR);
    CO_ASSERT_OK(second);
    CO_ASSERT_EQ(second->inode.id, ino);
    auto third = co_await metaClient_->createV2(rootUser, InodeId::root(), "shared", p644, O_RDWR);
    CO_ASSERT_OK(third);
    CO_AWAIT_ASSERT_ERROR(MetaCode::kExists,
                          metaClient_->createV2(rootUser, InodeId::root(), "shared", p644, O_RDWR | O_EXCL));
    auto active = co_await sessions(ino);
    CO_ASSERT_OK(active);
    CO_ASSERT_EQ(active->size(), 3);
    CO_AWAIT_ASSERT_OK(metaClient_->closeV2(rootUser, std::move(first->lease), false, {}, {}));
    CO_AWAIT_ASSERT_OK(metaClient_->closeV2(rootUser, std::move(second->lease), false, {}, {}));
    auto remaining = co_await sessions(ino);
    CO_ASSERT_OK(remaining);
    CO_ASSERT_EQ(remaining->size(), 1);
    CO_AWAIT_ASSERT_OK(metaClient_->closeV2(rootUser, std::move(third->lease), false, {}, {}));
    auto empty = co_await sessions(ino);
    CO_ASSERT_OK(empty);
    CO_ASSERT_TRUE(empty->empty());
  }());
}

TEST_F(TestMetaClient, SharedWriteLeaseReadOnlyAndTruncate) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto read = co_await metaClient_->createV2(rootUser, InodeId::root(), "shared-read", p644, O_RDONLY);
    CO_ASSERT_OK(read);
    CO_ASSERT_FALSE(read->lease);
    auto ino = read->inode.id;
    auto empty = co_await sessions(ino);
    CO_ASSERT_OK(empty);
    CO_ASSERT_TRUE(empty->empty());
    auto first = co_await metaClient_->openV2(rootUser, ino, O_RDWR);
    CO_ASSERT_OK(first);
    auto version = first->inode.asFile().truncateVer;
    auto trunc = co_await metaClient_->openV2(rootUser, ino, O_RDWR | O_TRUNC);
    CO_ASSERT_OK(trunc);
    CO_ASSERT_TRUE(trunc->needTruncate);
    CO_ASSERT_EQ(trunc->inode.asFile().truncateVer, version);
    auto completed = co_await metaClient_->truncate(rootUser, trunc->inode, 0, trunc->exclusiveWriteToken);
    CO_ASSERT_OK(completed);
    CO_ASSERT_GT(completed->asFile().truncateVer, version);
    auto active = co_await sessions(ino);
    CO_ASSERT_OK(active);
    CO_ASSERT_EQ(active->size(), 1);
    CO_AWAIT_ASSERT_ERROR(StatusCode::kInvalidArg, metaClient_->openV2(rootUser, ino, O_RDONLY));
    CO_AWAIT_ASSERT_OK(metaClient_->closeV2(rootUser, std::move(first->lease), false, {}, {}));
    CO_AWAIT_ASSERT_OK(metaClient_->closeV2(rootUser, std::move(trunc->lease), false, {}, {}));
  }());
}

TEST_F(TestMetaClient, SharedWriteLeaseCreateTruncateUsesReturnedInode) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto before = co_await metaClient_->stat(rootUser, InodeId::root(), "a/b/d", true);
    CO_ASSERT_OK(before);
    auto opened = co_await metaClient_->createV2(rootUser, InodeId::root(), "a/b/d", p644, O_RDWR | O_TRUNC);
    CO_ASSERT_OK(opened);
    CO_ASSERT_EQ(opened->inode.id, before->id);
    CO_ASSERT_TRUE(opened->needTruncate);
    auto truncated = co_await metaClient_->truncate(rootUser, opened->inode, 0, opened->exclusiveWriteToken);
    CO_ASSERT_OK(truncated);
    CO_ASSERT_EQ(truncated->id, before->id);
    CO_ASSERT_EQ(truncated->asFile().length, 0);
    CO_ASSERT_GT(truncated->asFile().truncateVer, before->asFile().truncateVer);
    auto second = co_await metaClient_->openV2(rootUser, opened->inode.id, O_RDWR);
    CO_ASSERT_OK(second);
    auto active = co_await sessions(opened->inode.id);
    CO_ASSERT_OK(active);
    CO_ASSERT_EQ(active->size(), 1);
    CO_AWAIT_ASSERT_OK(metaClient_->closeV2(rootUser, std::move(opened->lease), false, {}, {}));
    CO_AWAIT_ASSERT_OK(metaClient_->closeV2(rootUser, std::move(second->lease), false, {}, {}));
    auto empty = co_await sessions(opened->inode.id);
    CO_ASSERT_OK(empty);
    CO_ASSERT_TRUE(empty->empty());
  }());
}

TEST_F(TestMetaClient, SharedWriteLeaseClientsStayIndependent) {
  serde::ClientMockContext ctx;
  ctx.setService(std::make_unique<meta::server::MetaSerdeService>(*metaOperator_));
  MetaClientImpl other(ClientId::random(),
                       metaClientConfig_,
                       std::make_unique<MetaClientImpl::StubFactory>(ctx),
                       mgmtdClient_,
                       storageClient_,
                       true);
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto existingFile = co_await metaClient_->stat(rootUser, InodeId::root(), "a/b/d", true);
    CO_ASSERT_OK(existingFile);
    auto first = co_await metaClient_->openV2(rootUser, existingFile->id, O_RDWR);
    CO_ASSERT_OK(first);
    auto second = co_await other.openV2(rootUser, first->inode.id, O_RDWR);
    CO_ASSERT_OK(second);
    auto both = co_await sessions(first->inode.id);
    CO_ASSERT_OK(both);
    CO_ASSERT_EQ(both->size(), 2);
    CO_AWAIT_ASSERT_OK(metaClient_->closeV2(rootUser, std::move(first->lease), false, {}, {}));
    auto remaining = co_await sessions(first->inode.id);
    CO_ASSERT_OK(remaining);
    CO_ASSERT_EQ(remaining->size(), 1);
    CO_AWAIT_ASSERT_OK(other.closeV2(rootUser, std::move(second->lease), false, {}, {}));
    auto empty = co_await sessions(first->inode.id);
    CO_ASSERT_OK(empty);
    CO_ASSERT_TRUE(empty->empty());
  }());
}

TEST_F(TestMetaClient, SharedWriteLeaseReuseInvalidatesPendingTruncate) {
  metaConfig_.set_otrunc_completion_hint(true);
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto inode = co_await metaClient_->stat(rootUser, InodeId::root(), "a/b/d", true);
    CO_ASSERT_OK(inode);
    // Start a truncate without completing its client-side storage work yet.
    for (int flags : {O_RDWR, O_RDWR | O_TRUNC}) {
      auto client = ClientId::random();
      auto session = SessionId::random();
      OpenReq initial(rootUser, PathAt(inode->id), SessionInfo(client, session), O_RDWR | O_TRUNC, true);
      initial.client = client;
      auto opened = co_await metaOperator_->open(initial);
      CO_ASSERT_OK(opened);
      CO_ASSERT_TRUE(opened->exclusiveWriteToken.has_value());
      auto before = co_await sessions(inode->id);
      CO_ASSERT_OK(before);
      CO_ASSERT_EQ(before->size(), 1);
      auto reused = initial;
      reused.flags = flags;
      auto joined = co_await metaOperator_->open(reused);
      CO_ASSERT_OK(joined);
      CO_ASSERT_FALSE(joined->exclusiveWriteToken.has_value());
      CO_ASSERT_FALSE(joined->stat.asFile().exclusiveWriteToken.has_value());
      auto after = co_await sessions(inode->id);
      CO_ASSERT_OK(after);
      CO_ASSERT_EQ(after->size(), 1);
      CloseReq close(rootUser, inode->id, SessionInfo(client, session), false, {}, {});
      close.client = client;
      CO_AWAIT_ASSERT_OK(metaOperator_->close(close));
    }
  }());
}

TEST_F(TestMetaClient, SharedWriteLeaseClosePreservesLengthHints) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto existingFile = co_await metaClient_->stat(rootUser, InodeId::root(), "a/b/d", true);
    CO_ASSERT_OK(existingFile);
    auto first = co_await metaClient_->openV2(rootUser, existingFile->id, O_RDWR);
    CO_ASSERT_OK(first);
    auto second = co_await metaClient_->openV2(rootUser, first->inode.id, O_RDWR);
    CO_ASSERT_OK(second);
    auto version = first->inode.asFile().truncateVer;
    auto intermediate =
        co_await metaClient_->closeV2(rootUser, std::move(first->lease), true, {}, {}, VersionedLength{1024, version});
    CO_ASSERT_OK(intermediate);
    CO_ASSERT_EQ(intermediate->asFile().length, 1024);
    auto last =
        co_await metaClient_->closeV2(rootUser, std::move(second->lease), true, {}, {}, VersionedLength{2048, version});
    CO_ASSERT_OK(last);
    CO_ASSERT_EQ(last->asFile().length, 2048);
  }());
}

class TestSharedWriteLeaseFailures : public TestMetaClient {
 protected:
  struct Injection {
    std::atomic<bool> failOpen{false};
    std::atomic<bool> timeoutNextOpen{false};
    std::atomic<bool> timeoutNextCreate{false};
    std::atomic<bool> blockOpen{false};
    std::atomic<bool> rejectBlockedOpen{false};
    std::atomic<size_t> truncateRequests{0};
    std::atomic<size_t> statRequests{0};
    std::atomic<bool> failTruncate{false};
    std::atomic<bool> failClose{false};
    std::atomic<bool> blockClose{false};
    std::atomic<size_t> sessionCloses{0};
    std::atomic<size_t> metadataCloses{0};
    std::atomic<size_t> prunes{0};
    std::mutex pruneMutex;
    std::vector<std::pair<SessionId, SteadyTime>> pruneRecords;
    std::vector<std::pair<SessionId, SteadyTime>> observedPrunes() {
      std::lock_guard lock(pruneMutex);
      return pruneRecords;
    }
    folly::coro::Baton openEntered;
    folly::coro::Baton openContinue;
    folly::coro::Baton closeEntered;
    folly::coro::Baton closeContinue;
  };
  class Service : public meta::MockMetaService {
   public:
    Service(meta::server::MetaOperator &meta, Injection &injection)
        : meta_(meta),
          injection_(injection) {}
    CoTryTask<OpenRsp> open(serde::CallContext &, const OpenReq &req) override {
      if (injection_.blockOpen.exchange(false)) {
        injection_.openEntered.post();
        co_await injection_.openContinue;
        if (injection_.rejectBlockedOpen) co_return makeError(MetaCode::kNoPermission);
      }
      if (injection_.failOpen || injection_.timeoutNextOpen.exchange(false)) co_return makeError(RPCCode::kTimeout);
      co_return co_await meta_.open(req);
    }
    CoTryTask<CreateRsp> create(serde::CallContext &, const CreateReq &req) override {
      if (injection_.timeoutNextCreate.exchange(false)) co_return makeError(RPCCode::kTimeout);
      co_return co_await meta_.create(req);
    }
    CoTryTask<StatRsp> stat(serde::CallContext &, const StatReq &req) override {
      ++injection_.statRequests;
      co_return co_await meta_.stat(req);
    }
    CoTryTask<TruncateRsp> truncate(serde::CallContext &, const TruncateReq &) override {
      ++injection_.truncateRequests;
      co_return makeError(StatusCode::kNotImplemented, "deprecated truncate RPC");
    }
    CoTryTask<SyncRsp> sync(serde::CallContext &, const SyncReq &req) override {
      if (req.truncated && injection_.failTruncate) co_return makeError(MetaCode::kNoPermission);
      co_return co_await meta_.sync(req);
    }
    CoTryTask<CloseRsp> close(serde::CallContext &, const CloseReq &req) override {
      // A Close RPC without a session only acknowledges metadata; it must not
      // count as releasing the shared write session.
      if (req.session) {
        ++injection_.sessionCloses;
      } else {
        ++injection_.metadataCloses;
      }
      if (injection_.blockClose.exchange(false)) {
        injection_.closeEntered.post();
        co_await injection_.closeContinue;
      }
      if (injection_.failClose) co_return makeError(RPCCode::kTimeout);
      co_return co_await meta_.close(req);
    }
    CoTryTask<PruneSessionRsp> pruneSession(serde::CallContext &, const PruneSessionReq &req) override {
      auto receivedAt = SteadyClock::now();
      injection_.prunes += req.sessions.size();
      auto result = co_await meta_.pruneSession(req);
      if (!result.hasError()) {
        std::lock_guard lock(injection_.pruneMutex);
        for (auto session : req.sessions) injection_.pruneRecords.emplace_back(session, receivedAt);
      }
      co_return result;
    }

   private:
    meta::server::MetaOperator &meta_;
    Injection &injection_;
  };

  TestSharedWriteLeaseFailures() {
    metaClientConfig_.retry_default().set_retry_total_time(10_ms);
    metaClientConfig_.retry_default().set_retry_init_wait(1_ms);
    metaClientConfig_.retry_default().set_retry_max_wait(1_ms);
    metaClientConfig_.retry_default().set_retry_fast(1_ms);
    metaClientConfig_.background_closer().set_task_scan(1_ms);
    metaClientConfig_.background_closer().set_retry_first_wait(1_ms);
    metaClientConfig_.background_closer().set_retry_max_wait(1_ms);
    metaClientConfig_.background_closer().set_prune_session_batch_count(1);
    metaClientConfig_.background_closer().set_prune_session_delay(20_ms);
    serde::ClientMockContext ctx;
    ctx.setService(std::make_unique<Service>(*metaOperator_, injection_));
    metaClient_ = std::make_unique<MetaClientImpl>(ClientId::random(),
                                                   metaClientConfig_,
                                                   std::make_unique<MetaClientImpl::StubFactory>(ctx),
                                                   mgmtdClient_,
                                                   storageClient_,
                                                   true);
    metaClient_->start(exec_);
  }
  ~TestSharedWriteLeaseFailures() override { metaClient_->stop(); }
  Injection injection_;
};

TEST_F(TestSharedWriteLeaseFailures, ExistingOpenProtocolReusesSameSessionKey) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto existingFile = co_await metaClient_->stat(rootUser, InodeId::root(), "a/b/d", true);
    CO_ASSERT_OK(existingFile);
    auto first = co_await metaClient_->openV2(rootUser, existingFile->id, O_RDWR);
    CO_ASSERT_OK(first);
    auto ino = first->inode.id;
    auto second = co_await metaClient_->openV2(rootUser, ino, O_RDWR);
    CO_ASSERT_OK(second);
    auto active = co_await sessions(ino);
    CO_ASSERT_OK(active);
    CO_ASSERT_EQ(active->size(), 1);
    CO_AWAIT_ASSERT_OK(metaClient_->closeV2(rootUser, std::move(first->lease), false, {}, {}));
    auto remaining = co_await sessions(ino);
    CO_ASSERT_OK(remaining);
    CO_ASSERT_EQ(remaining->size(), 1);
    CO_AWAIT_ASSERT_OK(metaClient_->closeV2(rootUser, std::move(second->lease), false, {}, {}));
    auto empty = co_await sessions(ino);
    CO_ASSERT_OK(empty);
    CO_ASSERT_TRUE(empty->empty());
  }());
}

TEST_F(TestSharedWriteLeaseFailures, CreateSeedsInodeReuseWithoutClosingOtherSessions) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto inode = co_await metaClient_->stat(rootUser, InodeId::root(), "a/b/d", true);
    CO_ASSERT_OK(inode);
    for (bool createFirst : {false, true}) {
      injection_.sessionCloses = 0;
      auto seed = createFirst ? co_await metaClient_->createV2(rootUser, InodeId::root(), "a/b/d", p644, O_RDWR)
                              : co_await metaClient_->openV2(rootUser, inode->id, O_RDWR);
      CO_ASSERT_OK(seed);
      auto extra = co_await metaClient_->createV2(rootUser, InodeId::root(), "a/b/d", p644, O_RDWR);
      CO_ASSERT_OK(extra);
      auto first = co_await metaClient_->openV2(rootUser, seed->inode.id, O_RDWR);
      CO_ASSERT_OK(first);
      auto second = co_await metaClient_->openV2(rootUser, seed->inode.id, O_RDWR);
      CO_ASSERT_OK(second);
      auto active = co_await sessions(seed->inode.id);
      CO_ASSERT_OK(active);
      CO_ASSERT_EQ(active->size(), 2);
      CO_ASSERT_EQ(injection_.sessionCloses.load(), 0);
      CO_AWAIT_ASSERT_OK(metaClient_->closeV2(rootUser, std::move(extra->lease), false, {}, {}));
      CO_ASSERT_EQ(injection_.sessionCloses.load(), 1);
      // Closing the independent session must not remove the registered group.
      auto third = co_await metaClient_->openV2(rootUser, seed->inode.id, O_RDWR);
      CO_ASSERT_OK(third);
      active = co_await sessions(seed->inode.id);
      CO_ASSERT_OK(active);
      CO_ASSERT_EQ(active->size(), 1);
      CO_ASSERT_EQ(injection_.sessionCloses.load(), 1);
      CO_AWAIT_ASSERT_OK(metaClient_->closeV2(rootUser, std::move(seed->lease), false, {}, {}));
      CO_AWAIT_ASSERT_OK(metaClient_->closeV2(rootUser, std::move(first->lease), false, {}, {}));
      CO_AWAIT_ASSERT_OK(metaClient_->closeV2(rootUser, std::move(second->lease), false, {}, {}));
      CO_ASSERT_EQ(injection_.sessionCloses.load(), 1);
      CO_AWAIT_ASSERT_OK(metaClient_->closeV2(rootUser, std::move(third->lease), false, {}, {}));
      CO_ASSERT_EQ(injection_.sessionCloses.load(), 2);
      active = co_await sessions(first->inode.id);
      CO_ASSERT_OK(active);
      CO_ASSERT_TRUE(active->empty());
    }
  }());
}

TEST_F(TestSharedWriteLeaseFailures, FailedReuseDoesNotCloseOrPruneLiveSession) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto existingFile = co_await metaClient_->stat(rootUser, InodeId::root(), "a/b/d", true);
    CO_ASSERT_OK(existingFile);
    auto first = co_await metaClient_->openV2(rootUser, existingFile->id, O_RDWR);
    CO_ASSERT_OK(first);
    injection_.failOpen = true;
    auto failed = co_await metaClient_->openV2(rootUser, first->inode.id, O_RDWR);
    CO_ASSERT_TRUE(failed.hasError());
    injection_.failOpen = false;
    CO_AWAIT_ASSERT_ERROR(MetaCode::kNoPermission, metaClient_->openV2(ua, first->inode.id, O_RDWR | O_TRUNC));
    injection_.failTruncate = true;
    auto opened = co_await metaClient_->openV2(rootUser, first->inode.id, O_RDWR | O_TRUNC);
    CO_ASSERT_OK(opened);
    CO_ASSERT_TRUE(opened->needTruncate);
    bool changed = false;
    CO_AWAIT_ASSERT_ERROR(MetaCode::kNoPermission,
                          metaClient_->truncate(rootUser, opened->inode, 0, opened->exclusiveWriteToken, &changed));
    CO_ASSERT_TRUE(changed);
    injection_.failTruncate = false;
    CO_AWAIT_ASSERT_OK(metaClient_->closeV2(rootUser, std::move(opened->lease), false, {}, {}));
    CO_ASSERT_EQ(injection_.sessionCloses.load(), 0);
    CO_ASSERT_EQ(injection_.prunes.load(), 0);
    auto active = co_await sessions(first->inode.id);
    CO_ASSERT_OK(active);
    CO_ASSERT_EQ(active->size(), 1);
    CO_AWAIT_ASSERT_OK(metaClient_->closeV2(rootUser, std::move(first->lease), false, {}, {}));
    auto empty = co_await sessions(first->inode.id);
    CO_ASSERT_OK(empty);
    CO_ASSERT_TRUE(empty->empty());
  }());
}

TEST_F(TestSharedWriteLeaseFailures, UncertainReusePrunesOnlyAfterLastReferenceAndDelay) {
  const auto delay = 100_ms;
  metaClientConfig_.background_closer().set_prune_session_delay(delay);
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto inode = co_await metaClient_->stat(rootUser, InodeId::root(), "a/b/d", true);
    CO_ASSERT_OK(inode);
    auto opened = co_await metaClient_->openV2(rootUser, inode->id, O_RDWR);
    CO_ASSERT_OK(opened);
    auto initial = co_await sessions(inode->id);
    CO_ASSERT_OK(initial);
    CO_ASSERT_EQ(initial->size(), 1);
    auto old = initial->front();

    injection_.failOpen = true;
    auto failed = co_await metaClient_->openV2(rootUser, inode->id, O_RDWR);
    CO_ASSERT_TRUE(failed.hasError());
    injection_.failOpen = false;
    co_await folly::coro::sleep((delay + 20_ms).asMs());
    CO_ASSERT_TRUE(injection_.observedPrunes().empty());
    // A later successful open must not clear the group's uncertainty.
    auto reused = co_await metaClient_->openV2(rootUser, inode->id, O_RDWR);
    CO_ASSERT_OK(reused);
    CO_AWAIT_ASSERT_OK(metaClient_->closeV2(rootUser, std::move(reused->lease), false, {}, {}));
    CO_ASSERT_TRUE(injection_.observedPrunes().empty());

    auto retiredAt = SteadyClock::now();
    auto closed = co_await metaClient_->closeV2(rootUser,
                                                std::move(opened->lease),
                                                true,
                                                {},
                                                {},
                                                VersionedLength{4096, inode->asFile().truncateVer});
    CO_ASSERT_OK(closed);
    // Prune supplements the normal close; its metadata update must still happen.
    CO_ASSERT_EQ(closed->asFile().length, 4096);
    auto fresh = co_await metaClient_->openV2(rootUser, inode->id, O_RDWR);
    CO_ASSERT_OK(fresh);
    auto active = co_await sessions(inode->id);
    CO_ASSERT_OK(active);
    CO_ASSERT_EQ(active->size(), 1);
    auto current = active->front().sessionId;
    CO_ASSERT_NE(current, old.sessionId);

    // Model an old timed-out RPC committing after its foreground close.
    OpenReq late(rootUser, PathAt(inode->id), SessionInfo(old.clientId, old.sessionId), O_RDWR, true);
    late.client = old.clientId;
    CO_AWAIT_ASSERT_OK(metaOperator_->open(late));
    auto deadline = SteadyClock::now() + 5_s;
    while (injection_.observedPrunes().empty() && SteadyClock::now() < deadline) {
      co_await folly::coro::sleep(std::chrono::milliseconds(5));
    }
    auto pruned = injection_.observedPrunes();
    CO_ASSERT_EQ(pruned.size(), 1);
    CO_ASSERT_EQ(pruned.front().first, old.sessionId);
    // The fixture seals a batch at one session; fullness must not bypass this delay.
    CO_ASSERT_TRUE(pruned.front().second >= retiredAt + delay);
    active = co_await sessions(inode->id);
    CO_ASSERT_OK(active);
    CO_ASSERT_TRUE(
        std::any_of(active->begin(), active->end(), [&](const auto &session) { return session.sessionId == current; }));
    CO_AWAIT_ASSERT_OK(metaClient_->close(rootUser, inode->id, old.sessionId, false, false));
    CO_AWAIT_ASSERT_OK(metaClient_->closeV2(rootUser, std::move(fresh->lease), false, {}, {}));
    co_await folly::coro::sleep((delay + 20_ms).asMs());
    CO_ASSERT_EQ(injection_.observedPrunes().size(), 1);
  }());
}

TEST_F(TestSharedWriteLeaseFailures, SuccessfulRetriesRetainPruneUntilV2SessionRetires) {
  metaClientConfig_.retry_default().set_retry_total_time(1_s);
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto inode = co_await metaClient_->stat(rootUser, InodeId::root(), "a/b/d", true);
    CO_ASSERT_OK(inode);
    for (int mode = 0; mode < 3; ++mode) {
      std::optional<OpenResult> first;
      if (mode == 2) {
        auto opened = co_await metaClient_->openV2(rootUser, inode->id, O_RDWR);
        CO_ASSERT_OK(opened);
        first.emplace(std::move(*opened));
      }
      if (mode == 1)
        injection_.timeoutNextCreate = true;
      else
        injection_.timeoutNextOpen = true;
      auto opened = mode == 1 ? co_await metaClient_->createV2(rootUser, InodeId::root(), "a/b/d", p644, O_RDWR)
                              : co_await metaClient_->openV2(rootUser, inode->id, O_RDWR);
      CO_ASSERT_OK(opened);
      auto active = co_await sessions(inode->id);
      CO_ASSERT_OK(active);
      CO_ASSERT_EQ(active->size(), 1);
      auto session = active->front().sessionId;
      if (first) CO_AWAIT_ASSERT_OK(metaClient_->closeV2(rootUser, std::move(first->lease), false, {}, {}));
      CO_ASSERT_EQ(injection_.observedPrunes().size(), size_t(mode));
      auto retiredAt = SteadyClock::now();
      CO_AWAIT_ASSERT_OK(metaClient_->closeV2(rootUser, std::move(opened->lease), false, {}, {}));
      auto deadline = SteadyClock::now() + 5_s;
      while (injection_.observedPrunes().size() <= size_t(mode) && SteadyClock::now() < deadline) {
        co_await folly::coro::sleep(std::chrono::milliseconds(5));
      }
      auto pruned = injection_.observedPrunes();
      CO_ASSERT_EQ(pruned.size(), size_t(mode + 1));
      CO_ASSERT_EQ(pruned.back().first, session);
      CO_ASSERT_TRUE(pruned.back().second >= retiredAt + metaClientConfig_.background_closer().prune_session_delay());
    }
  }());
}

TEST_F(TestSharedWriteLeaseFailures, FailedExplicitCreateTruncateDoesNotCloseOtherHandles) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto existingFile = co_await metaClient_->stat(rootUser, InodeId::root(), "a/b/d", true);
    CO_ASSERT_OK(existingFile);
    auto first = co_await metaClient_->openV2(rootUser, existingFile->id, O_RDWR);
    CO_ASSERT_OK(first);
    injection_.failTruncate = true;
    auto created = co_await metaClient_->createV2(rootUser, InodeId::root(), "a/b/d", p644, O_RDWR | O_TRUNC);
    CO_ASSERT_OK(created);
    CO_ASSERT_TRUE(created->needTruncate);
    bool changed = false;
    CO_AWAIT_ASSERT_ERROR(MetaCode::kNoPermission,
                          metaClient_->truncate(rootUser, created->inode, 0, created->exclusiveWriteToken, &changed));
    CO_ASSERT_TRUE(changed);
    injection_.failTruncate = false;
    CO_AWAIT_ASSERT_OK(metaClient_->closeV2(rootUser, std::move(created->lease), false, {}, {}));
    auto active = co_await sessions(first->inode.id);
    CO_ASSERT_OK(active);
    CO_ASSERT_EQ(active->size(), 1);
    CO_AWAIT_ASSERT_OK(metaClient_->closeV2(rootUser, std::move(first->lease), false, {}, {}));
  }());
}

TEST_F(TestSharedWriteLeaseFailures, BackgroundCloseCannotDeleteReopenedLease) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto existingFile = co_await metaClient_->stat(rootUser, InodeId::root(), "a/b/d", true);
    CO_ASSERT_OK(existingFile);
    auto first = co_await metaClient_->openV2(rootUser, existingFile->id, O_RDWR);
    CO_ASSERT_OK(first);
    auto ino = first->inode.id;
    auto initial = co_await sessions(ino);
    CO_ASSERT_OK(initial);
    auto old = initial->front().sessionId;
    injection_.failClose = true;
    auto failed = co_await metaClient_->closeV2(rootUser, std::move(first->lease), false, {}, {});
    CO_ASSERT_TRUE(failed.hasError());
    auto reopened = co_await metaClient_->openV2(rootUser, ino, O_RDWR);
    CO_ASSERT_OK(reopened);
    auto both = co_await sessions(ino);
    CO_ASSERT_OK(both);
    CO_ASSERT_EQ(both->size(), 2);
    injection_.failClose = false;
    auto deadline = SteadyClock::now() + 5_s;
    while (true) {
      auto active = co_await sessions(ino);
      CO_ASSERT_OK(active);
      if (active->size() == 1) {
        CO_ASSERT_NE(active->front().sessionId, old);
        break;
      }
      CO_ASSERT_LT(SteadyClock::now(), deadline);
      co_await folly::coro::sleep(std::chrono::milliseconds(5));
    }
    CO_AWAIT_ASSERT_OK(metaClient_->closeV2(rootUser, std::move(reopened->lease), false, {}, {}));
    auto empty = co_await sessions(ino);
    CO_ASSERT_OK(empty);
    CO_ASSERT_TRUE(empty->empty());
  }());
}

TEST_F(TestSharedWriteLeaseFailures, ReusedOpenReservesSessionWithoutBlockingOtherOpensOrClose) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto existingFile = co_await metaClient_->stat(rootUser, InodeId::root(), "a/b/d", true);
    CO_ASSERT_OK(existingFile);
    auto ino = existingFile->id;
    auto first = co_await metaClient_->openV2(rootUser, ino, O_RDWR);
    CO_ASSERT_OK(first);
    auto initial = co_await sessions(ino);
    CO_ASSERT_OK(initial);
    auto session = initial->front().sessionId;
    injection_.blockOpen = true;
    auto progress = [&]() -> CoTask<void> {
      co_await injection_.openEntered;
      SCOPE_EXIT { injection_.openContinue.post(); };
      auto third = co_await metaClient_->openV2(rootUser, ino, O_RDWR);
      CO_ASSERT_OK(third);
      CO_AWAIT_ASSERT_OK(metaClient_->closeV2(rootUser, std::move(third->lease), false, {}, {}));
      CO_AWAIT_ASSERT_OK(metaClient_->closeV2(rootUser, std::move(first->lease), false, {}, {}));
      // Only the pending open owns a reference now; its session must remain live.
      CO_ASSERT_EQ(injection_.sessionCloses.load(), 0);
      auto active = co_await sessions(ino);
      CO_ASSERT_OK(active);
      CO_ASSERT_EQ(active->size(), 1);
      CO_ASSERT_EQ(active->front().sessionId, session);
    };
    auto [opened, ignored] = co_await folly::coro::collectAll(metaClient_->openV2(rootUser, ino, O_RDWR), progress());
    CO_ASSERT_OK(opened);
    CO_AWAIT_ASSERT_OK(metaClient_->closeV2(rootUser, std::move(opened->lease), false, {}, {}));
    CO_ASSERT_EQ(injection_.sessionCloses.load(), 1);
    auto empty = co_await sessions(ino);
    CO_ASSERT_OK(empty);
    CO_ASSERT_TRUE(empty->empty());
  }());
}

TEST_F(TestSharedWriteLeaseFailures, FailedReusedOpenReleasesLastReservation) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto existingFile = co_await metaClient_->stat(rootUser, InodeId::root(), "a/b/d", true);
    CO_ASSERT_OK(existingFile);
    auto ino = existingFile->id;
    auto first = co_await metaClient_->openV2(rootUser, ino, O_RDWR);
    CO_ASSERT_OK(first);
    injection_.blockOpen = true;
    injection_.rejectBlockedOpen = true;
    auto release = [&]() -> CoTask<void> {
      co_await injection_.openEntered;
      SCOPE_EXIT { injection_.openContinue.post(); };
      CO_AWAIT_ASSERT_OK(metaClient_->closeV2(rootUser, std::move(first->lease), false, {}, {}));
      CO_ASSERT_EQ(injection_.sessionCloses.load(), 0);
      auto active = co_await sessions(ino);
      CO_ASSERT_OK(active);
      CO_ASSERT_EQ(active->size(), 1);
    };
    auto [opened, ignored] = co_await folly::coro::collectAll(metaClient_->openV2(rootUser, ino, O_RDWR), release());
    CO_ASSERT_ERROR(opened, MetaCode::kNoPermission);
    CO_ASSERT_EQ(injection_.sessionCloses.load(), 1);
    CO_ASSERT_EQ(injection_.prunes.load(), 0);
    auto empty = co_await sessions(ino);
    CO_ASSERT_OK(empty);
    CO_ASSERT_TRUE(empty->empty());
    auto reopened = co_await metaClient_->openV2(rootUser, ino, O_RDWR);
    CO_ASSERT_OK(reopened);
    CO_AWAIT_ASSERT_OK(metaClient_->closeV2(rootUser, std::move(reopened->lease), false, {}, {}));
  }());
}

TEST_F(TestSharedWriteLeaseFailures, UncertainLastOpenReservationSchedulesPrune) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto inode = co_await metaClient_->stat(rootUser, InodeId::root(), "a/b/d", true);
    CO_ASSERT_OK(inode);
    auto first = co_await metaClient_->openV2(rootUser, inode->id, O_RDWR);
    CO_ASSERT_OK(first);
    auto initial = co_await sessions(inode->id);
    CO_ASSERT_OK(initial);
    auto session = initial->front().sessionId;
    injection_.blockOpen = true;
    injection_.failOpen = true;
    auto release = [&]() -> CoTask<void> {
      co_await injection_.openEntered;
      SCOPE_EXIT { injection_.openContinue.post(); };
      CO_AWAIT_ASSERT_OK(metaClient_->closeV2(rootUser, std::move(first->lease), false, {}, {}));
      CO_ASSERT_EQ(injection_.sessionCloses.load(), 0);
      CO_ASSERT_TRUE(injection_.observedPrunes().empty());
    };
    auto [opened, ignored] =
        co_await folly::coro::collectAll(metaClient_->openV2(rootUser, inode->id, O_RDWR), release());
    CO_ASSERT_TRUE(opened.hasError());
    injection_.failOpen = false;
    CO_ASSERT_EQ(injection_.sessionCloses.load(), 1);
    auto deadline = SteadyClock::now() + 5_s;
    while (injection_.observedPrunes().empty() && SteadyClock::now() < deadline) {
      co_await folly::coro::sleep(std::chrono::milliseconds(5));
    }
    auto pruned = injection_.observedPrunes();
    CO_ASSERT_EQ(pruned.size(), 1);
    CO_ASSERT_EQ(pruned.front().first, session);
    auto empty = co_await sessions(inode->id);
    CO_ASSERT_OK(empty);
    CO_ASSERT_TRUE(empty->empty());
  }());
}

TEST_F(TestSharedWriteLeaseFailures, IntermediateCloseDoesNotBlockOpen) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto existingFile = co_await metaClient_->stat(rootUser, InodeId::root(), "a/b/d", true);
    CO_ASSERT_OK(existingFile);
    auto ino = existingFile->id;
    auto first = co_await metaClient_->openV2(rootUser, ino, O_RDWR);
    CO_ASSERT_OK(first);
    auto second = co_await metaClient_->openV2(rootUser, ino, O_RDWR);
    CO_ASSERT_OK(second);
    injection_.blockClose = true;
    auto progress = [&]() -> CoTask<void> {
      co_await injection_.closeEntered;
      SCOPE_EXIT { injection_.closeContinue.post(); };
      CO_ASSERT_EQ(injection_.metadataCloses.load(), 1);
      auto third = co_await metaClient_->openV2(rootUser, ino, O_RDWR);
      CO_ASSERT_OK(third);
      CO_AWAIT_ASSERT_OK(metaClient_->closeV2(rootUser, std::move(third->lease), false, {}, {}));
      auto active = co_await sessions(ino);
      CO_ASSERT_OK(active);
      CO_ASSERT_EQ(active->size(), 1);
      CO_ASSERT_EQ(injection_.sessionCloses.load(), 0);
    };
    auto [closed, ignored] =
        co_await folly::coro::collectAll(metaClient_->closeV2(rootUser, std::move(first->lease), false, {}, {}),
                                         progress());
    CO_ASSERT_OK(closed);
    CO_ASSERT_EQ(injection_.metadataCloses.load(), 2);
    CO_AWAIT_ASSERT_OK(metaClient_->closeV2(rootUser, std::move(second->lease), false, {}, {}));
    CO_ASSERT_EQ(injection_.sessionCloses.load(), 1);
    auto empty = co_await sessions(ino);
    CO_ASSERT_OK(empty);
    CO_ASSERT_TRUE(empty->empty());
  }());
}

TEST_F(TestSharedWriteLeaseFailures, OpenDoesNotWaitForLastClose) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto existingFile = co_await metaClient_->stat(rootUser, InodeId::root(), "a/b/d", true);
    CO_ASSERT_OK(existingFile);
    auto first = co_await metaClient_->openV2(rootUser, existingFile->id, O_RDWR);
    CO_ASSERT_OK(first);
    auto ino = first->inode.id;
    auto initial = co_await sessions(ino);
    CO_ASSERT_OK(initial);
    auto old = initial->front().sessionId;
    std::optional<OpenResult> reopened;
    injection_.blockClose = true;
    auto reopen = [&]() -> CoTask<void> {
      co_await injection_.closeEntered;
      SCOPE_EXIT { injection_.closeContinue.post(); };
      auto opened = co_await metaClient_->openV2(rootUser, ino, O_RDWR);
      CO_ASSERT_OK(opened);
      reopened.emplace(std::move(*opened));
      auto active = co_await sessions(ino);
      CO_ASSERT_OK(active);
      CO_ASSERT_EQ(active->size(), 2);
    };
    auto [closed, ignored] =
        co_await folly::coro::collectAll(metaClient_->closeV2(rootUser, std::move(first->lease), false, {}, {}),
                                         reopen());
    CO_ASSERT_OK(closed);
    CO_ASSERT_TRUE(reopened.has_value());
    auto remaining = co_await sessions(ino);
    CO_ASSERT_OK(remaining);
    CO_ASSERT_EQ(remaining->size(), 1);
    CO_ASSERT_NE(remaining->front().sessionId, old);
    // Completion of the old close must not erase the newly registered group.
    auto reused = co_await metaClient_->openV2(rootUser, ino, O_RDWR);
    CO_ASSERT_OK(reused);
    auto active = co_await sessions(ino);
    CO_ASSERT_OK(active);
    CO_ASSERT_EQ(active->size(), 1);
    CO_AWAIT_ASSERT_OK(metaClient_->closeV2(rootUser, std::move(reused->lease), false, {}, {}));
    CO_AWAIT_ASSERT_OK(metaClient_->closeV2(rootUser, std::move(reopened->lease), false, {}, {}));
    auto empty = co_await sessions(ino);
    CO_ASSERT_OK(empty);
    CO_ASSERT_TRUE(empty->empty());
  }());
}

TEST_F(TestMetaClient, testClose) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto abd = (co_await metaClient_->open(rootUser, InodeId::root(), "a/b/d", SessionId::random(), O_RDWR)).value();

    {
      CO_AWAIT_ASSERT_OK(metaClient_->close(rootUser, abd.id, std::nullopt, false, false));
      auto abd2 = (co_await metaClient_->open(rootUser, InodeId::root(), "a/b/d", SessionId::random(), O_RDWR)).value();
      // CO_ASSERT_EQ(abd2.asFile().length, 1000);
      CO_ASSERT_EQ(abd2.atime, abd.atime);
      CO_ASSERT_EQ(abd2.ctime, abd.ctime);
      CO_ASSERT_EQ(abd2.mtime, abd.mtime);
    }
    {
      co_await folly::coro::sleep(std::chrono::seconds(2));
      CO_AWAIT_ASSERT_OK(metaClient_->close(rootUser, abd.id, SessionId::random(), true, true));
      auto abd2 = (co_await metaClient_->open(rootUser, InodeId::root(), "a/b/d", SessionId::random(), O_RDWR)).value();
      // CO_ASSERT_EQ(abd2.asFile().length, 1000);
      CO_ASSERT_GT(abd2.atime, abd.atime);
      CO_ASSERT_GT(abd2.mtime, abd.mtime);
      // A write time stamps the data change: ctime takes the same clock sample.
      CO_ASSERT_EQ(abd2.ctime, abd2.mtime);
      auto atime = UtcTime::fromMicroseconds(UtcClock::now().toMicroseconds() - 60000000).castGranularity(1_s);
      auto mtime = UtcTime::fromMicroseconds(UtcClock::now().toMicroseconds() + 60000000).castGranularity(1_s);
      CO_AWAIT_ASSERT_OK(metaClient_->close(rootUser, abd.id, SessionId::random(), false, atime, mtime));
      auto abd3 = (co_await metaClient_->stat(rootUser, InodeId::root(), "a/b/d", false)).value();
      CO_ASSERT_EQ(abd3.atime, abd2.atime);
      CO_ASSERT_EQ(abd3.mtime, mtime);
      CO_ASSERT_EQ(abd3.ctime, mtime);
    }
    {
      // written without session
      CO_AWAIT_ASSERT_ERROR(StatusCode::kInvalidArg, metaClient_->close(rootUser, abd.id, std::nullopt, false, true));
    }
    {
      CO_AWAIT_ASSERT_ERROR(MetaCode::kNotFound,
                            metaClient_->close(rootUser, InodeId(folly::Random::rand64()), std::nullopt, false, false));
      CO_AWAIT_ASSERT_ERROR(
          MetaCode::kNotFound,
          metaClient_->close(rootUser, InodeId(folly::Random::rand64()), SessionId::random(), true, true));
    }
  }());
}

TEST_F(TestMetaClient, testSetPermission) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    [[maybe_unused]] static constexpr auto t = UtcTime::fromMicroseconds(1000);
    auto abd = (co_await metaClient_->open(rootUser, InodeId::root(), "a/b/d", SessionId::random(), O_RDWR)).value();
    auto data = abd;
    auto expectedAcl = data.acl;
    for (int i = 0; i < 100; i++) {
      co_await folly::coro::sleep(std::chrono::milliseconds(50));
      std::optional<Uid> uid = folly::Random::oneIn(2) ? std::nullopt : std::optional(Uid(folly::Random::rand32(5)));
      std::optional<Gid> gid = folly::Random::oneIn(2) ? std::nullopt : std::optional(Gid(folly::Random::rand32(5)));
      std::optional<Permission> perm =
          folly::Random::oneIn(2) ? std::nullopt : std::optional(Permission(folly::Random::rand32(5)));
      CO_AWAIT_ASSERT_OK(metaClient_->setPermission(rootUser, InodeId::root(), "a/b/d", true, uid, gid, perm));
      if (uid) expectedAcl.uid = *uid;
      if (gid) expectedAcl.gid = *gid;
      if (perm) expectedAcl.perm = *perm;
      auto d = (co_await metaClient_->stat(rootUser, InodeId::root(), "a/b/d", true)).value();
      CO_ASSERT_EQ(d.acl, expectedAcl);
      CO_ASSERT_EQ(d.atime, data.atime);
      CO_ASSERT_EQ(d.mtime, data.mtime);
      if (uid || gid || perm) {
        CO_ASSERT_GE(d.ctime, data.ctime);
      } else {
        CO_ASSERT_EQ(d.ctime, data.ctime);
      }
      data = d;
    }
  }());
}

TEST_F(TestMetaClient, testUtimes) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto abd = (co_await metaClient_->open(rootUser, InodeId::root(), "a/b/d", SessionId::random(), O_RDWR)).value();
    {
      auto t = UtcClock::now().castGranularity(1_s);
      auto r = (co_await metaClient_->utimes(rootUser, InodeId::root(), "a/b/d", true, t, t)).value();
      auto d = (co_await metaClient_->stat(rootUser, InodeId::root(), "a/b/d", true)).value();
      CO_ASSERT_EQ(r, d);
      CO_ASSERT_EQ(d.atime, t);
      CO_ASSERT_EQ(d.mtime, t);
    }
    {
      std::this_thread::sleep_for(std::chrono::seconds(1));
      auto t = UtcClock::now().castGranularity(1_s);
      CO_AWAIT_ASSERT_OK(
          metaClient_->utimes(rootUser, InodeId::root(), "a/b/d", true, SETATTR_TIME_NOW, SETATTR_TIME_NOW));
      auto d = (co_await metaClient_->stat(rootUser, InodeId::root(), "a/b/d", true)).value();
      CO_ASSERT_GE(d.atime, t);
      CO_ASSERT_GE(d.mtime, t);
    }
    {
      std::this_thread::sleep_for(std::chrono::seconds(1));
      auto t = UtcClock::now().castGranularity(1_s);
      CO_AWAIT_ASSERT_OK(metaClient_->utimes(rootUser, abd.id, std::nullopt, true, SETATTR_TIME_NOW, SETATTR_TIME_NOW));
      auto d = (co_await metaClient_->stat(rootUser, InodeId::root(), "a/b/d", true)).value();
      CO_ASSERT_GE(d.atime, t);
      CO_ASSERT_GE(d.mtime, t);
    }
    {
      std::this_thread::sleep_for(std::chrono::seconds(1));
      auto t = UtcTime::fromMicroseconds(1 * 1000 * 1000);
      CO_AWAIT_ASSERT_OK(metaClient_->utimes(rootUser, abd.id, std::nullopt, true, t, std::nullopt));
      auto d = (co_await metaClient_->stat(rootUser, InodeId::root(), "a/b/d", true)).value();
      CO_ASSERT_EQ(d.atime, t);
      CO_ASSERT_GE(d.mtime, t);
    }
    {
      CO_AWAIT_ASSERT_ERROR(MetaCode::kNoPermission,
                            metaClient_->utimes(ua, abd.id, std::nullopt, true, SETATTR_TIME_NOW, SETATTR_TIME_NOW));
      CO_AWAIT_ASSERT_OK(metaClient_->utimes(ua, abd.id, std::nullopt, true, std::nullopt, std::nullopt));
    }
  }());
}

TEST_F(TestMetaClient, OpenAndCreateTruncatePreserveInode) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    CO_ASSERT_OK(metaClientConfig_.update(toml::parse(R"(
      remove_chunks_max_iters = 1
      [retry_truncate]
      rpc_timeout = '15s'
    )")));
    metaConfig_.set_otrunc_replace_file(true);
    metaConfig_.set_otrunc_replace_file_threshold(1_GB);
    for (bool createExisting : {false, true}) {
      auto name = createExisting ? "create-truncate-large" : "open-truncate-large";
      auto session = SessionId::random();
      auto created = co_await metaClient_->create(rootUser, InodeId::root(), name, session, p644, O_RDWR);
      CO_ASSERT_OK(created);
      CO_AWAIT_ASSERT_OK(metaClient_->truncate(rootUser, created->id, 2_GB));
      // Without a writable session the old server would replace this large inode.
      CO_AWAIT_ASSERT_OK(metaClient_->close(rootUser, created->id, session, false, true));
      session = SessionId::random();
      auto opened = createExisting
                        ? co_await metaClient_->create(rootUser, InodeId::root(), name, session, p644, O_RDWR | O_TRUNC)
                        : co_await metaClient_->open(rootUser, InodeId::root(), Path(name), session, O_RDWR | O_TRUNC);
      CO_ASSERT_OK(opened);
      CO_ASSERT_EQ(opened->id, created->id);
      CO_ASSERT_EQ(opened->asFile().length, 0);
      CO_ASSERT_GT(opened->asFile().truncateVer, 0);
      auto stat = co_await metaClient_->stat(rootUser, created->id, std::nullopt, false);
      CO_ASSERT_OK(stat);
      CO_ASSERT_EQ(stat->asFile().length, 0);
      CO_AWAIT_ASSERT_OK(metaClient_->close(rootUser, created->id, session, false, true));
    }
  }());
}

TEST_F(TestMetaClient, testTruncate) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto session = SessionId::random();
    auto result = co_await metaClient_->create(rootUser, InodeId::root(), "new-file", session, p644, 0);
    CO_ASSERT_OK(result);
    auto inodeId = result->id;
    auto length = folly::Random::rand64(1 << 30);
    CO_AWAIT_ASSERT_OK(metaClient_->truncate(rootUser, inodeId, length));
    CO_AWAIT_ASSERT_OK(metaClient_->close(rootUser, inodeId, session, true, true));
    auto stat = co_await metaClient_->stat(rootUser, InodeId::root(), "new-file", true);
    CO_ASSERT_OK(stat);
    CO_ASSERT_EQ(stat->asFile().length, length);
  }());
}

CoTask<void> randomWrite(MetaClientImpl &meta,
                         storage::client::StorageClient &client,
                         Inode &inode,
                         uint64_t offset,
                         uint64_t length) {
  auto stripe = std::min((uint32_t)folly::divCeil(offset + length, (uint64_t)inode.asFile().layout.chunkSize),
                         inode.asFile().layout.stripeSize);
  if (inode.asFile().dynStripe && inode.asFile().dynStripe < stripe) {
    auto result = co_await meta.extendStripe(flat::UserInfo{}, inode.id, stripe);
    CO_ASSERT_OK(result);
    inode = *result;
  }

  uint64_t chunkSize = inode.asFile().layout.chunkSize;
  std::vector<uint8_t> writeData(chunkSize, 0x00);
  std::vector<folly::SemiFuture<folly::Unit>> tasks;
  while (length) {
    auto offsetInChunk = offset % chunkSize;
    auto lengthInChunk = std::min(length, chunkSize - offsetInChunk);
    auto chunkId = inode.asFile().getChunkId(inode.id, offset);
    auto routingInfo = client.getMgmtdClient().getRoutingInfo()->raw();
    XLOGF_IF(FATAL, !routingInfo, "No routingInfo");
    auto chainId = inode.asFile().getChainId(inode, offset, *routingInfo);
    XLOGF_IF(FATAL, !chainId, "resolve chainId failed: {}", chainId);

    auto task = [=, &client, &writeData]() -> CoTask<void> {
      auto writeIO = client.createWriteIO(storage::ChainId(*chainId),
                                          storage::ChunkId(chunkId->pack()),
                                          offsetInChunk,
                                          lengthInChunk,
                                          chunkSize,
                                          writeData.data(),
                                          nullptr);
      XLOGF(DBG, "write {} offset {}, offsetInChunk {} length {}", chunkId, offset, offsetInChunk, lengthInChunk);
      auto result = co_await client.write(writeIO, flat::UserInfo());
      CO_ASSERT_FALSE(result.hasError()) << result.error().describe();
      CO_ASSERT_FALSE(writeIO.result.lengthInfo.hasError()) << writeIO.result.lengthInfo.error().describe();
      CO_ASSERT_EQ(*writeIO.result.lengthInfo, lengthInChunk);
    };

    tasks.push_back(folly::coro::co_invoke(task).scheduleOn(co_await folly::coro::co_current_executor).start());

    offset += lengthInChunk;
    length -= lengthInChunk;
  }

  co_await folly::collectAll(tasks.begin(), tasks.end());
}

TEST_F(TestMetaClient, LazyEofAttributesResolveTheTailWithoutPublishingIt) {
  metaConfig_.set_lazy_eof(true);
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto created =
        co_await metaClient_->create(rootUser, InodeId::root(), "lazy-eof", SessionId::random(), p644, O_EXCL | O_RDWR);
    CO_ASSERT_OK(created);
    auto inode = *created;
    const auto chunkSize = inode.asFile().layout.chunkSize.u64();
    co_await randomWrite(*metaClient_, storage(), inode, chunkSize, 100);
    const auto flags = SyncFlags::kUpdateLength | SyncFlags::kDataOnly | SyncFlags::kAllowLazyEof;
    auto synced = co_await metaClient_->sync(rootUser,
                                             inode.id,
                                             flags,
                                             {},
                                             inode.mtime + 10_us,
                                             VersionedLength{chunkSize + 100, inode.asFile().truncateVer});
    CO_ASSERT_OK(synced);
    CO_ASSERT_TRUE(synced->stat.hasLazyEof());
    inode = synced->stat;
    co_await randomWrite(*metaClient_, storage(), inode, chunkSize + 100, 100);
    synced = co_await metaClient_->sync(rootUser,
                                        inode.id,
                                        flags,
                                        {},
                                        inode.mtime + 20_us,
                                        VersionedLength{chunkSize + 200, inode.asFile().truncateVer});
    CO_ASSERT_OK(synced);
    CO_ASSERT_FALSE(synced->timesCommitted);
    CO_ASSERT_EQ(synced->stat.asFile().length, chunkSize + 200);

    // Another client reads the writer's lazy EOF.
    serde::ClientMockContext readerContext;
    readerContext.setService(std::make_unique<meta::server::MetaSerdeService>(*metaOperator_));
    MetaClientImpl reader(ClientId::random(),
                          metaClientConfig_,
                          std::make_unique<MetaClientImpl::StubFactory>(readerContext),
                          mgmtdClient_,
                          storageClient_,
                          false);
    auto readOnlyStat = co_await reader.stat(rootUser, inode.id, {}, false);
    CO_ASSERT_OK(readOnlyStat);
    CO_ASSERT_EQ(readOnlyStat->asFile().length, chunkSize + 200);
    CO_ASSERT_TRUE(readOnlyStat->hasLazyEof());

    auto stat = co_await metaClient_->stat(rootUser, inode.id, {}, false);
    CO_ASSERT_OK(stat);
    CO_ASSERT_EQ(stat->asFile().length, chunkSize + 200);
    CO_ASSERT_TRUE(stat->hasLazyEof());
    auto batch = co_await metaClient_->batchStat(rootUser, {inode.id, InodeId::root()});
    CO_ASSERT_OK(batch);
    CO_ASSERT_TRUE((*batch)[0]);
    CO_ASSERT_EQ((*batch)[0]->asFile().length, chunkSize + 200);
    auto byPath = co_await metaClient_->batchStatByPath(rootUser, {PathAt("lazy-eof"), PathAt("absent")}, false);
    CO_ASSERT_OK(byPath);
    CO_ASSERT_OK((*byPath)[0]);
    CO_ASSERT_EQ((*byPath)[0]->asFile().length, chunkSize + 200);
    CO_ASSERT_ERROR((*byPath)[1], MetaCode::kNotFound);
    auto listed = co_await metaClient_->list(rootUser, InodeId::root(), {}, "", -1, true);
    CO_ASSERT_OK(listed);
    auto found =
        std::find_if(listed->inodes.begin(), listed->inodes.end(), [&](const auto &i) { return i.id == inode.id; });
    CO_ASSERT_TRUE(found != listed->inodes.end());
    CO_ASSERT_EQ(found->asFile().length, chunkSize + 200);
    auto opened = co_await metaClient_->open(rootUser, inode.id, {}, {}, O_RDONLY);
    CO_ASSERT_OK(opened);
    CO_ASSERT_EQ(opened->asFile().length, chunkSize + 200);

    const auto routing = mgmtdClient_->getRoutingInfo()->raw();
    FileOperation op(storage(), *routing, rootUser, inode);
    auto length = co_await op.queryTailChunkLength();
    CO_ASSERT_OK(length);
    CO_ASSERT_TRUE(length->has_value());
    CO_ASSERT_EQ(**length, 200);
    auto chain = inode.asFile().getChainId(inode, chunkSize, *routing);
    auto chunk = inode.asFile().getChunkId(inode.id, chunkSize);
    CO_ASSERT_OK(chain);
    CO_ASSERT_OK(chunk);
    for (uint32_t tailLength : {50, 0}) {
      auto truncate =
          storage().createTruncateOp(storage::ChainId(*chain), storage::ChunkId(chunk->pack()), tailLength, chunkSize);
      CO_AWAIT_ASSERT_OK(storage().truncateChunks(std::span(&truncate, 1), rootUser));
      CO_ASSERT_OK(truncate.result.lengthInfo);
      length = co_await op.queryTailChunkLength();
      CO_ASSERT_OK(length);
      CO_ASSERT_TRUE(length->has_value());  // An existing empty chunk is distinct from a missing one.
      CO_ASSERT_EQ(**length, tailLength);
      stat = co_await metaClient_->stat(rootUser, inode.id, {}, false);
      CO_ASSERT_OK(stat);
      CO_ASSERT_EQ(stat->asFile().length, chunkSize + tailLength);
    }
    auto removed = co_await op.removeChunks(chunkSize, 32, false, {});
    CO_ASSERT_OK(removed);
    length = co_await op.queryTailChunkLength();
    CO_ASSERT_OK(length);
    CO_ASSERT_FALSE(length->has_value());
    stat = co_await metaClient_->stat(rootUser, inode.id, {}, false);
    CO_ASSERT_OK(stat);
    CO_ASSERT_EQ(stat->asFile().length, chunkSize);  // Missing tail means zero chunk length, not zero file length.

    auto persisted = co_await metaOperator_->stat(StatReq(rootUser, inode.id, AtFlags()));
    CO_ASSERT_OK(persisted);
    CO_ASSERT_TRUE(persisted->stat.hasLazyEof());
    CO_ASSERT_EQ(persisted->stat.asFile().length, chunkSize + 100);
  }());
}

class TestLazyEofProbeFailure : public TestMetaClient {
 protected:
  TestLazyEofProbeFailure()
      : TestMetaClient(SkipInit{}) {
    metaConfig_.session_manager().set_scan_interval(10_ms);
    metaClientConfig_.retry_default().set_retry_init_wait(1_ms);
    metaClientConfig_.retry_default().set_retry_max_wait(1_ms);
    metaClientConfig_.retry_default().set_retry_total_time(100_ms);
    metaClientConfig_.background_closer().set_task_scan(1_ms);
    metaClientConfig_.background_closer().set_prune_session_batch_count(1);
    metaClientConfig_.background_closer().set_prune_session_delay(1_ms);
    init();
    prepareEnv();
    metaClient_->start(exec_);
  }
  ~TestLazyEofProbeFailure() override { metaClient_->stop(); }
};

TEST_F(TestLazyEofProbeFailure, ProbeFailureDoesNotPreventSessionCleanup) {
  metaConfig_.set_lazy_eof(true);
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto session = SessionId::random();
    auto created =
        co_await metaClient_->create(rootUser, InodeId::root(), "lazy-unavailable", session, p644, O_EXCL | O_RDWR);
    CO_ASSERT_OK(created);
    auto inode = *created;
    co_await randomWrite(*metaClient_, storage(), inode, 0, 100);
    auto synced = co_await metaClient_->sync(rootUser,
                                             inode.id,
                                             SyncFlags::kUpdateLength | SyncFlags::kDataOnly | SyncFlags::kAllowLazyEof,
                                             {},
                                             {},
                                             VersionedLength{100, inode.asFile().truncateVer});
    CO_ASSERT_OK(synced);
    CO_ASSERT_TRUE(synced->stat.hasLazyEof());

    serde::ClientMockContext ctx;
    ctx.setService(std::make_unique<meta::server::MetaSerdeService>(*metaOperator_));
    MetaClientImpl metadataOnly(ClientId::random(),
                                metaClientConfig_,
                                std::make_unique<MetaClientImpl::StubFactory>(ctx),
                                mgmtdClient_,
                                nullptr,
                                false);
    CO_ASSERT_ERROR(co_await metadataOnly.stat(rootUser, inode.id, {}, false), StatusCode::kNotSupported);
    auto chain = inode.asFile().getChainId(inode, 0, *mgmtdClient_->getRoutingInfo()->raw());
    CO_ASSERT_OK(chain);
    auto &inMem = dynamic_cast<storage::client::StorageClientInMem &>(storage());
    co_await inMem.injectErrorOnChain(storage::ChainId(*chain), makeError(StorageClientCode::kCommError));
    CO_ASSERT_ERROR(co_await metaClient_->stat(rootUser, inode.id, {}, false), StorageClientCode::kCommError);
    auto paths = co_await metaClient_->batchStatByPath(rootUser, {PathAt("lazy-unavailable"), PathAt("a/b/d")}, false);
    CO_ASSERT_OK(paths);
    CO_ASSERT_ERROR((*paths)[0], StorageClientCode::kCommError);
    CO_ASSERT_OK((*paths)[1]);
    CO_AWAIT_ASSERT_OK(metaClient_->list(rootUser, InodeId::root(), {}, "", -1, false));
    CO_ASSERT_ERROR(co_await metaClient_->list(rootUser, InodeId::root(), {}, "", -1, true),
                    StorageClientCode::kCommError);

    // Closing the last writer tries to publish the EOF. With storage failing it
    // still releases the session and keeps the anchor.
    auto closed = co_await metaClient_->close(rootUser, inode.id, session, false, false);
    CO_ASSERT_OK(closed);
    CO_ASSERT_TRUE(closed->hasLazyEof());
    auto active = co_await sessions(inode.id);
    CO_ASSERT_OK(active);
    CO_ASSERT_TRUE(active->empty());
    // A new writer's OPEN commits without storage, but the client cannot resolve
    // the returned EOF. It reports the probe error and releases its own session.
    CO_ASSERT_ERROR(co_await metaClient_->open(rootUser, inode.id, {}, SessionId::random(), O_RDWR),
                    StorageClientCode::kCommError);
    const auto deadline = SteadyClock::now() + 5_s;
    active = co_await sessions(inode.id);
    CO_ASSERT_OK(active);
    while (!active->empty() && SteadyClock::now() < deadline) {
      co_await folly::coro::sleep(std::chrono::milliseconds(5));
      active = co_await sessions(inode.id);
      CO_ASSERT_OK(active);
    }
    CO_ASSERT_TRUE(active->empty());  // Prune must work while the storage error is still injected.
  }());
}

TEST_F(TestMetaClient, TailProbeRejectsInvalidResultsAndLayout) {
  class ProbeStorage : public storage::client::StorageClientInMem {
   public:
    using StorageClientInMem::StorageClientInMem;
    CoTryTask<void> batchRead(std::span<storage::client::ReadIO> reads,
                              const UserInfo &,
                              const storage::client::ReadOptions &,
                              std::vector<storage::client::ReadIO *> *) override {
      ++calls;
      for (auto &read : reads) {
        EXPECT_EQ(read.length, 0);
        EXPECT_EQ(read.offset, 0);
        EXPECT_EQ(read.data, nullptr);
        EXPECT_EQ(read.buffer, nullptr);
        read.result = storage::IOResult{bytesRead, storage::ChunkVer(1), storage::ChunkVer(1)};
        read.result.chunkTotalLen = chunkLength;
      }
      co_return Void{};
    }
    uint32_t bytesRead = 0;
    uint32_t chunkLength = 0;
    size_t calls = 0;
  };
  ProbeStorage probe(ClientId::random(), storageClientConfig_, *mgmtdClient_);
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto stat = co_await metaClient_->stat(rootUser, InodeId::root(), "a/b/d", false);
    CO_ASSERT_OK(stat);
    auto inode = *stat;
    inode.asFile().length = 1;
    const auto routing = mgmtdClient_->getRoutingInfo()->raw();
    FileOperation op(probe, *routing, rootUser, inode);
    probe.bytesRead = 1;
    CO_ASSERT_ERROR(co_await op.queryTailChunkLength(), StatusCode::kDataCorruption);
    probe.bytesRead = 0;
    probe.chunkLength = inode.asFile().layout.chunkSize.u32() + 1;
    CO_ASSERT_ERROR(co_await op.queryTailChunkLength(), StatusCode::kDataCorruption);
    CO_ASSERT_EQ(probe.calls, 2);
    inode.asFile().length = 0;
    auto empty = co_await op.queryTailChunkLength();
    CO_ASSERT_OK(empty);
    CO_ASSERT_FALSE(empty->has_value());
    inode.asFile().length = 1;
    inode.asFile().layout.chunkSize = 0;
    CO_ASSERT_ERROR(co_await op.queryTailChunkLength(), MetaCode::kInvalidFileLayout);
    CO_ASSERT_EQ(probe.calls, 2);  // Invalid layout is rejected before division or storage IO.
  }());
}

TEST_F(TestMetaClient, testRemoveChunksBatchSize) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    config().set_remove_chunks_batch_size(1);

    auto file = co_await metaClient_->create(rootUser,
                                             InodeId::root(),
                                             "file",
                                             Uuid::random(),
                                             p644,
                                             O_RDWR,
                                             Layout::newEmpty(flat::ChainTableId(1), 1 << 10, 8));
    CO_ASSERT_OK(file);

    co_await randomWrite(*metaClient_, storage(), *file, 0, 10 << 20);
    auto sync = co_await metaClient_->sync(rootUser, file->id, false, true, std::nullopt);
    CO_ASSERT_OK(sync);
    CO_ASSERT_EQ(sync->asFile().length, 10 << 20);

    auto otrunc = co_await metaClient_->open(rootUser, file->id, std::nullopt, Uuid::random(), O_TRUNC | O_RDWR);
    CO_ASSERT_OK(otrunc);
    CO_ASSERT_EQ(otrunc->asFile().length, 0);

    sync = co_await metaClient_->sync(rootUser, file->id, false, true, std::nullopt);
    CO_ASSERT_OK(sync);
    CO_ASSERT_EQ(sync->asFile().length, 0);

    co_await randomWrite(*metaClient_, storage(), *file, 0, 10 << 20);
    auto ctrunc =
        co_await metaClient_->create(rootUser, InodeId::root(), "file", Uuid::random(), p644, O_TRUNC | O_RDWR);
    CO_ASSERT_OK(ctrunc);
    CO_ASSERT_EQ(ctrunc->asFile().length, 0);

    co_await randomWrite(*metaClient_, storage(), *file, 0, 10 << 20);
    // truncate up
    auto l1 = (10 << 20) + folly::Random::rand32(4 << 10, 64 << 10);
    auto r1 = co_await metaClient_->truncate(rootUser, file->id, l1);
    CO_ASSERT_OK(r1);
    CO_ASSERT_EQ(r1->asFile().length, l1);

    // truncate down
    co_await randomWrite(*metaClient_, storage(), *file, 0, 10 << 20);
    auto l2 = (10 << 20) + folly::Random::rand32(128 << 10, 10 << 20);
    auto r2 = co_await metaClient_->truncate(rootUser, file->id, l2);
    CO_ASSERT_OK(r2);
    CO_ASSERT_EQ(r2->asFile().length, l2);
    auto r3 = co_await metaClient_->stat(rootUser, file->id, std::nullopt, true);
    CO_ASSERT_OK(r3);
    CO_ASSERT_EQ(r3->asFile().length, l2);

    co_return;
  }());
}

TEST_F(TestMetaClient, testCreate) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    CO_AWAIT_ASSERT_ERROR(MetaCode::kNotFound,
                          metaClient_->create(rootUser, InodeId::root(), "nonexists/x", std::nullopt, p644, 0));
    CO_AWAIT_ASSERT_ERROR(MetaCode::kNotDirectory,
                          metaClient_->create(rootUser, InodeId::root(), "a/b/d/x", std::nullopt, p644, 0));
    CO_AWAIT_ASSERT_ERROR(StatusCode::kInvalidArg,
                          metaClient_->create(rootUser, InodeId::root(), "a/b/.", std::nullopt, p644, 0));
    // CO_AWAIT_ASSERT_ERROR(StatusCode::kInvalidArg, metaClient_->create(rootUser, std::nullopt,
    // "a/b/..", p644, 0));
    CO_AWAIT_ASSERT_OK(metaClient_->create(rootUser, InodeId::root(), "a/b/d", std::nullopt, p644, 0));
    CO_AWAIT_ASSERT_ERROR(MetaCode::kIsDirectory,
                          metaClient_->create(rootUser, InodeId::root(), "a/b/c", std::nullopt, p644, 0));
    CO_AWAIT_ASSERT_ERROR(MetaCode::kExists,
                          metaClient_->create(rootUser, InodeId::root(), "a/b/d", std::nullopt, p644, O_EXCL));

    CO_AWAIT_ASSERT_OK(metaClient_->mkdirs(rootUser, InodeId::root(), "u", p777, false));
    CO_AWAIT_ASSERT_OK(metaClient_->mkdirs(ua, InodeId::root(), "u/a", Permission(0750), false));
    CO_AWAIT_ASSERT_OK(metaClient_->create(ua, InodeId::root(), "u/a/b", std::nullopt, Permission(0640), 0));

    CO_AWAIT_ASSERT_OK(metaClient_->create(ub, InodeId::root(), "u/a/b", std::nullopt, Permission(0640), 0));
    CO_AWAIT_ASSERT_ERROR(MetaCode::kNoPermission,
                          metaClient_->create(uc, InodeId::root(), "u/a/b", std::nullopt, Permission(0640), 0));

    {
      // create with default layout
      CO_AWAIT_ASSERT_OK(
          metaClient_->create(rootUser, InodeId::root(), "file-default-layout", std::nullopt, p644, O_EXCL));
      auto inode = co_await metaClient_->stat(rootUser, InodeId::root(), "file-default-layout", true);
      CO_ASSERT_OK(inode);
      CO_ASSERT_TRUE(inode->isFile());
      auto &file = inode->asFile();
      CO_ASSERT_TRUE(file.layout.valid(false));
      CO_ASSERT_EQ(file.layout.chunkSize, 512 << 10);
      CO_ASSERT_EQ(file.layout.stripeSize, 64);
      CO_ASSERT_EQ(flat::ChainTableId(1), file.layout.tableId);
      CO_ASSERT_EQ(file.layout.getChainIndexList().size(), file.layout.stripeSize);
      std::set<uint32_t> set;
      for (auto index : file.layout.getChainIndexList()) {
        CO_ASSERT_FALSE(set.contains(index));
        set.insert(index);
      }
    }

    {
      // create with custom layout
      auto layout = Layout::newEmpty(ChainTableId(1), 4096, 111);
      auto createResult =
          co_await metaClient_
              ->create(rootUser, InodeId::root(), "file-custom-layout", std::nullopt, p644, O_EXCL, layout);
      CO_ASSERT_OK(createResult);
      CO_ASSERT_TRUE(createResult->isFile());
      auto &file = createResult->asFile();
      CO_ASSERT_TRUE(file.layout.valid(false));
      CO_ASSERT_EQ(file.layout.chunkSize, layout.chunkSize);
      CO_ASSERT_EQ(file.layout.stripeSize, layout.stripeSize);
      CO_ASSERT_EQ(file.layout.getChainIndexList().size(), layout.stripeSize);
      std::set<uint32_t> set;
      for (auto index : file.layout.getChainIndexList()) {
        CO_ASSERT_FALSE(set.contains(index));
        set.insert(index);
      }
    }

    {
      // create with custom chain layout
      auto table = ChainTableId(1);
      auto layout = Layout::newChainList(table, ChainTableVersion(1), 4096, {1, 2, 3});
      auto createResult =
          co_await metaClient_
              ->create(rootUser, InodeId::root(), "file-custom-layout-chainlist", std::nullopt, p644, O_EXCL, layout);
      CO_ASSERT_OK(createResult);
      CO_ASSERT_TRUE(createResult->isFile());
      auto &file = createResult->asFile();
      CO_ASSERT_TRUE(file.layout.valid(false));
      file.layout.version = LayoutVersion(0);
      CO_ASSERT_EQ(file.layout, layout) << fmt::format("{} {}", file.layout, layout);

      // can't setLayout on file
      auto result = co_await metaClient_->setLayout(rootUser, InodeId::root(), "file-custom-layout-chainlist", layout);
      CO_ASSERT_ERROR(result, MetaCode::kNotDirectory);
    }

    {
      // chain table 1 only have 128 chains
      CO_AWAIT_ASSERT_ERROR(MetaCode::kInvalidFileLayout,
                            metaClient_->create(rootUser,
                                                InodeId::root(),
                                                "file-on-chain-table-1",
                                                std::nullopt,
                                                p644,
                                                O_EXCL,
                                                Layout::newEmpty(ChainTableId(1), 4096, 129)));
      CO_AWAIT_ASSERT_OK(metaClient_->create(rootUser,
                                             InodeId::root(),
                                             "file-on-chain-table-2",
                                             std::nullopt,
                                             p644,
                                             O_EXCL,
                                             Layout::newEmpty(ChainTableId(2), 4096, 129)));

      // chain table 3 contains no chains
      CO_AWAIT_ASSERT_ERROR(MetaCode::kInvalidFileLayout,
                            metaClient_->create(rootUser,
                                                InodeId::root(),
                                                "file-on-chain-table-3",
                                                std::nullopt,
                                                p644,
                                                O_EXCL,
                                                Layout::newEmpty(ChainTableId(3), 4096, 1)));
    }

    // {
    //   // create with invalid layout
    //   std::vector<std::tuple<ChainTableId, uint32_t, uint32_t>> params{
    //       {ChainTableId(3), 4096, 1},
    //       {ChainTableId(1), 4096 - 1, 1},
    //       {ChainTableId(1), 4096, 0},
    //   };
    //   for (auto param : params) {
    //     auto [table, chunk, stripe] = param;
    //     auto result = co_await metaClient_->create(rootUser,
    //                                                InodeId::root(),
    //                                                "file-invalid-layout",
    //                                                std::nullopt,
    //                                                p644,
    //                                                O_EXCL,
    //                                                Layout::newEmpty(table, chunk, stripe));
    //     CO_ASSERT_TRUE(result.hasError());
    //     CO_ASSERT_TRUE(result.error().code() == MetaCode::kInvalidFileLayout ||
    //                    result.error().code() == StatusCode::kInvalidArg);
    //   }
    // }
  }());
}

TEST_F(TestMetaClient, testMkdirs) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    CO_AWAIT_ASSERT_ERROR(MetaCode::kExists, metaClient_->mkdirs(rootUser, InodeId::root(), "a", p777, false));
    CO_AWAIT_ASSERT_ERROR(MetaCode::kExists, metaClient_->mkdirs(rootUser, InodeId::root(), "a", p777, true));
    CO_AWAIT_ASSERT_ERROR(MetaCode::kExists, metaClient_->mkdirs(rootUser, InodeId::root(), "a/b/c", p777, true));
    CO_AWAIT_ASSERT_ERROR(MetaCode::kNotFound, metaClient_->mkdirs(rootUser, InodeId::root(), "a/c/d", p777, false));
    CO_AWAIT_ASSERT_ERROR(StatusCode::kInvalidArg,
                          metaClient_->mkdirs(rootUser, InodeId::root(), "a/c/./d", p777, true));
    CO_AWAIT_ASSERT_ERROR(MetaCode::kNotDirectory,
                          metaClient_->mkdirs(rootUser, InodeId::root(), "a/b/d/a", p777, true));

    CO_AWAIT_ASSERT_OK(metaClient_->mkdirs(rootUser, InodeId::root(), "u", p777, true));
    CO_AWAIT_ASSERT_OK(metaClient_->mkdirs(ua, InodeId::root(), "u/a", p777, true));
    CO_AWAIT_ASSERT_OK(metaClient_->mkdirs(ua, InodeId::root(), "u/b", Permission(0775), true));
    CO_AWAIT_ASSERT_OK(metaClient_->mkdirs(ua, InodeId::root(), "u/c", Permission(0760), true));
    CO_AWAIT_ASSERT_OK(metaClient_->mkdirs(ua, InodeId::root(), "u/d", Permission(0700), true));

    CO_AWAIT_ASSERT_ERROR(MetaCode::kNoPermission, metaClient_->mkdirs(ub, InodeId::root(), "u/d/b", p777, false));
    CO_AWAIT_ASSERT_ERROR(MetaCode::kNoPermission, metaClient_->mkdirs(uc, InodeId::root(), "u/d/c", p777, false));
    CO_AWAIT_ASSERT_ERROR(MetaCode::kNoPermission, metaClient_->mkdirs(ub, InodeId::root(), "u/c/b", p777, false));
    CO_AWAIT_ASSERT_ERROR(MetaCode::kNoPermission, metaClient_->mkdirs(uc, InodeId::root(), "u/c/c", p777, false));
    CO_AWAIT_ASSERT_ERROR(MetaCode::kNoPermission, metaClient_->mkdirs(uc, InodeId::root(), "u/b/c", p777, false));
    CO_AWAIT_ASSERT_OK(metaClient_->mkdirs(ub, InodeId::root(), "u/b/b", p777, false));
    CO_AWAIT_ASSERT_OK(metaClient_->mkdirs(ub, InodeId::root(), "u/a/b", p777, false));
    CO_AWAIT_ASSERT_OK(metaClient_->mkdirs(uc, InodeId::root(), "u/a/c", p777, false));

    CO_AWAIT_ASSERT_OK(metaClient_->mkdirs(rootUser, InodeId::root(), "e/a", p777, false));
    CO_ASSERT_EXISTS(rootUser, InodeId::root(), "a/b/c/a", false);

    {
      // create directory without layout, should inherit root
      CO_AWAIT_ASSERT_OK(metaClient_->mkdirs(rootUser, InodeId::root(), "no-layout", Permission(0700), false));
      auto inode = co_await metaClient_->stat(rootUser, InodeId::root(), "no-layout", true);
      CO_ASSERT_OK(inode);
      CO_ASSERT_TRUE(inode->isDirectory());
      auto rootInode = co_await metaClient_->stat(rootUser, InodeId::root(), std::nullopt, true);
      CO_ASSERT_OK(rootInode);
      auto dir = inode->asDirectory();
      CO_ASSERT_EQ(dir.layout, rootInode->asDirectory().layout);
    }

    {
      // create directory with layout
      auto layout = Layout::newEmpty(ChainTableId(1), 4096, 32);
      auto inode =
          co_await metaClient_->mkdirs(rootUser, InodeId::root(), "dir-custom-layout", Permission(0700), false, layout);
      CO_ASSERT_TRUE(inode->isDirectory());
      auto dir = inode->asDirectory();
      CO_ASSERT_EQ(dir.layout, layout);

      // create file under directory
      auto createResult = co_await metaClient_->create(rootUser,
                                                       InodeId::root(),
                                                       "dir-custom-layout/file",
                                                       std::nullopt,
                                                       Permission(0777),
                                                       O_EXCL);
      CO_ASSERT_OK(createResult);
      auto f1 = createResult.value().asFile();
      f1.layout.chains = Layout::Empty();
      CO_ASSERT_NE(f1.layout.tableVersion, ChainTableVersion(0));
      f1.layout.tableVersion = ChainTableVersion(0);
      f1.layout.version = LayoutVersion(0);
      CO_ASSERT_EQ(f1.layout, layout);

      // create file under directory with custom layout
      auto fileLayout = Layout::newEmpty(ChainTableId(1), 8192, 8);
      createResult = co_await metaClient_->create(rootUser,
                                                  InodeId::root(),
                                                  "dir-custom-layout/file-custome-layout",
                                                  std::nullopt,
                                                  Permission(0777),
                                                  O_EXCL,
                                                  fileLayout);
      CO_ASSERT_OK(createResult);
      auto f2 = createResult.value().asFile();
      f2.layout.chains = Layout::Empty();
      CO_ASSERT_NE(f2.layout.tableVersion, ChainTableVersion(0));
      f2.layout.tableVersion = ChainTableVersion(0);
      f2.layout.version = LayoutVersion(0);
      CO_ASSERT_EQ(f2.layout, fileLayout);

      // create directory under directory, should inherit layout.
      auto mkdirResult = co_await metaClient_->mkdirs(rootUser,
                                                      InodeId::root(),
                                                      "dir-custom-layout/no-layout",
                                                      Permission(0700),
                                                      false);
      CO_ASSERT_OK(mkdirResult);
      auto subdir = mkdirResult->asDirectory();
      subdir.layout.version = LayoutVersion(0);
      CO_ASSERT_EQ(subdir.layout, layout);
    }

    // {
    //   // set invalid layout
    //   auto layout = Layout::newEmpty(ChainTableId(100), 100, 644);
    //   auto result = co_await metaClient_->setLayout(rootUser, InodeId::root(), "dir-custom-layout", layout);
    //   CO_ASSERT_ERROR(result, MetaCode::kInvalidFileLayout);
    // }

    {
      // set valid layout
      auto layout = Layout::newEmpty(ChainTableId(2), 512 * 1024, 32);
      auto result = co_await metaClient_->setLayout(rootUser, InodeId::root(), "dir-custom-layout", layout);
      // create file under directory, should use new layout
      auto createResult = co_await metaClient_->create(rootUser,
                                                       InodeId::root(),
                                                       "dir-custom-layout/file-2",
                                                       std::nullopt,
                                                       Permission(0777),
                                                       O_EXCL);
      CO_ASSERT_OK(createResult);
      auto f = createResult.value().asFile();
      f.layout.chains = Layout::Empty();
      f.layout.tableVersion = ChainTableVersion(0);
      f.layout.version = LayoutVersion(0);
      CO_ASSERT_EQ(f.layout, layout) << fmt::format("{}", f.layout);
    }

    {
      // mkdir should also accept non-empty layout
      auto layout = Layout::newChainList(ChainTableId(1), ChainTableVersion(1), 512 << 10, {1, 2, 3, 4, 5});
      CO_AWAIT_ASSERT_OK(metaClient_->mkdirs(rootUser, InodeId::root(), "dir-non-empty-layout", p644, O_EXCL, layout));
    }

    {
      // mkdir with chain list
      std::vector<flat::ChainId> chains;
      for (size_t i = 0; i < 4; i++) {
        auto chain = mgmtdClient_->getRoutingInfo()->raw()->getChainId(
            flat::ChainRef{flat::ChainTableId(1), flat::ChainTableVersion(0), i + 1});
        CO_ASSERT_TRUE(chain.has_value());
        chains.push_back(*chain);
      }
      auto layout = Layout::newChainList(512 << 10, chains);
      CO_AWAIT_ASSERT_OK(metaClient_->mkdirs(rootUser, InodeId::root(), "dir-chain-list", p644, O_EXCL, layout));

      auto createResult = co_await metaClient_->create(rootUser,
                                                       InodeId::root(),
                                                       "dir-chain-list/filE",
                                                       std::nullopt,
                                                       Permission(0777),
                                                       O_EXCL);
      CO_ASSERT_OK(createResult);
      auto f = createResult.value().asFile();
      f.layout.version = LayoutVersion(0);
      CO_ASSERT_EQ(f.layout, layout) << fmt::format("{}", f.layout);
    }

    {
      auto routing = mgmtdClient_->getRoutingInfo()->raw();
      CO_ASSERT_FALSE(routing->chains.empty());
      for (auto &chain : routing->chains) {
        CO_ASSERT_EQ(
            routing->getChainId(flat::ChainRef{flat::ChainTableId(0), flat::ChainTableVersion(0), chain.first}),
            chain.first);
      }
    }
  }());
}

TEST_F(TestMetaClient, testSymlink) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    CO_AWAIT_ASSERT_ERROR(MetaCode::kExists, metaClient_->symlink(rootUser, InodeId::root(), "e", "a"));
    CO_AWAIT_ASSERT_ERROR(MetaCode::kExists, metaClient_->symlink(rootUser, InodeId::root(), "a/b/d", "e"));
    CO_AWAIT_ASSERT_ERROR(MetaCode::kNoPermission, metaClient_->symlink(ua, InodeId::root(), "f", "a"));
    CO_AWAIT_ASSERT_ERROR(MetaCode::kNotFound, metaClient_->symlink(rootUser, InodeId::root(), "a/c/d", "e"));

    CO_AWAIT_ASSERT_OK(metaClient_->symlink(rootUser, InodeId::root(), "a/b/c/x", "/a/b/c/x"));
    CO_AWAIT_ASSERT_ERROR(MetaCode::kTooManySymlinks,
                          metaClient_->symlink(rootUser, InodeId::root(), "a/b/c/x/y", "/a/b/d"));
  }());
}

TEST_F(TestMetaClient, testHardLink) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    CO_AWAIT_ASSERT_OK(metaClient_->hardLink(rootUser, InodeId::root(), "a/b/d", InodeId::root(), "d-hardlink", false));
    CO_AWAIT_ASSERT_ERROR(MetaCode::kIsDirectory,
                          metaClient_->hardLink(rootUser, InodeId::root(), "a", InodeId::root(), "a-hardlink", false));
    CO_AWAIT_ASSERT_OK(metaClient_->remove(rootUser, InodeId::root(), "a/b/d", false));
    CO_ASSERT_EXISTS(rootUser, InodeId::root(), "d-hardlink", false);
    auto inode = (co_await metaClient_->stat(rootUser, InodeId::root(), "d-hardlink", true))->id;
    auto result = co_await metaClient_->hardLink(rootUser, inode, std::nullopt, InodeId::root(), "hardlink-2", false);
    CO_ASSERT_OK(result);
    CO_ASSERT_EQ(inode, result->id);
  }());
}

TEST_F(TestMetaClient, testRemove) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    CO_AWAIT_ASSERT_ERROR(StatusCode::kInvalidArg, metaClient_->remove(rootUser, InodeId::root(), ".", true));
    CO_AWAIT_ASSERT_ERROR(StatusCode::kInvalidArg, metaClient_->remove(rootUser, InodeId::root(), ".", false));
    CO_AWAIT_ASSERT_ERROR(StatusCode::kInvalidArg, metaClient_->remove(rootUser, InodeId::root(), "..", true));
    CO_AWAIT_ASSERT_ERROR(StatusCode::kInvalidArg, metaClient_->remove(rootUser, InodeId::root(), "..", false));
    CO_AWAIT_ASSERT_ERROR(StatusCode::kInvalidArg, metaClient_->remove(rootUser, InodeId::root(), "a/.", true));
    CO_AWAIT_ASSERT_ERROR(StatusCode::kInvalidArg, metaClient_->remove(rootUser, InodeId::root(), "a/..", true));

    CO_AWAIT_ASSERT_ERROR(MetaCode::kNotFound, metaClient_->remove(rootUser, InodeId::root(), "notexists", false));
    CO_AWAIT_ASSERT_ERROR(MetaCode::kNotFound, metaClient_->remove(rootUser, InodeId::root(), "notexists", true));

    CO_AWAIT_ASSERT_ERROR(StatusCode::kInvalidArg, metaClient_->remove(rootUser, InodeId::root(), "/", true));
    CO_AWAIT_ASSERT_ERROR(MetaCode::kNoPermission, metaClient_->remove(ua, InodeId::root(), "a", true));

    CO_AWAIT_ASSERT_OK(metaClient_->mkdirs(rootUser, InodeId::root(), "empty", p777, false));
    CO_AWAIT_ASSERT_OK(metaClient_->remove(rootUser, InodeId::root(), "empty", false));

    CO_AWAIT_ASSERT_ERROR(MetaCode::kNotEmpty, metaClient_->remove(rootUser, InodeId::root(), "a/b/c", false));
    CO_AWAIT_ASSERT_OK(metaClient_->remove(rootUser, InodeId::root(), "a/b/c", true));
    CO_ASSERT_NOT_EXISTS(rootUser, InodeId::root(), "a/b/c/d", false);

    CO_AWAIT_ASSERT_OK(metaClient_->create(ua, InodeId::root(), "a/x", std::nullopt, p700, 0));
    CO_AWAIT_ASSERT_OK(metaClient_->remove(ub, InodeId::root(), "a/x", false));

    CO_AWAIT_ASSERT_OK(metaClient_->symlink(rootUser, InodeId::root(), "a/x", "/a/b/d"));
    CO_AWAIT_ASSERT_OK(metaClient_->remove(rootUser, InodeId::root(), "a/x", false));
    CO_ASSERT_NOT_EXISTS(rootUser, InodeId::root(), "a/x", false);
    CO_ASSERT_EXISTS(rootUser, InodeId::root(), "a/b/d", false);

    CO_AWAIT_ASSERT_OK(metaClient_->mkdirs(rootUser, InodeId::root(), "dir/subdir", p700, true));
    CO_AWAIT_ASSERT_OK(metaClient_->create(rootUser, InodeId::root(), "file", {}, p700, O_RDONLY));
    CO_AWAIT_ASSERT_ERROR(MetaCode::kIsDirectory, metaClient_->unlink(rootUser, InodeId::root(), "dir"));
    CO_AWAIT_ASSERT_ERROR(MetaCode::kNotDirectory, metaClient_->rmdir(rootUser, InodeId::root(), "file", false));
    CO_AWAIT_ASSERT_ERROR(MetaCode::kNotDirectory, metaClient_->rmdir(rootUser, InodeId::root(), "file", true));
    CO_AWAIT_ASSERT_ERROR(MetaCode::kNotEmpty, metaClient_->rmdir(rootUser, InodeId::root(), "dir", false));
    CO_AWAIT_ASSERT_OK(metaClient_->rmdir(rootUser, InodeId::root(), "dir", true));
    CO_AWAIT_ASSERT_OK(metaClient_->unlink(rootUser, InodeId::root(), "file"));

    auto dir = co_await metaClient_->mkdirs(rootUser, InodeId::root(), "dir", p700, true);
    CO_ASSERT_OK(dir);
    auto file = co_await metaClient_->create(rootUser, InodeId::root(), "dir/file", {}, p700, O_RDONLY);
    CO_ASSERT_OK(file);
    CO_AWAIT_ASSERT_ERROR(MetaCode::kNotDirectory, metaClient_->remove(rootUser, file->id, std::nullopt, false));
    CO_AWAIT_ASSERT_ERROR(MetaCode::kNotEmpty, metaClient_->rmdir(rootUser, dir->id, std::nullopt, false));
    CO_AWAIT_ASSERT_OK(metaClient_->rmdir(rootUser, dir->id, std::nullopt, true));
  }());
}

TEST_F(TestMetaClient, testRename) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    CO_AWAIT_ASSERT_ERROR(StatusCode::kInvalidArg,
                          metaClient_->rename(rootUser, InodeId::root(), ".", InodeId::root(), "."));
    CO_AWAIT_ASSERT_ERROR(StatusCode::kInvalidArg,
                          metaClient_->rename(rootUser, InodeId::root(), ".", InodeId::root(), ".."));
    CO_AWAIT_ASSERT_ERROR(StatusCode::kInvalidArg,
                          metaClient_->rename(rootUser, InodeId::root(), "..", InodeId::root(), "."));
    CO_AWAIT_ASSERT_ERROR(StatusCode::kInvalidArg,
                          metaClient_->rename(rootUser, InodeId::root(), "..", InodeId::root(), ".."));
    CO_AWAIT_ASSERT_ERROR(StatusCode::kInvalidArg,
                          metaClient_->rename(rootUser, InodeId::root(), "a", InodeId::root(), "."));
    CO_AWAIT_ASSERT_ERROR(StatusCode::kInvalidArg,
                          metaClient_->rename(rootUser, InodeId::root(), "a", InodeId::root(), ".."));
    CO_AWAIT_ASSERT_ERROR(StatusCode::kInvalidArg,
                          metaClient_->rename(rootUser, InodeId::root(), ".", InodeId::root(), "a"));
    CO_AWAIT_ASSERT_ERROR(StatusCode::kInvalidArg,
                          metaClient_->rename(rootUser, InodeId::root(), "..", InodeId::root(), "a"));

    CO_AWAIT_ASSERT_ERROR(MetaCode::kNotFound,
                          metaClient_->rename(rootUser, InodeId::root(), "notexists", InodeId::root(), "x"));
    CO_AWAIT_ASSERT_ERROR(StatusCode::kInvalidArg,
                          metaClient_->rename(rootUser, InodeId::root(), "a", InodeId::root(), "a/b/a"));
    CO_AWAIT_ASSERT_ERROR(StatusCode::kInvalidArg,
                          metaClient_->rename(rootUser, InodeId::root(), "a", InodeId::root(), "a/b/c/a"));
    CO_AWAIT_ASSERT_ERROR(StatusCode::kInvalidArg,
                          metaClient_->rename(rootUser, InodeId::root(), "a", InodeId::root(), "e/a"));

    CO_AWAIT_ASSERT_OK(metaClient_->mkdirs(ua, InodeId::root(), "a/a1", Permission(0770), true));
    CO_AWAIT_ASSERT_OK(metaClient_->mkdirs(ub, InodeId::root(), "a/b1", Permission(0770), true));
    CO_AWAIT_ASSERT_OK(metaClient_->mkdirs(ub, InodeId::root(), "a/b2", Permission(0760), true));
    CO_AWAIT_ASSERT_OK(metaClient_->mkdirs(ub, InodeId::root(), "a/b3", Permission(0750), true));

    CO_AWAIT_ASSERT_OK(metaClient_->create(ua, InodeId::root(), "a/a1/x", std::nullopt, p644, 0));
    CO_AWAIT_ASSERT_OK(metaClient_->rename(ua, InodeId::root(), "a/a1/x", InodeId::root(), "a/b1/x"));
    CO_AWAIT_ASSERT_OK(metaClient_->remove(ua, InodeId::root(), "a/b1/x", false));

    CO_AWAIT_ASSERT_OK(metaClient_->create(ua, InodeId::root(), "a/a1/x", std::nullopt, p644, 0));
    CO_AWAIT_ASSERT_ERROR(MetaCode::kNoPermission,
                          metaClient_->rename(ua, InodeId::root(), "a/a1/x", InodeId::root(), "a/b2/x"));

    CO_AWAIT_ASSERT_OK(metaClient_->create(ua, InodeId::root(), "a/a1/x", std::nullopt, p644, 0));
    CO_AWAIT_ASSERT_ERROR(MetaCode::kNoPermission,
                          metaClient_->rename(ua, InodeId::root(), "a/a1/x", InodeId::root(), "a/b3/x"));

    auto a = getInode("a", false);
    CO_AWAIT_ASSERT_OK(metaClient_->rename(rootUser, InodeId::root(), "a/b/c", a.id, "b/c"));

    auto abd = getInode("a/b/d", false);
    CO_AWAIT_ASSERT_OK(metaClient_->rename(rootUser, InodeId::root(), "a/b/d", InodeId::root(), "a/b/c/d"));
    auto abcd = getInode("a/b/c/d", false);
    CO_ASSERT_EQ(abd, abcd);
    CO_ASSERT_NOT_EXISTS(rootUser, InodeId::root(), "a/b/d", false);

    CO_AWAIT_ASSERT_OK(metaClient_->symlink(rootUser, InodeId::root(), "x", "/a"));
    CO_AWAIT_ASSERT_OK(metaClient_->rename(rootUser, InodeId::root(), "a/b/c/d", InodeId::root(), "x"));
    auto x = getInode("x", false);
    CO_ASSERT_EQ(abd, x);
    CO_ASSERT_NOT_EXISTS(rootUser, InodeId::root(), "a/b/c/d", false);

    // x is a regular file: neither a nonempty nor an empty directory can be replaced.
    auto nonempty = getInode("a/b", false);
    CO_AWAIT_ASSERT_ERROR(MetaCode::kIsDirectory,
                          metaClient_->rename(rootUser, InodeId::root(), "x", InodeId::root(), "a/b"));
    CO_ASSERT_EQ(abd, getInode("x", false));
    CO_ASSERT_EQ(nonempty, getInode("a/b", false));

    CO_AWAIT_ASSERT_OK(metaClient_->mkdirs(rootUser, InodeId::root(), "empty", p777, false));
    auto empty = getInode("empty", false);
    CO_AWAIT_ASSERT_ERROR(MetaCode::kIsDirectory,
                          metaClient_->rename(rootUser, InodeId::root(), "x", InodeId::root(), "empty"));
    CO_ASSERT_EQ(abd, getInode("x", false));
    CO_ASSERT_EQ(empty, getInode("empty", false));

    CO_AWAIT_ASSERT_OK(metaClient_->rename(rootUser, InodeId::root(), "x", InodeId::root(), "moved"));
    CO_ASSERT_EQ(abd, getInode("moved", false));
    CO_ASSERT_NOT_EXISTS(rootUser, InodeId::root(), "x", false);

    CO_AWAIT_ASSERT_OK(metaClient_->rename(rootUser, InodeId::root(), "moved", InodeId::root(), "e"));
    CO_ASSERT_EQ(abd, getInode("e", false));
    CO_ASSERT_NOT_EXISTS(rootUser, InodeId::root(), "moved", false);

    CO_AWAIT_ASSERT_OK(metaClient_->create(rootUser, InodeId::root(), "file", std::nullopt, p644, 0));
    CO_AWAIT_ASSERT_OK(metaClient_->symlink(rootUser, InodeId::root(), "link", "/file"));
    CO_AWAIT_ASSERT_ERROR(MetaCode::kNotDirectory,
                          metaClient_->rename(rootUser, InodeId::root(), "a", InodeId::root(), "file"));
    CO_AWAIT_ASSERT_ERROR(MetaCode::kNotDirectory,
                          metaClient_->rename(rootUser, InodeId::root(), "a", InodeId::root(), "link"));

    CO_AWAIT_ASSERT_OK(metaClient_->rename(rootUser, InodeId::root(), "e", InodeId::root(), "a/b/d"));
    CO_AWAIT_ASSERT_OK(metaClient_->rename(rootUser, InodeId::root(), "a", InodeId::root(), "b"));
    CO_ASSERT_EQ(abd, getInode("b/b/d", false));
    CO_ASSERT_NOT_EXISTS(rootUser, InodeId::root(), "a", true);
  }());
}

TEST_F(TestMetaClient, testSticky) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    CO_AWAIT_ASSERT_OK(metaClient_->mkdirs(rootUser, InodeId::root(), "ua", Permission(0777), true));
    CO_AWAIT_ASSERT_OK(metaClient_->mkdirs(ua, InodeId::root(), "ua/stickyA", Permission(0777 | S_ISVTX), false));
    CO_AWAIT_ASSERT_OK(metaClient_->mkdirs(ua, InodeId::root(), "ua/stickyB", Permission(0777 | S_ISVTX), false));
    CO_AWAIT_ASSERT_OK(metaClient_->mkdirs(ua, InodeId::root(), "ua/nostickyC", Permission(0777), false));
    CO_AWAIT_ASSERT_OK(metaClient_->create(ua, InodeId::root(), "ua/stickyA/file", {}, Permission(0777), O_RDONLY, {}));
    CO_AWAIT_ASSERT_OK(metaClient_->create(ua, InodeId::root(), "ua/stickyB/file", {}, Permission(0777), O_RDONLY, {}));
    CO_AWAIT_ASSERT_OK(
        metaClient_->create(ua, InodeId::root(), "ua/nostickyC/file", {}, Permission(0777), O_RDONLY, {}));

    // user b
    CO_AWAIT_ASSERT_ERROR(
        MetaCode::kNoPermission,
        metaClient_->rename(ub, InodeId::root(), "ua/stickyA/file", InodeId::root(), "ua/stickyB/file"));
    CO_AWAIT_ASSERT_ERROR(
        MetaCode::kNoPermission,
        metaClient_->rename(ub, InodeId::root(), "ua/stickyA/file", InodeId::root(), "ua/nostickyC/file"));
    CO_AWAIT_ASSERT_ERROR(MetaCode::kNoPermission, metaClient_->unlink(ub, InodeId::root(), "ua/stickyA/file"));
    CO_AWAIT_ASSERT_ERROR(MetaCode::kNoPermission, metaClient_->unlink(ub, InodeId::root(), "ua/stickyB/file"));
    CO_AWAIT_ASSERT_OK(metaClient_->unlink(ub, InodeId::root(), "ua/nostickyC/file"));

    // user A
    CO_AWAIT_ASSERT_OK(metaClient_->rename(ua, InodeId::root(), "ua/stickyA/file", InodeId::root(), "ua/stickyB/file"));
    CO_AWAIT_ASSERT_OK(
        metaClient_->rename(ua, InodeId::root(), "ua/stickyB/file", InodeId::root(), "ua/nostickyC/file"));
    CO_AWAIT_ASSERT_OK(metaClient_->unlink(ua, InodeId::root(), "ua/nostickyC/file"));
  }());
}

TEST_F(TestMetaClient, testBatchStat) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto a = *(co_await metaClient_->stat(ua, InodeId::root(), "a", false));
    auto b = *(co_await metaClient_->stat(ua, InodeId::root(), "a/b", false));
    auto c = *(co_await metaClient_->stat(ua, InodeId::root(), "a/b/c", false));
    auto d = *(co_await metaClient_->stat(ua, InodeId::root(), "a/d", false));
    auto inodes =
        *(co_await metaClient_->batchStat(ua, {a.id, b.id, c.id, d.id, InodeId(std::numeric_limits<uint32_t>::max())}));
    CO_ASSERT_EQ(a, inodes[0]);
    CO_ASSERT_EQ(b, inodes[1]);
    CO_ASSERT_EQ(c, inodes[2]);
    CO_ASSERT_EQ(d, inodes[3]);
    CO_ASSERT_EQ(std::nullopt, inodes[4]);
  }());
}

TEST_F(TestMetaClient, testBatchStatByPath) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    CO_ASSERT_OK(co_await metaClient_
                     ->setPermission(rootUser, InodeId::root(), "a/b/c", true, std::nullopt, std::nullopt, p700));
    auto a = co_await metaClient_->stat(ua, InodeId::root(), "a", false);
    auto b = co_await metaClient_->stat(ua, InodeId::root(), "a/b", false);
    auto c = co_await metaClient_->stat(ua, InodeId::root(), "a/b/c", false);
    auto cd = co_await metaClient_->stat(ua, InodeId::root(), "a/b/c/d", false);
    auto ef = co_await metaClient_->stat(ua, InodeId::root(), "e", true);
    auto enf = co_await metaClient_->stat(ua, InodeId::root(), "e", false);
    CO_ASSERT_ERROR(cd, MetaCode::kNoPermission);
    for (const auto &r : std::vector<Result<Inode>>{a, b, c, ef, enf}) {
      CO_ASSERT_OK(r);
    }
    std::vector<PathAt> paths{PathAt("a"),
                              PathAt("a/b"),
                              PathAt("a/b/c"),
                              PathAt("a/b/c/d"),
                              PathAt("e"),
                              PathAt("not-found")};
    std::vector<Result<Inode>> expected{a, b, c, cd};
    for (size_t i = 0; i < 2; i++) {
      auto inodes = *(co_await metaClient_->batchStatByPath(ua, paths, i));
      for (size_t j = 0; j < expected.size(); j++) {
        CO_ASSERT_EQ(expected[j], inodes[j]) << fmt::format("{} != {}", expected[j], inodes[j]);
      }
      if (i) {
        CO_ASSERT_EQ(inodes[4], ef) << fmt::format("{} != {}", inodes[5], ef);
      } else {
        CO_ASSERT_EQ(inodes[4], enf) << fmt::format("{} != {}", inodes[5], enf);
      }
      CO_ASSERT_ERROR(inodes[5], MetaCode::kNotFound);
    }
  }());
}

TEST_F(TestMetaClient, testList) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    CO_AWAIT_ASSERT_ERROR(MetaCode::kNotDirectory, metaClient_->list(rootUser, InodeId::root(), "a/b/d", "", 1, false));

    CO_AWAIT_ASSERT_OK(metaClient_->mkdirs(ua, InodeId::root(), "a/a", Permission(0743), 0));

    auto a = co_await metaClient_->stat(ua, InodeId::root(), "a", true);
    CO_ASSERT_OK(a);
    auto aa = co_await metaClient_->stat(ua, InodeId::root(), "a/a", true);
    CO_ASSERT_OK(aa);

    CO_AWAIT_ASSERT_OK(metaClient_->list(ub, InodeId::root(), "a/a", "", 1, false));
    CO_AWAIT_ASSERT_OK(metaClient_->list(ub, a->id, std::nullopt, "", 1, false));
    CO_AWAIT_ASSERT_ERROR(MetaCode::kNoPermission, metaClient_->list(uc, InodeId::root(), "a/a", "", 1, false));

    for (int i = 0; i < 2; i++) {
      {
        auto r = (i == 0) ? (co_await metaClient_->list(rootUser, InodeId::root(), "a", "", 10, false))
                          : (co_await metaClient_->list(ub, a->id, std::nullopt, "", 10, false));
        CO_ASSERT_OK(r);
        const auto &result = r.value();

        CO_ASSERT_TRUE(!result.entries.empty());
        CO_ASSERT_EQ(result.entries.size(), 3);
        CO_ASSERT_TRUE(!result.more);
        CO_ASSERT_TRUE(result.inodes.empty());

        auto a = getInode("a", false);
        auto aa = getInode("a/a", false);
        const auto &e0 = result.entries.at(0);
        CO_ASSERT_EQ(e0.parent, a.id);
        CO_ASSERT_EQ(e0.name, "a");
        CO_ASSERT_EQ(e0.id, aa.id);
        CO_ASSERT_EQ(e0.type, meta::InodeType::Directory);

        auto ab = getInode("a/b", false);
        const auto &e1 = result.entries.at(1);
        CO_ASSERT_EQ(e1.parent, a.id);
        CO_ASSERT_EQ(e1.name, "b");
        CO_ASSERT_EQ(e1.id, ab.id);
        CO_ASSERT_EQ(e1.type, meta::InodeType::Directory);

        auto ad = getInode("a/d", false);
        const auto &e2 = result.entries.at(2);
        CO_ASSERT_EQ(e2.parent, a.id);
        CO_ASSERT_EQ(e2.name, "d");
        CO_ASSERT_EQ(e2.id, ad.id);
        CO_ASSERT_EQ(e2.type, meta::InodeType::Symlink);
      }
      {
        auto r = (i == 0) ? (co_await metaClient_->list(rootUser, InodeId::root(), "a", "a", 10, false))
                          : (co_await metaClient_->list(ub, a->id, std::nullopt, "a", 10, false));
        CO_ASSERT_OK(r);
        const auto &result = r.value();

        CO_ASSERT_TRUE(!result.entries.empty());
        CO_ASSERT_EQ(result.entries.size(), 2);
        CO_ASSERT_TRUE(!result.more);
        CO_ASSERT_TRUE(result.inodes.empty());

        auto a = getInode("a", false);
        auto ab = getInode("a/b", false);
        const auto &e1 = result.entries.at(0);
        CO_ASSERT_EQ(e1.parent, a.id);
        CO_ASSERT_EQ(e1.name, "b");
        CO_ASSERT_EQ(e1.id, ab.id);
        CO_ASSERT_EQ(e1.type, meta::InodeType::Directory);

        auto ad = getInode("a/d", false);
        const auto &e2 = result.entries.at(1);
        CO_ASSERT_EQ(e2.parent, a.id);
        CO_ASSERT_EQ(e2.name, "d");
        CO_ASSERT_EQ(e2.id, ad.id);
        CO_ASSERT_EQ(e2.type, meta::InodeType::Symlink);
      }
    }
  }());
}

TEST_F(TestMetaClient, extendStripe) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto layout = Layout::newEmpty(flat::ChainTableId(1), 4 << 10, 128);
    auto file1 = co_await metaClient_->create(rootUser, InodeId::root(), "file1", Uuid::random(), p644, O_RDWR, layout);
    CO_ASSERT_OK(file1);
    auto file2 = co_await metaClient_->create(rootUser, InodeId::root(), "file2", Uuid::random(), p644, O_RDWR, layout);
    CO_ASSERT_OK(file2);
    auto file3 = co_await metaClient_->create(rootUser, InodeId::root(), "file3", Uuid::random(), p644, O_RDWR, layout);
    CO_ASSERT_OK(file3);

    CO_ASSERT_EQ(file1->asFile().dynStripe, 1);
    CO_ASSERT_EQ(file2->asFile().dynStripe, 1);

    auto open1 = co_await metaClient_->open(rootUser, file1->id, std::nullopt, Uuid::random(), O_RDWR);
    CO_ASSERT_OK(open1);
    CO_ASSERT_EQ(open1->asFile().dynStripe, 1);

    for (auto &[req, rsp] : std::vector<std::pair<uint32_t, uint32_t>>{{1, 1},
                                                                       {2, 2},
                                                                       {3, 4},
                                                                       {38, 64},
                                                                       {32, 64},
                                                                       {129, 128},
                                                                       {10024, 128}}) {
      auto extend = co_await metaClient_->extendStripe(rootUser, file1->id, req);
      CO_ASSERT_OK(extend);
      CO_ASSERT_EQ(extend->asFile().dynStripe, rsp);
    }

    auto open2 = co_await metaClient_->open(rootUser, file2->id, std::nullopt, Uuid::random(), O_RDWR);
    CO_ASSERT_OK(open2);
    CO_ASSERT_EQ(open2->asFile().dynStripe, 1);
    auto truncate = co_await metaClient_->truncate(rootUser, file2->id, 64ULL << 30);
    CO_ASSERT_OK(truncate);
    CO_ASSERT_EQ(truncate->asFile().dynStripe, 128);

    metaClientConfig_.set_dynamic_stripe(false);
    auto open3 = co_await metaClient_->open(rootUser, file3->id, std::nullopt, Uuid::random(), O_RDWR);
    CO_ASSERT_OK(open3);
    CO_ASSERT_EQ(open3->asFile().dynStripe, 0);

    for (auto &[req, rsp] :
         std::vector<std::pair<uint32_t, uint32_t>>{{1, 0}, {2, 0}, {3, 0}, {38, 0}, {129, 0}, {10024, 0}}) {
      auto extend = co_await metaClient_->extendStripe(rootUser, file3->id, req);
      CO_ASSERT_OK(extend);
      CO_ASSERT_EQ(extend->asFile().dynStripe, rsp);
    }
  }());
}

TEST_F(TestMetaClient, lockDirectory) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto locked = (co_await metaClient_->mkdirs(rootUser, InodeId::root(), "lock-dir", p777, false)).value();
    CO_AWAIT_ASSERT_OK(metaClient_->mkdirs(rootUser, locked.id, "subdir1", p777, false));
    CO_AWAIT_ASSERT_OK(metaClient_->mkdirs(rootUser, locked.id, "subdir2", p777, false));
    CO_AWAIT_ASSERT_OK(metaClient_->create(rootUser, locked.id, "file1", std::nullopt, p644, O_RDONLY));

    auto dir = (co_await metaClient_->mkdirs(rootUser, InodeId::root(), "nolock-dir", p777, false)).value();
    CO_AWAIT_ASSERT_OK(metaClient_->mkdirs(rootUser, dir.id, "subdir1", p777, false));
    CO_AWAIT_ASSERT_OK(metaClient_->mkdirs(rootUser, dir.id, "subdir2", p777, false));
    CO_AWAIT_ASSERT_OK(metaClient_->create(rootUser, dir.id, "file1", std::nullopt, p644, O_RDONLY));

    LockDirectoryReq lockReq(rootUser, locked.id, LockDirectoryReq::LockAction::TryLock);
    lockReq.client = ClientId::random();
    CO_AWAIT_ASSERT_OK(metaOperator_->lockDirectory(lockReq));
    CO_AWAIT_ASSERT_OK(metaOperator_->lockDirectory(lockReq));
    // can't do anything under locked dir
    CO_AWAIT_ASSERT_ERROR(MetaCode::kNoLock,
                          metaClient_->lockDirectory(rootUser, locked.id, LockDirectoryReq::LockAction::TryLock));
    CO_AWAIT_ASSERT_ERROR(MetaCode::kNoLock, metaClient_->mkdirs(rootUser, locked.id, "subdir3", p777, false));
    CO_AWAIT_ASSERT_ERROR(MetaCode::kNoLock,
                          metaClient_->create(rootUser, locked.id, "file2", std::nullopt, p644, O_RDONLY));
    CO_AWAIT_ASSERT_ERROR(MetaCode::kNoLock, metaClient_->rename(rootUser, locked.id, "subdir1", locked.id, "subdir2"));
    CO_AWAIT_ASSERT_ERROR(MetaCode::kNoLock,
                          metaClient_->hardLink(rootUser, locked.id, "file1", locked.id, "file1-link", false));
    // can do under not locked dir
    CO_AWAIT_ASSERT_OK(metaClient_->lockDirectory(rootUser, dir.id, LockDirectoryReq::LockAction::TryLock));
    CO_AWAIT_ASSERT_OK(metaClient_->mkdirs(rootUser, dir.id, "subdir3", p777, false));
    CO_AWAIT_ASSERT_OK(metaClient_->create(rootUser, dir.id, "file2", std::nullopt, p644, O_RDONLY));
    CO_AWAIT_ASSERT_OK(metaClient_->rename(rootUser, dir.id, "subdir1", dir.id, "subdir2"));
    CO_AWAIT_ASSERT_OK(metaClient_->hardLink(rootUser, dir.id, "file1", dir.id, "file1-link", false));

    // preempt_lock lock, then can do anything
    CO_AWAIT_ASSERT_OK(metaClient_->lockDirectory(rootUser, locked.id, LockDirectoryReq::LockAction::PreemptLock));
    CO_AWAIT_ASSERT_OK(metaClient_->mkdirs(rootUser, locked.id, "subdir3", p777, false));
    CO_AWAIT_ASSERT_OK(metaClient_->create(rootUser, locked.id, "file2", std::nullopt, p644, O_RDONLY));
    CO_AWAIT_ASSERT_OK(metaClient_->rename(rootUser, locked.id, "subdir1", locked.id, "subdir2"));
    CO_AWAIT_ASSERT_OK(metaClient_->hardLink(rootUser, locked.id, "file1", locked.id, "file1-link", false));

    lockReq.action = LockDirectoryReq::LockAction::UnLock;
    CO_AWAIT_ASSERT_ERROR(MetaCode::kNoLock, metaOperator_->lockDirectory(lockReq));
    lockReq.action = LockDirectoryReq::LockAction::Clear;
    CO_AWAIT_ASSERT_OK(metaOperator_->lockDirectory(lockReq));

    // create without lock
    CO_AWAIT_ASSERT_OK(metaClient_->create(rootUser, locked.id, "file2", std::nullopt, p644, O_RDONLY));
  }());
}

TEST_F(TestMetaClient, updateSelection) {
  auto worker = [&]() -> CoTask<void> {
    auto begin = SteadyClock::now();
    while (SteadyClock::now() < begin + 5_s) {
      CO_ASSERT_OK(co_await metaClient_->testRpc());
    }
  };
  std::vector<folly::SemiFuture<Void>> tasks;
  folly::CPUThreadPoolExecutor exec(8);
  for (size_t i = 0; i < 8; i++) {
    tasks.push_back(worker().scheduleOn(&exec).start());
  }

  // todo: make sure update is triggered
  auto begin = SteadyClock::now();
  while (SteadyClock::now() < begin + 5_s) {
    auto cfg = config();
    switch (folly::Random::rand32(4)) {
      case 0:
        cfg.set_selection_mode(ServerSelectionMode::UniformRandom);
        break;
      case 1:
        cfg.set_selection_mode(ServerSelectionMode::RoundRobin);
        break;
      case 2:
        cfg.set_selection_mode(ServerSelectionMode::RandomFollow);
        break;
      case 3:
        mgmtdClient_->addNodes(1, 0);
        break;
    }
    ASSERT_OK(config().update(cfg.toToml(), true));
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }

  for (auto &task : tasks) {
    task.wait();
  }
}

TEST_F(TestMetaClient, LengthHintAcrossTruncateAndClose) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto session = SessionId::random();
    auto created = co_await metaClient_->create(rootUser, InodeId::root(), "hint", session, p644, O_RDWR | O_EXCL);
    CO_ASSERT_OK(created);
    auto truncated = co_await metaClient_->truncate(rootUser, created->id, 0);
    CO_ASSERT_OK(truncated);
    auto version = truncated->asFile().truncateVer;
    CO_ASSERT_GT(version, 0);
    auto synced = co_await metaClient_->sync(rootUser, created->id, false, true, VersionedLength{1024, version});
    CO_ASSERT_OK(synced);
    CO_ASSERT_EQ(synced->asFile().getVersionedLength(), (VersionedLength{1024, version}));
    auto closed =
        co_await metaClient_
            ->close(rootUser, created->id, session, true, std::nullopt, std::nullopt, VersionedLength{2048, version});
    CO_ASSERT_OK(closed);
    CO_ASSERT_EQ(closed->asFile().getVersionedLength(), (VersionedLength{2048, version}));

    // There is no storage data in this test: a stale hint must trigger a scan.
    auto stale = co_await metaClient_->sync(rootUser, created->id, false, true, VersionedLength{4096, version - 1});
    CO_ASSERT_OK(stale);
    CO_ASSERT_EQ(stale->asFile().length, 0);
    CO_ASSERT_GT(stale->asFile().truncateVer, version);
  }());
}

TEST_F(TestMetaClient, RejectedTruncateReportsDataUnchanged) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto session = SessionId::random();
    auto created = co_await metaClient_->create(rootUser, InodeId::root(), "truncate-rejected", session, p644, O_RDWR);
    CO_ASSERT_OK(created);
    bool changed = true;
    CO_ASSERT_ERROR(
        co_await metaClient_->open(ua, created->id, std::nullopt, SessionId::random(), O_RDWR | O_TRUNC, &changed),
        MetaCode::kNoPermission);
    CO_ASSERT_FALSE(changed);

    CO_AWAIT_ASSERT_OK(metaClient_->setIFlags(rootUser, created->id, IFlags(FS_IMMUTABLE_FL)));
    changed = true;
    CO_ASSERT_ERROR(co_await metaClient_
                        ->open(rootUser, created->id, std::nullopt, SessionId::random(), O_RDWR | O_TRUNC, &changed),
                    MetaCode::kNoPermission);
    CO_ASSERT_FALSE(changed);

    changed = true;
    CO_ASSERT_ERROR(co_await metaClient_->truncate(rootUser, created->id, 0, &changed), MetaCode::kNoPermission);
    CO_ASSERT_FALSE(changed);

    changed = true;
    CO_ASSERT_ERROR(co_await metaClient_->truncate(rootUser, InodeId::root(), 0, &changed), MetaCode::kNotFile);
    CO_ASSERT_FALSE(changed);
  }());
}

TEST_F(TestMetaClient, CreateTruncateReportsNoModifiedInodeOnSuccessOrRejection) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    std::optional<InodeId> affected = InodeId(100);
    auto created = co_await metaClient_->create(rootUser,
                                                InodeId::root(),
                                                "create-truncate-rejected",
                                                SessionId::random(),
                                                p644,
                                                O_RDWR | O_TRUNC | O_EXCL,
                                                std::nullopt,
                                                &affected);
    CO_ASSERT_OK(created);
    CO_ASSERT_FALSE(affected.has_value());
    for (int mode = 0; mode < 3; ++mode) {
      if (mode == 2) CO_AWAIT_ASSERT_OK(metaClient_->setIFlags(rootUser, created->id, IFlags(FS_IMMUTABLE_FL)));
      affected = created->id;
      auto result = co_await metaClient_->create(mode == 0 ? ua : rootUser,
                                                 InodeId::root(),
                                                 "create-truncate-rejected",
                                                 SessionId::random(),
                                                 p644,
                                                 O_RDWR | O_TRUNC | (mode == 1 ? O_EXCL : 0),
                                                 std::nullopt,
                                                 &affected);
      CO_ASSERT_ERROR(result, mode == 1 ? MetaCode::kExists : MetaCode::kNoPermission);
      CO_ASSERT_FALSE(affected.has_value());
    }
  }());
}

TEST_F(TestSharedWriteLeaseFailures, OpenTruncateUsesReturnedMetadataWithoutStatOrDeprecatedRpc) {
  metaConfig_.set_otrunc_completion_hint(true);
  metaConfig_.set_otrunc_replace_file(false);
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto inode = co_await metaClient_->stat(rootUser, InodeId::root(), "a/b/d", true);
    CO_ASSERT_OK(inode);
    injection_.statRequests = 0;
    auto opened = co_await metaClient_->openV2(rootUser, inode->id, O_RDWR | O_TRUNC);
    CO_ASSERT_OK(opened);
    CO_ASSERT_TRUE(opened->needTruncate);
    CO_ASSERT_TRUE(opened->exclusiveWriteToken);
    CO_AWAIT_ASSERT_OK(metaClient_->truncate(rootUser, opened->inode, 0, opened->exclusiveWriteToken));
    CO_ASSERT_EQ(injection_.statRequests.load(), 0);
    CO_AWAIT_ASSERT_OK(metaClient_->truncate(rootUser, opened->inode.id, 8192));
    CO_AWAIT_ASSERT_OK(metaClient_->truncate(rootUser, opened->inode.id, 1024));
    CO_AWAIT_ASSERT_OK(metaClient_->truncate(rootUser, opened->inode.id, 0));
    CO_ASSERT_EQ(injection_.statRequests.load(), 3);
    CO_ASSERT_EQ(injection_.truncateRequests.load(), 0);
    CO_AWAIT_ASSERT_OK(metaClient_->closeV2(rootUser, std::move(opened->lease), false, {}, {}));
  }());
}

class TestMetaTruncateFailure : public TestMetaClient {
 public:
  TestMetaTruncateFailure()
      : TestMetaClient(SkipInit{}) {
    init(3, true, true);
    prepareEnv();
  }
};

TEST_F(TestMetaTruncateFailure, TruncateFromInodeWithoutTokenUsesLegacyLengthLogic) {
  metaConfig_.set_otrunc_completion_hint(true);
  auto &storage = static_cast<TruncateFailureStorage &>(*storageClient_);
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto shared = co_await metaClient_->createV2(rootUser, InodeId::root(), "shared-no-token", p644, O_RDONLY);
    CO_ASSERT_OK(shared);
    shared = co_await metaClient_->openV2(rootUser, shared->inode.id, O_RDWR);
    CO_ASSERT_OK(shared);
    auto second = co_await metaClient_->openV2(rootUser, shared->inode.id, O_RDWR);
    CO_ASSERT_OK(second);
    auto legacySession = SessionId::random();
    auto legacy =
        co_await metaClient_->create(rootUser, InodeId::root(), "legacy-truncate", legacySession, p644, O_RDWR);
    CO_ASSERT_OK(legacy);
    for (uint64_t length : {8192, 8192, 4096, 0}) {
      storage.queries = 0;
      auto expected = co_await metaClient_->truncate(rootUser, legacy->id, length);
      CO_ASSERT_OK(expected);
      auto queries = storage.queries.load();
      storage.queries = 0;
      auto inode = co_await metaClient_->stat(rootUser, shared->inode.id, {}, true);
      CO_ASSERT_OK(inode);
      auto actual = co_await metaClient_->truncate(rootUser, *inode, length);
      CO_ASSERT_OK(actual);
      CO_ASSERT_EQ(actual->asFile().getVersionedLength(), expected->asFile().getVersionedLength());
      CO_ASSERT_EQ(storage.queries.load(), queries);
    }
    CO_AWAIT_ASSERT_OK(metaClient_->closeV2(rootUser, std::move(second->lease), false, {}, {}));
    CO_AWAIT_ASSERT_OK(metaClient_->closeV2(rootUser, std::move(shared->lease), false, {}, {}));
    CO_AWAIT_ASSERT_OK(metaClient_->close(rootUser, legacy->id, legacySession, false, false));
  }());
}

TEST_F(TestMetaTruncateFailure, SharedOpenAndCreateForwardExistingTruncateToken) {
  metaConfig_.set_otrunc_completion_hint(true);
  metaConfig_.set_otrunc_replace_file(false);
  auto &storage = static_cast<TruncateFailureStorage &>(*storageClient_);
  folly::coro::blockingWait([&]() -> CoTask<void> {
    for (bool viaCreate : {false, true}) {
      auto path = fmt::format("shared-token-{}", viaCreate);
      auto created = co_await metaClient_->createV2(rootUser, InodeId::root(), path, p644, O_RDONLY);
      CO_ASSERT_OK(created);
      CO_AWAIT_ASSERT_OK(metaClient_->truncate(rootUser, created->inode.id, 8192));
      storage.queries = 0;
      auto opened = viaCreate ? co_await metaClient_->createV2(rootUser, InodeId::root(), path, p644, O_RDWR | O_TRUNC)
                              : co_await metaClient_->openV2(rootUser, created->inode.id, O_RDWR | O_TRUNC);
      CO_ASSERT_OK(opened);
      CO_ASSERT_TRUE(opened->needTruncate);
      CO_ASSERT_TRUE(opened->exclusiveWriteToken);
      CO_ASSERT_EQ(opened->exclusiveWriteToken, opened->inode.asFile().exclusiveWriteToken);
      CO_ASSERT_EQ(opened->inode.asFile().length, 8192);
      CO_ASSERT_EQ(storage.queries.load(), 0);
      auto result = co_await metaClient_->truncate(rootUser, opened->inode, 0, opened->exclusiveWriteToken);
      CO_ASSERT_OK(result);
      CO_ASSERT_EQ(result->asFile().length, 0);
      CO_ASSERT_EQ(storage.queries.load(), 0);
      // The credential outlives its completion; only the session close ends it.
      CO_ASSERT_EQ(result->asFile().exclusiveWriteToken, opened->exclusiveWriteToken);
      CO_AWAIT_ASSERT_OK(metaClient_->closeV2(rootUser, std::move(opened->lease), false, {}, {}));
    }
  }());
}

// An enabled client keeps the credential of the returned inode and echoes it on its
// later truncates, so Meta trusts a shrink to a nonzero target without a query.
TEST_F(TestMetaTruncateFailure, EnabledClientEchoesCredentialOnLaterTruncates) {
  metaConfig_.set_otrunc_completion_hint(true);
  metaConfig_.set_otrunc_replace_file(false);
  auto &storage = static_cast<TruncateFailureStorage &>(*storageClient_);
  folly::coro::blockingWait([&]() -> CoTask<void> {
    for (bool enabled : {false, true}) {
      metaClientConfig_.set_enable_exclusive_token(enabled);
      auto path = fmt::format("echo-token-{}", enabled);
      auto created = co_await metaClient_->createV2(rootUser, InodeId::root(), path, p644, O_RDONLY);
      CO_ASSERT_OK(created);
      CO_AWAIT_ASSERT_OK(metaClient_->truncate(rootUser, created->inode.id, 8192));
      auto opened = co_await metaClient_->openV2(rootUser, created->inode.id, O_RDWR | O_TRUNC);
      CO_ASSERT_OK(opened);
      CO_ASSERT_TRUE(opened->exclusiveWriteToken);
      auto inode = co_await metaClient_->truncate(rootUser, opened->inode, 0, opened->exclusiveWriteToken);
      CO_ASSERT_OK(inode);
      // Growing needs no query either way; only the shrink tells the two apart.
      inode = co_await metaClient_->truncate(rootUser, *inode, 8192);
      CO_ASSERT_OK(inode);
      storage.queries = 0;
      inode = co_await metaClient_->truncate(rootUser, *inode, 4096);
      CO_ASSERT_OK(inode);
      CO_ASSERT_EQ(inode->asFile().length, 4096);
      CO_ASSERT_EQ(storage.queries.load(), enabled ? 0 : 1);
      CO_AWAIT_ASSERT_OK(metaClient_->closeV2(rootUser, std::move(opened->lease), false, {}, {}));
    }
    metaClientConfig_.set_enable_exclusive_token(false);
  }());
}

TEST_F(TestMetaTruncateFailure, DeferredSharedOpenAndCreateDoNotTruncateStorage) {
  metaConfig_.set_otrunc_completion_hint(true);
  metaConfig_.set_otrunc_replace_file(false);
  auto &storage = static_cast<TruncateFailureStorage &>(*storageClient_);
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto first = co_await metaClient_->createV2(rootUser, InodeId::root(), "deferred-shared", p644, O_RDWR);
    CO_ASSERT_OK(first);
    for (int access : {O_RDWR, O_RDONLY}) {
      for (bool viaCreate : {false, true}) {
        // openV2 requires write access; createV2 also supports read-only creation.
        if (access == O_RDONLY && !viaCreate) {
          CO_AWAIT_ASSERT_ERROR(StatusCode::kInvalidArg,
                                metaClient_->openV2(rootUser, first->inode.id, access | O_TRUNC));
          continue;
        }
        auto filled = co_await metaClient_->truncate(rootUser, first->inode.id, 8192);
        CO_ASSERT_OK(filled);
        auto version = filled->asFile().truncateVer;
        storage.queries = 0;
        auto opened =
            viaCreate
                ? co_await metaClient_->createV2(rootUser, InodeId::root(), "deferred-shared", p644, access | O_TRUNC)
                : co_await metaClient_->openV2(rootUser, first->inode.id, access | O_TRUNC);
        CO_ASSERT_OK(opened);
        CO_ASSERT_TRUE(opened->needTruncate);
        // The existing writer prevents granting a truncate token, even when reusing its session.
        CO_ASSERT_FALSE(opened->exclusiveWriteToken);
        CO_ASSERT_EQ(opened->lease != nullptr, access == O_RDWR);
        CO_ASSERT_EQ(opened->inode.asFile().length, 8192);
        CO_ASSERT_EQ(opened->inode.asFile().truncateVer, version);
        CO_ASSERT_EQ(storage.queries.load(), 0);
        auto completed = co_await metaClient_->truncate(rootUser, opened->inode, 0, opened->exclusiveWriteToken);
        CO_ASSERT_OK(completed);
        CO_ASSERT_FALSE(completed->asFile().exclusiveWriteToken);
        CO_ASSERT_EQ(completed->asFile().length, 0);
        CO_ASSERT_EQ(completed->asFile().truncateVer, version + 1);
        CO_ASSERT_EQ(storage.queries.load(), 1);
        if (opened->lease) CO_AWAIT_ASSERT_OK(metaClient_->closeV2(rootUser, std::move(opened->lease), false, {}, {}));
      }
    }
    CO_AWAIT_ASSERT_OK(metaClient_->closeV2(rootUser, std::move(first->lease), false, {}, {}));
  }());
}

TEST_F(TestMetaTruncateFailure, SharedOpenTokenInvalidatedByForeignWriter) {
  metaConfig_.set_otrunc_completion_hint(true);
  auto &storage = static_cast<TruncateFailureStorage &>(*storageClient_);
  serde::ClientMockContext ctx;
  ctx.setService(std::make_unique<meta::server::MetaSerdeService>(*metaOperator_));
  MetaClientImpl other(ClientId::random(),
                       metaClientConfig_,
                       std::make_unique<MetaClientImpl::StubFactory>(ctx),
                       mgmtdClient_,
                       storageClient_,
                       true);
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto first = co_await metaClient_->createV2(rootUser, InodeId::root(), "token-foreign", p644, O_RDWR);
    CO_ASSERT_OK(first);
    CO_AWAIT_ASSERT_OK(metaClient_->closeV2(rootUser, std::move(first->lease), false, {}, {}));
    first = co_await metaClient_->openV2(rootUser, first->inode.id, O_RDWR | O_TRUNC);
    CO_ASSERT_OK(first);
    CO_ASSERT_TRUE(first->exclusiveWriteToken);
    auto writerInode = first->inode;
    bool wrote = false;
    storage.afterRemove = [&]() -> CoTask<void> {
      auto session = SessionId::random();
      CO_AWAIT_ASSERT_OK(other.open(rootUser, writerInode.id, {}, session, O_RDWR));
      co_await randomWrite(other, storage, writerInode, 0, 4096);
      CO_AWAIT_ASSERT_OK(other.close(rootUser, writerInode.id, session, false, false));
      wrote = true;
    };
    storage.queries = 0;
    auto result = co_await metaClient_->truncate(rootUser, first->inode, 0, first->exclusiveWriteToken);
    CO_ASSERT_OK(result);
    CO_ASSERT_TRUE(wrote);
    CO_ASSERT_EQ(result->asFile().length, 4096);
    CO_ASSERT_EQ(storage.queries.load(), 1);
    CO_AWAIT_ASSERT_OK(metaClient_->closeV2(rootUser, std::move(first->lease), false, {}, {}));
  }());
}

TEST_F(TestMetaTruncateFailure, NonShrinkingTruncateSkipsLengthQueries) {
  auto &storage = static_cast<TruncateFailureStorage &>(*storageClient_);
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto created =
        co_await metaClient_->create(rootUser, InodeId::root(), "truncate-hint", SessionId::random(), p644, O_RDWR);
    CO_ASSERT_OK(created);
    auto inode = *created;
    auto length = 2 * inode.asFile().layout.chunkSize.u64();
    co_await randomWrite(*metaClient_, storage, inode, 0, length);
    storage.queries = 0;
    auto first = co_await metaClient_->truncate(rootUser, inode.id, length);
    CO_ASSERT_OK(first);
    CO_ASSERT_EQ(first->asFile().length, length);
    CO_ASSERT_EQ(first->asFile().truncateVer, 1);
    auto repeated = co_await metaClient_->truncate(rootUser, inode.id, length);
    CO_ASSERT_OK(repeated);
    CO_ASSERT_EQ(repeated->asFile().truncateVer, 2);
    auto grown = co_await metaClient_->truncate(rootUser, inode.id, length + 1024);
    CO_ASSERT_OK(grown);
    CO_ASSERT_EQ(grown->asFile().length, length + 1024);
    CO_ASSERT_EQ(storage.queries.load(), 0);
    auto shrunk = co_await metaClient_->truncate(rootUser, inode.id, 1024);
    CO_ASSERT_OK(shrunk);
    CO_ASSERT_EQ(shrunk->asFile().length, 1024);
    CO_ASSERT_EQ(storage.queries.load(), 1);
  }());
}

TEST_F(TestMetaTruncateFailure, SingleSessionOpenAndCreateTruncateCompletionHint) {
  auto &storage = static_cast<TruncateFailureStorage &>(*storageClient_);
  ASSERT_FALSE(metaConfig_.otrunc_completion_hint());
  metaConfig_.set_otrunc_replace_file(false);
  folly::coro::blockingWait([&]() -> CoTask<void> {
    for (bool enabled : {false, true}) {
      metaConfig_.set_otrunc_completion_hint(enabled);
      for (bool viaCreate : {false, true}) {
        auto path = fmt::format("single-writer-truncate-{}-{}", enabled, viaCreate);
        auto created = co_await metaClient_->create(rootUser, InodeId::root(), path, std::nullopt, p644, O_EXCL);
        CO_ASSERT_OK(created);
        CO_AWAIT_ASSERT_OK(metaClient_->truncate(rootUser, created->id, 8192));
        auto session = SessionId::random();
        bool checkedCredential = false;
        storage.afterRemove = [&]() -> CoTask<void> {
          auto stat = co_await metaClient_->stat(rootUser, created->id, std::nullopt, false);
          CO_ASSERT_OK(stat);
          const auto &pending = stat->asFile().exclusiveWriteToken;
          CO_ASSERT_EQ(pending.has_value(), enabled);
          if (pending) {
            CO_ASSERT_NE(*pending, Uuid::zero());
          }
          checkedCredential = true;
        };
        storage.queries = 0;
        auto opened =
            viaCreate ? co_await metaClient_->create(rootUser, InodeId::root(), path, session, p644, O_RDWR | O_TRUNC)
                      : co_await metaClient_->open(rootUser, created->id, std::nullopt, session, O_RDWR | O_TRUNC);
        CO_ASSERT_OK(opened);
        CO_ASSERT_TRUE(checkedCredential);
        CO_ASSERT_EQ(opened->id, created->id);
        CO_ASSERT_EQ(opened->asFile().length, 0);
        CO_ASSERT_EQ(opened->asFile().truncateVer, 2);
        // The credential outlives its completion; only the session close ends it.
        CO_ASSERT_EQ(opened->asFile().exclusiveWriteToken.has_value(), enabled);
        CO_ASSERT_EQ(storage.queries.load(), enabled ? 0 : 1);
        CO_AWAIT_ASSERT_OK(metaClient_->close(rootUser, created->id, session, false, false));
      }
    }
  }());
}

TEST_F(TestMetaTruncateFailure, OpenTruncateQueriesWithAnotherSessionStillOpen) {
  metaConfig_.set_otrunc_completion_hint(true);
  auto &storage = static_cast<TruncateFailureStorage &>(*storageClient_);
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto existing = SessionId::random();
    auto created =
        co_await metaClient_->create(rootUser, InodeId::root(), "two-writers-truncate", existing, p644, O_RDWR);
    CO_ASSERT_OK(created);
    CO_AWAIT_ASSERT_OK(metaClient_->truncate(rootUser, created->id, 8192));
    storage.queries = 0;
    auto session = SessionId::random();
    auto opened = co_await metaClient_->open(rootUser, created->id, std::nullopt, session, O_RDWR | O_TRUNC);
    CO_ASSERT_OK(opened);
    CO_ASSERT_EQ(opened->asFile().length, 0);
    CO_ASSERT_EQ(storage.queries.load(), 1);
    CO_AWAIT_ASSERT_OK(metaClient_->close(rootUser, created->id, session, false, false));
    CO_AWAIT_ASSERT_OK(metaClient_->close(rootUser, created->id, existing, false, false));
  }());
}

TEST_F(TestMetaTruncateFailure, OpenAndCreateTruncatePreserveWritesFromClosedConcurrentSession) {
  metaConfig_.set_otrunc_completion_hint(true);
  metaConfig_.set_otrunc_replace_file(false);
  auto &storage = static_cast<TruncateFailureStorage &>(*storageClient_);
  folly::coro::blockingWait([&]() -> CoTask<void> {
    for (bool viaCreate : {false, true}) {
      for (bool writerAlreadyOpen : {false, true}) {
        for (uint64_t initialLength : {0, 16384}) {
          auto path = fmt::format("closed-writer-truncate-{}-{}-{}", viaCreate, writerAlreadyOpen, initialLength);
          auto created = co_await metaClient_->create(rootUser, InodeId::root(), path, std::nullopt, p644, O_EXCL);
          CO_ASSERT_OK(created);
          auto original = co_await metaClient_->truncate(rootUser, created->id, initialLength);
          CO_ASSERT_OK(original);
          auto writerSession = SessionId::random();
          auto writerInode = *original;
          if (writerAlreadyOpen) {
            auto writer = co_await metaClient_->open(rootUser, created->id, std::nullopt, writerSession, O_RDWR);
            CO_ASSERT_OK(writer);
            writerInode = *writer;
          }
          auto offset = writerInode.asFile().layout.chunkSize.u64() + 4096;
          auto length = offset + 4096;
          bool writerClosed = false;
          storage.afterRemove = [&]() -> CoTask<void> {
            auto beforeWrite = co_await metaClient_->stat(rootUser, created->id, std::nullopt, false);
            CO_ASSERT_OK(beforeWrite);
            CO_ASSERT_EQ(beforeWrite->asFile().exclusiveWriteToken.has_value(), !writerAlreadyOpen);
            if (!writerAlreadyOpen) {
              auto writer = co_await metaClient_->open(rootUser, created->id, std::nullopt, writerSession, O_RDWR);
              CO_ASSERT_OK(writer);
              CO_ASSERT_FALSE(writer->asFile().exclusiveWriteToken.has_value());
              writerInode = *writer;
            }
            // The write and its close both finish after O_TRUNC removed the chunks,
            // but before its completion sync. Only the truncating session remains.
            co_await randomWrite(*metaClient_, storage, writerInode, offset, 4096);
            auto closed = co_await metaClient_->close(rootUser,
                                                      created->id,
                                                      writerSession,
                                                      true,
                                                      std::nullopt,
                                                      std::nullopt,
                                                      VersionedLength{length, original->asFile().truncateVer});
            CO_ASSERT_OK(closed);
            CO_ASSERT_EQ(closed->asFile().length, length);
            CO_ASSERT_EQ(closed->asFile().truncateVer, original->asFile().truncateVer);
            CO_ASSERT_FALSE(closed->asFile().exclusiveWriteToken.has_value());
            writerClosed = true;
          };
          storage.queries = 0;
          auto session = SessionId::random();
          auto opened =
              viaCreate ? co_await metaClient_->create(rootUser, InodeId::root(), path, session, p644, O_RDWR | O_TRUNC)
                        : co_await metaClient_->open(rootUser, created->id, std::nullopt, session, O_RDWR | O_TRUNC);
          CO_ASSERT_OK(opened);
          CO_ASSERT_TRUE(writerClosed);
          CO_ASSERT_EQ(storage.queries.load(), 1);
          CO_ASSERT_EQ(opened->asFile().getVersionedLength(),
                       (VersionedLength{length, original->asFile().truncateVer + 1}));
          CO_ASSERT_FALSE(opened->asFile().exclusiveWriteToken.has_value());
          auto stat = co_await metaClient_->stat(rootUser, created->id, std::nullopt, false);
          CO_ASSERT_OK(stat);
          CO_ASSERT_EQ(stat->asFile().getVersionedLength(), opened->asFile().getVersionedLength());
          CO_AWAIT_ASSERT_OK(metaClient_->close(rootUser, created->id, session, false, false));
        }
      }
    }
  }());
}

TEST_F(TestMetaTruncateFailure, MultipleSessionOpenTruncateReturnsConcurrentWriteLength) {
  metaConfig_.set_otrunc_completion_hint(true);
  auto &storage = static_cast<TruncateFailureStorage &>(*storageClient_);
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto writerSession = SessionId::random();
    auto created =
        co_await metaClient_->create(rootUser, InodeId::root(), "concurrent-truncate", writerSession, p644, O_RDWR);
    CO_ASSERT_OK(created);
    auto original = co_await metaClient_->truncate(rootUser, created->id, 16384);
    CO_ASSERT_OK(original);
    auto writerInode = *original;
    auto offset = writerInode.asFile().layout.chunkSize.u64() + 4096;
    auto syncedLength = offset + 4096;
    auto length = syncedLength + 4096;
    bool wroteAfterRemove = false;
    storage.afterRemove = [&]() -> CoTask<void> {
      // O_TRUNC(0) has no last-chunk truncate. The other session writes after
      // removal finishes, before the opening client's final sync is sent.
      co_await randomWrite(*metaClient_, storage, writerInode, offset, 4096);
      auto synced = co_await metaClient_->sync(rootUser,
                                               created->id,
                                               false,
                                               true,
                                               VersionedLength{syncedLength, original->asFile().truncateVer});
      CO_ASSERT_OK(synced);
      CO_ASSERT_EQ(synced->asFile().length, syncedLength);
      // Leave another write unsynced so the storage result differs from both
      // the zero truncate hint and the cached metadata length.
      co_await randomWrite(*metaClient_, storage, writerInode, syncedLength, 4096);
      wroteAfterRemove = true;
    };
    storage.queries = 0;
    auto truncateSession = SessionId::random();
    auto opened = co_await metaClient_->open(rootUser, created->id, std::nullopt, truncateSession, O_RDWR | O_TRUNC);
    CO_ASSERT_OK(opened);
    CO_ASSERT_TRUE(wroteAfterRemove);
    CO_ASSERT_EQ(storage.queries.load(), 1);
    CO_ASSERT_EQ(opened->asFile().getVersionedLength(), (VersionedLength{length, original->asFile().truncateVer + 1}));
    auto stat = co_await metaClient_->stat(rootUser, created->id, std::nullopt, false);
    CO_ASSERT_OK(stat);
    CO_ASSERT_EQ(stat->asFile().getVersionedLength(), opened->asFile().getVersionedLength());
    CO_AWAIT_ASSERT_OK(metaClient_->close(rootUser, created->id, truncateSession, false, false));
    CO_AWAIT_ASSERT_OK(metaClient_->close(rootUser, created->id, writerSession, false, false));
  }());
}

TEST_F(TestMetaTruncateFailure, SharedExplicitTruncateWithoutHintPreservesConcurrentWrites) {
  metaConfig_.set_otrunc_completion_hint(true);
  metaConfig_.set_otrunc_replace_file(false);
  auto &storage = static_cast<TruncateFailureStorage &>(*storageClient_);
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto created =
        co_await metaClient_->createV2(rootUser, InodeId::root(), "shared-concurrent-truncate", p644, O_RDONLY);
    CO_ASSERT_OK(created);
    created = co_await metaClient_->openV2(rootUser, created->inode.id, O_RDWR);
    CO_ASSERT_OK(created);
    auto original = co_await metaClient_->truncate(rootUser, created->inode.id, 16384);
    CO_ASSERT_OK(original);
    auto writerInode = *original;
    auto offset = writerInode.asFile().layout.chunkSize.u64() + 4096;
    auto syncedLength = offset + 4096;
    auto length = syncedLength + 4096;
    bool wroteAfterRemove = false;
    storage.afterRemove = [&]() -> CoTask<void> {
      // O_TRUNC(0) has no last-chunk truncate. The other handle sharing this session writes after
      // removal finishes, before the opening client's final sync is sent.
      co_await randomWrite(*metaClient_, storage, writerInode, offset, 4096);
      auto synced = co_await metaClient_->sync(rootUser,
                                               created->inode.id,
                                               false,
                                               true,
                                               VersionedLength{syncedLength, original->asFile().truncateVer});
      CO_ASSERT_OK(synced);
      CO_ASSERT_EQ(synced->asFile().length, syncedLength);
      // Leave another write unsynced so the storage result differs from both
      // the zero truncate hint and the cached metadata length.
      co_await randomWrite(*metaClient_, storage, writerInode, syncedLength, 4096);
      wroteAfterRemove = true;
    };
    storage.queries = 0;
    auto opened = co_await metaClient_->openV2(rootUser, created->inode.id, O_RDWR | O_TRUNC);
    CO_ASSERT_OK(opened);
    CO_ASSERT_TRUE(opened->needTruncate);
    CO_ASSERT_FALSE(opened->exclusiveWriteToken);
    CO_ASSERT_FALSE(wroteAfterRemove);
    // No open token was granted; preserve the legacy truncate behavior.
    auto completed = co_await metaClient_->truncate(rootUser, opened->inode, 0, opened->exclusiveWriteToken);
    CO_ASSERT_OK(completed);
    opened->inode = *completed;
    CO_ASSERT_TRUE(wroteAfterRemove);
    auto active = co_await sessions(created->inode.id);
    CO_ASSERT_OK(active);
    CO_ASSERT_EQ(active->size(), 1);
    CO_ASSERT_EQ(storage.queries.load(), 1);
    CO_ASSERT_EQ(opened->inode.asFile().getVersionedLength(),
                 (VersionedLength{length, original->asFile().truncateVer + 1}));
    auto stat = co_await metaClient_->stat(rootUser, created->inode.id, std::nullopt, false);
    CO_ASSERT_OK(stat);
    CO_ASSERT_EQ(stat->asFile().getVersionedLength(), opened->inode.asFile().getVersionedLength());
    CO_AWAIT_ASSERT_OK(metaClient_->closeV2(rootUser, std::move(opened->lease), false, {}, {}));
    CO_AWAIT_ASSERT_OK(metaClient_->closeV2(rootUser, std::move(created->lease), false, {}, {}));
    storage.afterRemove = {};
  }());
}

TEST_F(TestMetaTruncateFailure, DeterministicErrorAfterPartialRemovalStillReportsPossibleChanges) {
  auto &storage = static_cast<TruncateFailureStorage &>(*storageClient_);
  folly::coro::blockingWait([&]() -> CoTask<void> {
    for (bool viaOpen : {false, true}) {
      storage.failAfterRemove = false;
      storage.removedChunks = 0;
      auto session = SessionId::random();
      auto created = co_await metaClient_->create(rootUser,
                                                  InodeId::root(),
                                                  fmt::format("partial-truncate-{}", viaOpen),
                                                  session,
                                                  p644,
                                                  O_RDWR);
      CO_ASSERT_OK(created);
      auto chunkSize = created->asFile().layout.chunkSize.u64();
      CO_AWAIT_ASSERT_OK(metaClient_->truncate(rootUser, created->id, 2 * chunkSize));
      storage.failAfterRemove = true;
      bool changed = false;
      auto result = viaOpen ? co_await metaClient_->open(rootUser,
                                                         created->id,
                                                         std::nullopt,
                                                         SessionId::random(),
                                                         O_RDWR | O_TRUNC,
                                                         &changed)
                            : co_await metaClient_->truncate(rootUser, created->id, chunkSize, &changed);
      CO_ASSERT_ERROR(result, StatusCode::kAccessDenied);
      CO_ASSERT_GT(storage.removedChunks, 0);
      CO_ASSERT_TRUE(changed);
      storage.failAfterRemove = false;
      auto synced = co_await metaClient_->sync(rootUser, created->id, false, true, std::nullopt);
      CO_ASSERT_OK(synced);
      CO_ASSERT_EQ(synced->asFile().length, 0);
    }
  }());
}

TEST_F(TestMetaTruncateFailure, FailedCreateTruncateInvalidatesHintEvenAfterSuccessfulCleanup) {
  auto &storage = static_cast<TruncateFailureStorage &>(*storageClient_);
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto created = co_await metaClient_
                       ->create(rootUser, InodeId::root(), "failed-create-truncate", SessionId::random(), p644, O_RDWR);
    CO_ASSERT_OK(created);
    auto inode = *created;
    CO_ASSERT_EQ(inode.asFile().length, 0);
    fuse::RcInode::DynamicAttr attr;
    attr.update(inode);
    co_await randomWrite(*metaClient_, storage, inode, 0, 8192);
    attr.finishWrite(rootUser.uid, inode.asFile().truncateVer, 0, 8192);
    auto previousWritever = attr.written;

    storage.failAfterRemove = true;
    storage.queries = 0;
    std::optional<InodeId> affected;
    auto failed = co_await metaClient_->create(rootUser,
                                               InodeId::root(),
                                               "failed-create-truncate",
                                               SessionId::random(),
                                               p644,
                                               O_RDWR | O_TRUNC,
                                               std::nullopt,
                                               &affected);
    CO_ASSERT_ERROR(failed, StatusCode::kAccessDenied);
    CO_ASSERT_GT(storage.removedChunks, 0);
    CO_ASSERT_EQ(affected, std::optional<InodeId>(created->id));
    auto stat = co_await metaClient_->stat(rootUser, created->id, std::nullopt, false);
    CO_ASSERT_OK(stat);
    // Cleanup queried empty storage successfully, but metadata was already zero,
    // so its version did not change and cannot invalidate the old hint remotely.
    CO_ASSERT_EQ(storage.queries.load(), 1);
    CO_ASSERT_EQ(stat->asFile().getVersionedLength(), created->asFile().getVersionedLength());

    CO_ASSERT_TRUE(attr.finishTruncateFailure(rootUser.uid, affected.has_value(), UtcClock::now()));
    attr.update(*stat, previousWritever);
    CO_ASSERT_GT(attr.written, attr.synced);
    CO_ASSERT_FALSE(attr.hintLength.has_value());
    storage.queries = 0;
    auto synced = co_await metaClient_->sync(rootUser, created->id, false, true, attr.hintLength);
    CO_ASSERT_OK(synced);
    CO_ASSERT_EQ(synced->asFile().length, 0);
    CO_ASSERT_EQ(storage.queries.load(), 1);
  }());
}

// todo: use multiple meta servers and randomly disable some of them, should success no matter what server selection
// logic is used.
struct MockMetaService : public meta::MockMetaService {
  struct State {
    std::mutex mutex;
    std::atomic<bool> enableInject{false};
    std::set<InodeId> closed;
    std::set<Uuid> pruned;
    std::atomic<bool> failNextClose{false};
    std::atomic<bool> failNextOpen{false};
    std::atomic<bool> denyOpen{false};
    std::atomic<status_code_t> deniedOpenCode{MetaCode::kNoPermission};
    std::atomic<int64_t> statTimeoutUs{0};
    std::atomic<int64_t> syncTimeoutUs{0};
    std::vector<std::optional<VersionedLength>> closeHints;
    size_t syncFailures = 0;
    size_t closeFailures = 0;
    std::vector<SyncReq> syncRequests;
    std::vector<CloseReq> closeRequests;

    bool checkClosed(InodeId inode) {
      std::lock_guard<std::mutex> lock(mutex);
      return closed.count(inode);
    }
    bool checkPruned(Uuid session) {
      std::lock_guard<std::mutex> lock(mutex);
      return pruned.count(session);
    }
  };

  MockMetaService(bool inject, std::shared_ptr<State> state)
      : state(state),
        inject(inject) {}

  std::shared_ptr<State> state;
  bool inject;

  bool doInject() { return inject && state->enableInject; }

  CoTryTask<StatRsp> stat(serde::CallContext &ctx, const StatReq &req) override {
    state->statTimeoutUs = ctx.packet().timestamp->timeout;
    if (doInject()) {
      XLOGF(WARN, "Inject fault in open.");
      co_return makeError(RPCCode::kTimeout);
    }
    Inode inode({InodeId(folly::Random::rand64()), meta::InodeData{File()}});
    co_return {inode};
  }

  CoTryTask<SyncRsp> sync(serde::CallContext &ctx, const SyncReq &req) override {
    state->syncTimeoutUs = ctx.packet().timestamp->timeout;
    std::lock_guard<std::mutex> lock(state->mutex);
    state->syncRequests.push_back(req);
    if (state->syncFailures) {
      --state->syncFailures;
      co_return makeError(RPCCode::kTimeout);
    }
    co_return SyncRsp(Inode(req.inode, InodeData{File{}}));
  }

  CoTryTask<OpenRsp> open(serde::CallContext &, const OpenReq &req) override {
    if (state->failNextOpen.exchange(false)) {
      co_return makeError(RPCCode::kTimeout);
    }
    if (state->denyOpen) {
      co_return makeError(state->deniedOpenCode.load());
    }
    if (doInject()) {
      XLOGF(WARN, "Inject fault in open.");
      co_return makeError(RPCCode::kTimeout);
    }
    Inode inode({InodeId(folly::Random::rand64()), meta::InodeData{File()}});
    co_return OpenRsp(inode, false);
  }

  CoTryTask<CloseRsp> close(serde::CallContext &, const CloseReq &req) override {
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      state->closeHints.push_back(req.lengthHint);
      state->closeRequests.push_back(req);
      if (state->closeFailures) {
        --state->closeFailures;
        co_return makeError(RPCCode::kTimeout);
      }
    }
    if (state->failNextClose.exchange(false)) {
      co_return makeError(RPCCode::kTimeout);
    }
    if (doInject()) {
      XLOGF(WARN, "Inject fault in close.");
      co_return makeError(RPCCode::kTimeout);
    }
    std::lock_guard<std::mutex> lock(state->mutex);
    state->closed.emplace(req.inode);
    co_return CloseRsp{Inode{}};
  }

  CoTryTask<PruneSessionRsp> pruneSession(serde::CallContext &, const PruneSessionReq &req) override {
    if (doInject()) {
      XLOGF(WARN, "Inject fault in pruneSession.");
      co_return makeError(RPCCode::kTimeout);
    }
    std::lock_guard<std::mutex> lock(state->mutex);
    for (auto session : req.sessions) {
      state->pruned.emplace(session);
    }
    co_return PruneSessionRsp{};
  }
};

std::unique_ptr<MetaClientImpl> createInjectedMeta(MetaClientImpl::Config &config,
                                                   std::shared_ptr<MockMetaService::State> state,
                                                   MetaClientImpl::ReadonlyChecker readonlyChecker = nullptr) {
  auto mgmtd = hf3fs::tests::FakeMgmtdClient::create({{flat::ChainTableId(0), 8, 1}}, 5, 0);
  robin_hood::unordered_map<net::Address, serde::ClientMockContext> contextMap;
  std::set<flat::NodeId> injectNodes;
  for (auto [nodeId, nodeInfo] : mgmtd->getRoutingInfo()->raw()->nodes) {
    bool inject = false;
    if (injectNodes.size() < 4) {
      injectNodes.insert(nodeId);
      inject = true;
      XLOGF(WARN, "Inject on node {}", nodeId);
    }
    for (auto addr : nodeInfo.extractAddresses("MetaSerde")) {
      auto ctx =
          serde::ClientMockContext::create(std::unique_ptr<meta::MockMetaService>(new MockMetaService(inject, state)));
      contextMap.emplace(addr, std::move(ctx));
    }
  }
  auto factory = std::make_unique<MetaClientImpl::StubFactory>(std::move(contextMap));
  auto meta = std::make_unique<MetaClientImpl>(ClientId::random(),
                                               config,
                                               std::move(factory),
                                               mgmtd,
                                               nullptr,
                                               true,
                                               std::move(readonlyChecker));
  return meta;
}

TEST(TestMetaClientMock, ReadonlyCheckerBlocksEveryMutationEntryPoint) {
  MetaClientImpl::Config config;
  auto state = std::make_shared<MockMetaService::State>();
  std::atomic<bool> readonly{true};
  auto meta = createInjectedMeta(config, state, [&](const UserInfo &) { return readonly.load(); });
  const UserInfo user{Uid{1}, Gid{1}};
  const InodeId inode(42);

  folly::coro::blockingWait([&]() -> CoTask<void> {
    CO_AWAIT_ASSERT_ERROR(StatusCode::kReadOnlyMode, meta->create(user, inode, "file", std::nullopt, p644, O_RDONLY));
    CO_AWAIT_ASSERT_ERROR(StatusCode::kReadOnlyMode, meta->createV2(user, inode, "file", p644, O_RDONLY));
    CO_AWAIT_ASSERT_ERROR(StatusCode::kReadOnlyMode, meta->open(user, inode, std::nullopt, std::nullopt, O_RDWR));
    CO_AWAIT_ASSERT_ERROR(StatusCode::kReadOnlyMode, meta->openV2(user, inode, O_RDWR));
    CO_AWAIT_ASSERT_ERROR(StatusCode::kReadOnlyMode, meta->mkdirs(user, inode, "dir", p644, false));
    CO_AWAIT_ASSERT_ERROR(StatusCode::kReadOnlyMode, meta->rename(user, inode, "old", inode, "new"));
    CO_AWAIT_ASSERT_ERROR(StatusCode::kReadOnlyMode, meta->truncate(user, inode, 0));
    CO_AWAIT_ASSERT_ERROR(StatusCode::kReadOnlyMode, meta->setIFlags(user, inode, IFlags{}));
    CO_AWAIT_ASSERT_ERROR(StatusCode::kReadOnlyMode, meta->sync(user, inode, false, true, std::nullopt));
    CO_AWAIT_ASSERT_ERROR(StatusCode::kReadOnlyMode,
                          meta->close(user, inode, std::nullopt, true, std::nullopt, std::nullopt));

    readonly.store(false);
    CO_AWAIT_ASSERT_OK(meta->open(user, inode, std::nullopt, std::nullopt, O_RDONLY));
  }());
}

TEST(TestMetaClientMock, OpenRpcRetriesDoNotReportDataChanges) {
  MetaClientImpl::Config config;
  config.retry_default().set_retry_init_wait(1_ms);
  config.retry_default().set_retry_max_wait(1_ms);
  auto state = std::make_shared<MockMetaService::State>();
  state->denyOpen = true;
  auto meta = createInjectedMeta(config, state);
  folly::coro::blockingWait([&]() -> CoTask<void> {
    for (auto code : {MetaCode::kNoPermission,
                      StatusCode::kAccessDenied,
                      StatusCode::kReadOnlyMode,
                      StatusCode::kInvalidArg,
                      StatusCode::kAuthenticationFail}) {
      state->deniedOpenCode = code;
      for (bool timeoutFirst : {false, true}) {
        state->failNextOpen = timeoutFirst;
        bool changed = true;
        CO_ASSERT_ERROR(
            co_await meta->open({}, InodeId(100), std::nullopt, SessionId::random(), O_RDWR | O_TRUNC, &changed),
            code);
        CO_ASSERT_FALSE(changed);
      }
    }
    state->denyOpen = false;
    for (bool timeoutFirst : {false, true}) {
      state->failNextOpen = timeoutFirst;
      bool changed = true;
      auto session = SessionId::random();
      // A successful response with needTruncate=false performs no storage mutation.
      auto opened = co_await meta->open({}, InodeId(100), std::nullopt, session, O_RDWR | O_TRUNC, &changed);
      CO_ASSERT_OK(opened);
      CO_ASSERT_FALSE(changed);
      CO_AWAIT_ASSERT_OK(meta->close({}, opened->id, session, false, false));
    }
  }());
}

TEST(TestMetaClientMock, SyncTimeoutInheritsUntilOverridden) {
  MetaClientImpl::Config config;
  config.retry_default().set_rpc_timeout(3_s);
  auto state = std::make_shared<MockMetaService::State>();
  auto meta = createInjectedMeta(config, state);
  folly::coro::blockingWait([&]() -> CoTask<void> {
    CO_AWAIT_ASSERT_OK(meta->sync({}, InodeId(100), false, true, std::nullopt));
    CO_ASSERT_EQ(state->syncTimeoutUs.load(), (3_s).asUs().count());
    CO_ASSERT_OK(config.update(toml::parse("[retry_default]\nrpc_timeout = '4s'"), true));
    CO_AWAIT_ASSERT_OK(meta->sync({}, InodeId(100), false, true, std::nullopt));
    CO_ASSERT_EQ(state->syncTimeoutUs.load(), (4_s).asUs().count());

    CO_ASSERT_OK(config.update(toml::parse("[retry_sync]\nrpc_timeout = '15s'"), true));
    CO_ASSERT_OK(config.update(toml::parse("[retry_default]\nrpc_timeout = '5s'"), true));
    CO_AWAIT_ASSERT_OK(meta->sync({}, InodeId(100), true, std::nullopt, std::nullopt, std::nullopt));
    CO_ASSERT_EQ(state->syncTimeoutUs.load(), (15_s).asUs().count());
    CO_AWAIT_ASSERT_OK(meta->stat({}, InodeId(100), std::nullopt, true));
    CO_ASSERT_EQ(state->statTimeoutUs.load(), (5_s).asUs().count());
  }());
}

TEST(TestMetaClientMock, CloseHintSurvivesRetry) {
  MetaClientImpl::Config config;
  config.retry_default().set_retry_init_wait(1_ms);
  config.retry_default().set_retry_max_wait(1_ms);
  auto state = std::make_shared<MockMetaService::State>();
  state->failNextClose = true;
  auto meta = createInjectedMeta(config, state);
  auto hint = VersionedLength{8192, 7};
  folly::coro::blockingWait([&]() -> CoTask<void> {
    CO_AWAIT_ASSERT_OK(meta->close({}, InodeId(100), SessionId::random(), true, std::nullopt, std::nullopt, hint));
  }());
  std::lock_guard<std::mutex> lock(state->mutex);
  ASSERT_EQ(state->closeHints.size(), 2);
  for (auto &received : state->closeHints) {
    EXPECT_EQ(received, hint);
  }
}

TEST(TestMetaClientMock, BackgroundCloseRetainsHint) {
  MetaClientImpl::Config config;
  config.retry_default().set_retry_init_wait(0_s);
  config.retry_default().set_retry_max_wait(0_s);
  config.background_closer().set_task_scan(1_ms);
  config.background_closer().set_retry_first_wait(1_ms);
  auto state = std::make_shared<MockMetaService::State>();
  state->failNextClose = true;
  auto meta = createInjectedMeta(config, state);
  CPUExecutorGroup exec(2, "BackgroundCloseRetainsHint");
  meta->start(exec);
  auto hint = VersionedLength{8192, 7};
  folly::coro::blockingWait([&]() -> CoTask<void> {
    CO_ASSERT_ERROR(co_await meta->close({}, InodeId(100), SessionId::random(), true, std::nullopt, std::nullopt, hint),
                    RPCCode::kTimeout);
    auto deadline = SteadyClock::now() + 5_s;
    while (!state->checkClosed(InodeId(100)) && SteadyClock::now() < deadline) {
      co_await folly::coro::sleep(std::chrono::milliseconds(10));
    }
    EXPECT_TRUE(state->checkClosed(InodeId(100)));
  }());
  meta->stop();
  std::lock_guard<std::mutex> lock(state->mutex);
  ASSERT_EQ(state->closeHints.size(), 2);
  for (auto &received : state->closeHints) {
    EXPECT_EQ(received, hint);
  }
}

TEST(TestMetaClientMock, SyncRequestIdentitySurvivesRetries) {
  // Default construction is also used when decoding legacy requests without an operation UUID.
  ASSERT_EQ(SyncReq{}.uuid, Uuid::zero());
  ASSERT_EQ(CloseReq{}.uuid, Uuid::zero());

  MetaClientImpl::Config config;
  config.retry_default().set_retry_init_wait(1_ms);
  config.retry_default().set_retry_max_wait(1_ms);
  config.retry_default().set_retry_total_time(5_s);
  auto state = std::make_shared<MockMetaService::State>();
  state->syncFailures = 2;
  auto meta = createInjectedMeta(config, state);

  folly::coro::blockingWait([&]() -> CoTask<void> {
    CO_AWAIT_ASSERT_OK(meta->sync(rootUser, InodeId(123), true, {}, {}, std::nullopt));
    CO_AWAIT_ASSERT_OK(meta->sync(rootUser, InodeId(123), true, {}, {}, std::nullopt));
  }());

  ASSERT_EQ(state->syncRequests.size(), 4);
  auto &first = state->syncRequests.front();
  ASSERT_NE(first.uuid, Uuid::zero());
  ASSERT_NE(first.client.uuid, Uuid::zero());
  for (size_t i = 1; i < 3; ++i) {
    EXPECT_EQ(state->syncRequests[i].uuid, first.uuid);
    EXPECT_EQ(state->syncRequests[i].client, first.client);
  }
  EXPECT_NE(state->syncRequests.back().uuid, first.uuid);
}

TEST(TestMetaClientMock, CloseRequestIdentitySurvivesRetries) {
  for (bool neutral : {false, true}) {
    SCOPED_TRACE(neutral);
    MetaClientImpl::Config config;
    config.retry_default().set_retry_init_wait(1_ms);
    config.retry_default().set_retry_max_wait(1_ms);
    config.retry_default().set_retry_total_time(5_s);
    auto state = std::make_shared<MockMetaService::State>();
    state->closeFailures = 2;
    auto meta = createInjectedMeta(config, state);
    auto session = Uuid::random();

    folly::coro::blockingWait([&]() -> CoTask<void> {
      CO_AWAIT_ASSERT_OK(meta->close(rootUser, InodeId(123), session, true, {}, {}, std::nullopt, neutral));
      state->closeFailures = 2;
      CO_AWAIT_ASSERT_OK(meta->close(rootUser, InodeId(123), session, false, {}, {}));
    }());

    // Retries keep the request, including its length publication; only a new close gets a new UUID.
    ASSERT_EQ(state->closeRequests.size(), 6);
    auto &requests = state->closeRequests;
    ASSERT_NE(requests[0].uuid, Uuid::zero());
    ASSERT_NE(requests[3].uuid, Uuid::zero());
    EXPECT_NE(requests[0].uuid, requests[3].uuid);
    for (size_t i = 0; i < requests.size(); ++i) {
      EXPECT_EQ(requests[i].uuid, requests[i < 3 ? 0 : 3].uuid);
      EXPECT_EQ(requests[i].updateLength, i < 3);
      EXPECT_EQ(requests[i].timeNeutral, neutral && i < 3);
      ASSERT_OK(requests[i].valid());
      EXPECT_EQ(requests[i].client, requests[0].client);
      ASSERT_TRUE(requests[i].session);
      EXPECT_EQ(requests[i].session->session, session);
    }
  }
}

TEST(TestMetaClientMock, BackgroundClosePreservesRequestIdentity) {
  MetaClientImpl::Config config;
  config.retry_default().set_retry_init_wait(0_s);
  config.retry_default().set_retry_max_wait(0_s);
  config.background_closer().set_task_scan(10_ms);
  config.background_closer().set_retry_first_wait(10_ms);
  auto state = std::make_shared<MockMetaService::State>();
  state->closeFailures = 1;
  auto meta = createInjectedMeta(config, state);
  CPUExecutorGroup exec(2, "TestMetaCloseIdentity");
  meta->start(exec);
  auto session = Uuid::random();

  folly::coro::blockingWait([&]() -> CoTask<void> {
    CO_AWAIT_ASSERT_ERROR(RPCCode::kTimeout, meta->close(rootUser, InodeId(123), session, true, {}, {}));
    auto deadline = SteadyClock::now() + 5_s;
    while (!state->checkClosed(InodeId(123)) && SteadyClock::now() < deadline) {
      co_await folly::coro::sleep(std::chrono::milliseconds(10));
    }
  }());
  meta->stop();

  ASSERT_TRUE(state->checkClosed(InodeId(123)));
  ASSERT_EQ(state->closeRequests.size(), 2);
  auto &first = state->closeRequests.front();
  auto &last = state->closeRequests.back();
  ASSERT_NE(first.uuid, Uuid::zero());
  EXPECT_EQ(first.uuid, last.uuid);
  EXPECT_EQ(first.client, last.client);
  EXPECT_EQ(first.updateLength, last.updateLength);
  ASSERT_TRUE(first.session);
  ASSERT_TRUE(last.session);
  EXPECT_EQ(first.session->session, last.session->session);
}

// FUSE keeps its dirty state after a failed close and commits length and write time with a later
// sync, so the background retry of its close only ends the session.
TEST(TestMetaClientMock, BackgroundCloseV2EndsSessionOnly) {
  MetaClientImpl::Config config;
  config.retry_default().set_retry_init_wait(0_s);
  config.retry_default().set_retry_max_wait(0_s);
  config.background_closer().set_task_scan(10_ms);
  config.background_closer().set_retry_first_wait(10_ms);
  auto state = std::make_shared<MockMetaService::State>();
  auto meta = createInjectedMeta(config, state);
  CPUExecutorGroup exec(2, "TestMetaCloseV2Background");
  meta->start(exec);
  auto mtime = UtcClock::now();
  auto hint = VersionedLength{8192, 0};

  folly::coro::blockingWait([&]() -> CoTask<void> {
    for (bool neutral : {false, true}) {
      auto opened = co_await meta->openV2(rootUser, InodeId(123), O_RDWR);
      CO_ASSERT_OK(opened);
      {
        std::lock_guard<std::mutex> lock(state->mutex);
        state->closed.clear();
        state->closeRequests.clear();
        state->closeFailures = 1;
      }
      auto closed = co_await meta->closeV2(rootUser,
                                           std::move(opened->lease),
                                           true,
                                           std::nullopt,
                                           neutral ? std::nullopt : std::optional(mtime),
                                           hint,
                                           neutral);
      CO_ASSERT_ERROR(closed, RPCCode::kTimeout);
      auto deadline = SteadyClock::now() + 5_s;
      while (!state->checkClosed(InodeId(123)) && SteadyClock::now() < deadline) {
        co_await folly::coro::sleep(std::chrono::milliseconds(10));
      }
      CO_ASSERT_TRUE(state->checkClosed(InodeId(123)));
      std::lock_guard<std::mutex> lock(state->mutex);
      CO_ASSERT_EQ(state->closeRequests.size(), 2);
      auto &first = state->closeRequests.front();
      auto &last = state->closeRequests.back();
      CO_ASSERT_TRUE(first.updateLength);
      CO_ASSERT_EQ(first.mtime.has_value(), !neutral);
      CO_ASSERT_EQ(first.timeNeutral, neutral);
      CO_ASSERT_FALSE(last.updateLength);
      CO_ASSERT_FALSE(last.mtime.has_value());
      CO_ASSERT_FALSE(last.lengthHint.has_value());
      CO_ASSERT_FALSE(last.timeNeutral);
      CO_ASSERT_NE(last.uuid, first.uuid);
      CO_ASSERT_TRUE(last.session);
      CO_ASSERT_EQ(last.session->session, first.session->session);
    }
  }());
  meta->stop();
}

TEST(TestMetaClientMock, BackgroundCloseHonorsReadonlyAtRetry) {
  for (bool neutral : {false, true}) {
    SCOPED_TRACE(neutral);
    MetaClientImpl::Config config;
    config.retry_default().set_retry_init_wait(0_s);
    config.retry_default().set_retry_max_wait(0_s);
    config.background_closer().set_task_scan(10_ms);
    config.background_closer().set_retry_first_wait(200_ms);
    auto state = std::make_shared<MockMetaService::State>();
    state->closeFailures = 1;
    std::atomic<bool> readonly{false};
    auto meta = createInjectedMeta(config, state, [&](const UserInfo &) { return readonly.load(); });
    CPUExecutorGroup exec(2, "TestMetaCloseReadonly");
    meta->start(exec);
    auto session = Uuid::random();
    auto hint = VersionedLength{8192, 7};

    folly::coro::blockingWait([&]() -> CoTask<void> {
      CO_AWAIT_ASSERT_ERROR(RPCCode::kTimeout,
                            meta->close(rootUser,
                                        InodeId(123),
                                        session,
                                        true,
                                        UtcClock::now(),
                                        neutral ? std::nullopt : std::optional(UtcClock::now()),
                                        hint,
                                        neutral));
      readonly.store(true);
      auto deadline = SteadyClock::now() + 5_s;
      while (!state->checkClosed(InodeId(123)) && SteadyClock::now() < deadline) {
        co_await folly::coro::sleep(std::chrono::milliseconds(10));
      }
    }());
    meta->stop();

    ASSERT_TRUE(state->checkClosed(InodeId(123)));
    ASSERT_EQ(state->closeRequests.size(), 2);
    auto &first = state->closeRequests.front();
    auto &last = state->closeRequests.back();
    EXPECT_TRUE(first.updateLength);
    EXPECT_EQ(first.mtime.has_value(), !neutral);
    EXPECT_EQ(first.timeNeutral, neutral);
    ASSERT_OK(first.valid());
    EXPECT_TRUE(first.lengthHint.has_value());
    EXPECT_FALSE(last.updateLength);
    EXPECT_FALSE(last.mtime.has_value());
    EXPECT_FALSE(last.lengthHint.has_value());
    EXPECT_FALSE(last.timeNeutral);
    ASSERT_OK(last.valid());
    EXPECT_NE(first.uuid, last.uuid);
    ASSERT_TRUE(last.session);
    EXPECT_EQ(last.session->session, session);
  }
}

TEST(TestMetaClientMock, Retry) {
  auto doTest = [](ServerSelectionMode mode) -> CoTask<void> {
    MetaClientImpl::Config config;
    config.retry_default().set_retry_init_wait(1_ms);
    config.retry_default().set_retry_max_wait(1_ms);
    config.retry_default().set_retry_total_time(5_s);
    config.set_selection_mode(mode);

    auto state = std::make_shared<MockMetaService::State>();
    state->enableInject = true;
    auto meta = createInjectedMeta(config, state);

    for (size_t i = 0; i < 10; i++) {
      auto result = co_await meta->stat({}, InodeId::root(), "random-path", true);
      CO_ASSERT_OK(result);
    }
    for (size_t i = 0; i < 10; i++) {
      auto session = Uuid::random();
      auto result = co_await meta->open({}, InodeId::root(), "random-path", session, O_RDWR);
      CO_ASSERT_OK(result);
    }
  };

  magic_enum::enum_for_each<ServerSelectionMode>([&](auto mode) { folly::coro::blockingWait(doTest(mode)); });
}

TEST(TestMetaClientMock, CloseAndPruneSession) {
  MetaClientImpl::Config config;
  config.retry_default().set_retry_max_wait(0_s);
  config.set_selection_mode(ServerSelectionMode::UniformRandom);
  config.background_closer().set_prune_session_batch_count(4);
  config.background_closer().set_prune_session_batch_interval(100_ms);
  config.background_closer().set_prune_session_delay(20_ms);
  config.background_closer().set_task_scan(10_ms);
  config.background_closer().set_retry_first_wait(20_ms);
  config.background_closer().set_retry_max_wait(20_ms);

  auto state = std::make_shared<MockMetaService::State>();
  state->enableInject = true;
  auto meta = createInjectedMeta(config, state);
  CPUExecutorGroup exec(2, "TestMetaClientMock");
  meta->start(exec);

  folly::coro::blockingWait([&]() -> CoTask<void> {
    std::vector<std::pair<InodeId, Uuid>> opened;
    std::vector<Uuid> sessions;
    state->enableInject = true;
    for (size_t i = 0; i < 32; i++) {
      auto session = Uuid::random();
      auto result = co_await meta->open({}, InodeId::root(), "random-path", session, O_RDWR);
      if (result.hasError()) {
        sessions.push_back(session);
      } else {
        opened.push_back(std::pair<InodeId, Uuid>(result->id, session));
      }
    }
    for (auto [inode, session] : opened) {
      co_await meta->close({}, inode, session, false, false);
    }
    co_await folly::coro::sleep(std::chrono::seconds(1));
    state->enableInject = false;
    co_await folly::coro::sleep(std::chrono::seconds(5));
    for (auto [inode, session] : opened) {
      CO_ASSERT_TRUE(state->checkClosed(inode));
    }
    for (auto session : sessions) {
      CO_ASSERT_TRUE(state->checkPruned(session)) << session.toHexString();
    }
  }());
  meta->stop();
}

TEST(TestMetaClientMock, ServerSelection) {
  auto mgmtd = hf3fs::tests::FakeMgmtdClient::create({}, 5, 0);
  auto metas =
      mgmtd->getRoutingInfo()->getNodeBy(flat::selectNodeByType(flat::NodeType::META) && flat::selectActiveNode());
  auto checkDist = [](ServerSelectionMode mode, std::map<flat::NodeId, size_t> count) {
    std::vector<std::pair<size_t, flat::NodeId>> vec;
    vec.reserve(count.size());
    for (auto [k, v] : count) {
      vec.push_back({v, k});
    }
    std::sort(vec.begin(), vec.end());
    ASSERT_GE(vec.begin()->first * 2, vec.rbegin()->first) << magic_enum::enum_name(mode);
    fmt::print("mode {}, min {} {}, max {} {}\n",
               magic_enum::enum_name(mode),
               vec.begin()->first,
               vec.begin()->second,
               vec.rbegin()->first,
               vec.rbegin()->second);
  };

  // check distribution
  magic_enum::enum_for_each<ServerSelectionMode>([&](auto mode) {
    std::map<flat::NodeId, size_t> totalCount;
    bool follow = mode == ServerSelectionMode::RandomFollow;
    for (size_t i = 0; i < (follow ? 1000 : 10); i++) {
      std::map<flat::NodeId, size_t> count;
      auto strategy = ServerSelectionStrategy::create(mode, mgmtd, net::Address::Type::RDMA);
      for (size_t j = 0; j < (follow ? 100 : 10000); j++) {
        auto result = strategy->select({});
        ASSERT_OK(result);
        count[result->nodeId]++;
        totalCount[result->nodeId]++;

        // update server without change meta servers
        mgmtd->setRoutingInfo(mgmtd->cloneRoutingInfo());
      }
      if (mode == ServerSelectionMode::RandomFollow) {
        // should only chost one server
        ASSERT_EQ(count.size(), 1);
      }
    }
    checkDist(mode, totalCount);
  });

  // check skip error and update config
  magic_enum::enum_for_each<ServerSelectionMode>([&](auto mode) {
    for (size_t i = 0; i < 1000; i++) {
      auto strategy = ServerSelectionStrategy::create(mode, mgmtd, net::Address::Type::RDMA);
      std::set<flat::NodeId> skip;
      for (size_t j = 0; j < 2 * 5; j++) {
        if (folly::Random::oneIn(10)) {
          mgmtd->clearNodes();
          mgmtd->addNodes(5, 0);
        }
        auto result = strategy->select(skip);
        ASSERT_OK(result);
        auto nodeId = result->nodeId;
        ASSERT_TRUE(mgmtd->getRoutingInfo()->raw()->nodes.contains(nodeId));
        if (skip.contains(nodeId)) {
          for (auto &[node, v] : mgmtd->getRoutingInfo()->raw()->nodes) {
            ASSERT_TRUE(skip.contains(node));
          }
        }
      }
    }
  });
}

TEST(TestMetaClientMock, InodeServerSelection) {
  magic_enum::enum_for_each<ServerSelectionMode>([](auto mode) {
    auto mgmtd = hf3fs::tests::FakeMgmtdClient::create({}, 5, 0);
    auto strategy = ServerSelectionStrategy::create(mode, mgmtd, net::Address::Type::RDMA);
    std::vector<flat::NodeId> nodes;
    for (const auto &[id, node] : mgmtd->getRoutingInfo()->raw()->nodes) {
      nodes.push_back(id);
    }
    for (uint64_t id = 1; id <= 100; ++id) {
      auto inode = InodeId(id);
      auto owner = Weight::select(nodes, inode);
      auto selected = strategy->select({}, inode);
      ASSERT_OK(selected);
      ASSERT_EQ(selected->nodeId, owner);
      auto fallback = strategy->select({owner}, inode);
      ASSERT_OK(fallback);
      ASSERT_NE(fallback->nodeId, owner);
    }

    auto inode = InodeId(42);
    auto owner = Weight::select(nodes, inode);
    auto routing = mgmtd->cloneRoutingInfo();
    routing->raw()->nodes.at(owner).app.serviceGroups.clear();
    mgmtd->setRoutingInfo(routing);
    auto fallback = strategy->select({}, inode);
    ASSERT_OK(fallback);
    ASSERT_NE(fallback->nodeId, owner);

    // All failed nodes must still use the original strategy's last-resort policy.
    auto lastResort = strategy->select(std::set<flat::NodeId>(nodes.begin(), nodes.end()), inode);
    ASSERT_OK(lastResort);
    ASSERT_NE(lastResort->nodeId, owner);

    routing = mgmtd->cloneRoutingInfo();
    routing->raw()->nodes.erase(owner);
    mgmtd->setRoutingInfo(routing);
    std::erase(nodes, owner);
    auto selected = strategy->select({}, inode);
    ASSERT_OK(selected);
    ASSERT_EQ(selected->nodeId, Weight::select(nodes, inode));
  });
}

TEST(TestMetaClientMock, InodeRoutingRetry) {
  struct State {
    std::vector<flat::NodeId> calls;
    std::optional<flat::NodeId> fail;
    bool failNextClose = false;
    std::atomic<bool> closeDone{false};
  };
  struct Service : meta::MockMetaService {
    flat::NodeId node;
    State &state;
    Service(flat::NodeId node, State &state)
        : node(node),
          state(state) {}
    CoTryTask<SyncRsp> sync(serde::CallContext &, const SyncReq &) override {
      state.calls.push_back(node);
      if (state.fail == node) {
        co_return makeError(RPCCode::kTimeout);
      }
      co_return SyncRsp{Inode{}};
    }
    CoTryTask<CloseRsp> close(serde::CallContext &, const CloseReq &) override {
      state.calls.push_back(node);
      if (std::exchange(state.failNextClose, false)) co_return makeError(MetaCode::kBusy);
      state.closeDone = true;
      co_return CloseRsp{Inode{}};
    }
    CoTryTask<JsonRsp> jsonRequest(serde::CallContext &, const JsonReq &) override {
      state.calls.push_back(node);
      co_return JsonRsp("response");
    }
    CoTryTask<SetAttrRsp> setAttr(serde::CallContext &, const SetAttrReq &) override {
      state.calls.push_back(node);
      co_return SetAttrRsp{Inode{}};
    }
    CoTryTask<CreateRsp> create(serde::CallContext &, const CreateReq &) override {
      state.calls.push_back(node);
      co_return CreateRsp{Inode{}, false};
    }
    CoTryTask<StatRsp> stat(serde::CallContext &, const StatReq &) override {
      state.calls.push_back(node);
      co_return StatRsp{};
    }
    CoTryTask<ListRsp> list(serde::CallContext &, const ListReq &) override {
      state.calls.push_back(node);
      co_return ListRsp{};
    }
  };
  auto mgmtd = hf3fs::tests::FakeMgmtdClient::create({}, 5, 0);
  State state;
  std::vector<flat::NodeId> nodes;
  robin_hood::unordered_map<net::Address, serde::ClientMockContext> contexts;
  for (const auto &[id, node] : mgmtd->getRoutingInfo()->raw()->nodes) {
    nodes.push_back(id);
    for (auto address : node.extractAddresses("MetaSerde")) {
      contexts.emplace(address, serde::ClientMockContext::create(std::make_unique<Service>(id, state)));
    }
  }
  MetaClientImpl::Config config;
  config.set_selection_mode(ServerSelectionMode::RoundRobin);
  config.retry_default().set_retry_init_wait(1_ms);
  config.retry_default().set_retry_max_wait(1_ms);
  config.retry_default().set_retry_total_time(1_s);
  auto factory = std::make_unique<MetaClientImpl::StubFactory>(std::move(contexts));
  MetaClientImpl client(ClientId::random(), config, std::move(factory), mgmtd, nullptr, true);
  auto inode = InodeId(42);
  auto owner = Weight::select(nodes, inode);
  auto sync = [&] { return folly::coro::blockingWait(client.sync({}, inode, false, false, std::nullopt)); };
  ASSERT_OK(sync());
  ASSERT_EQ(state.calls, std::vector<flat::NodeId>{owner});

  state.calls.clear();
  ASSERT_OK(folly::coro::blockingWait(client.close({}, inode, Uuid::random(), false, false)));
  ASSERT_OK(folly::coro::blockingWait(client.setIFlags({}, inode, IFlags{})));
  ASSERT_OK(folly::coro::blockingWait(client.create({}, inode, "file", std::nullopt, Permission(0644), O_RDONLY)));
  ASSERT_OK(folly::coro::blockingWait(client.jsonRequest({}, "{}", false, 1024, inode)));
  ASSERT_OK(folly::coro::blockingWait(client.stat({}, inode, std::nullopt, false)));
  ASSERT_OK(folly::coro::blockingWait(
      client.setPermission({}, inode, "file", false, std::nullopt, std::nullopt, Permission(0644))));
  ASSERT_OK(folly::coro::blockingWait(client.stat({}, inode, "file", false)));
  ASSERT_OK(folly::coro::blockingWait(client.list({}, inode, std::nullopt, "", -1, true)));
  ASSERT_OK(folly::coro::blockingWait(client.list({}, inode, "dir", "", -1, true)));
  ASSERT_EQ(state.calls, std::vector<flat::NodeId>(9, owner));

  // A busy close exhausts foreground retries without marking its owner failed.
  // The background close must still choose that owner rather than round-robin.
  state.calls.clear();
  state.failNextClose = true;
  state.closeDone = false;
  config.retry_default().set_retry_init_wait(0_ms);
  config.retry_default().set_retry_max_wait(0_ms);
  config.background_closer().set_task_scan(1_ms);
  config.background_closer().set_retry_first_wait(1_ms);
  CPUExecutorGroup exec(2, "InodeRoutingBackgroundClose");
  client.start(exec);
  folly::coro::blockingWait([&]() -> CoTask<void> {
    CO_ASSERT_ERROR(co_await client.close({}, inode, Uuid::random(), false, false), MetaCode::kBusy);
    auto deadline = SteadyClock::now() + 5_s;
    while (!state.closeDone && SteadyClock::now() < deadline) {
      co_await folly::coro::sleep(std::chrono::milliseconds(10));
    }
  }());
  client.stop();
  ASSERT_TRUE(state.closeDone);
  ASSERT_EQ(state.calls, (std::vector<flat::NodeId>{owner, owner}));
  config.retry_default().set_retry_init_wait(1_ms);
  config.retry_default().set_retry_max_wait(1_ms);

  // Longer paths, and stat and list with inode_routing_reads off, retain round-robin routing.
  // Each call waits inside its own expression: the temporaries it passes by reference must outlive the task.
  auto spread = [&](auto call) {
    state.calls.clear();
    for (size_t i = 0; i < nodes.size(); ++i) {
      if (call().hasError()) return false;
    }
    return std::set<flat::NodeId>(state.calls.begin(), state.calls.end()).size() == nodes.size();
  };
  ASSERT_TRUE(spread([&] {
    return folly::coro::blockingWait(
        client.setPermission({}, inode, "dir/file", false, std::nullopt, std::nullopt, Permission(0644)));
  }));
  ASSERT_TRUE(spread([&] {
    return folly::coro::blockingWait(client.create({}, inode, "dir/file", std::nullopt, Permission(0644), O_RDONLY));
  }));
  ASSERT_TRUE(spread([&] { return folly::coro::blockingWait(client.stat({}, inode, "dir/file", false)); }));
  ASSERT_TRUE(spread([&] { return folly::coro::blockingWait(client.list({}, inode, "dir/sub", "", -1, false)); }));
  config.set_inode_routing_reads(false);
  ASSERT_TRUE(spread([&] { return folly::coro::blockingWait(client.stat({}, inode, "file", false)); }));
  ASSERT_TRUE(spread([&] { return folly::coro::blockingWait(client.list({}, inode, std::nullopt, "", -1, false)); }));
  state.calls.clear();
  ASSERT_OK(folly::coro::blockingWait(client.setIFlags({}, inode, IFlags{})));
  ASSERT_EQ(state.calls, std::vector<flat::NodeId>{owner});
  config.set_inode_routing_reads(true);

  state.calls.clear();
  state.fail = owner;
  ASSERT_OK(sync());
  ASSERT_EQ(state.calls.size(), 2);
  ASSERT_EQ(state.calls.front(), owner);
  ASSERT_NE(state.calls.back(), owner);

  state.calls.clear();
  ASSERT_OK(sync());
  ASSERT_EQ(state.calls.size(), 1);
  ASSERT_NE(state.calls.front(), owner);

  // Disabling prediction restores round-robin for the same inode.
  config.set_inode_routing(false);
  state.calls.clear();
  for (size_t i = 0; i < 4; ++i) {
    ASSERT_OK(sync());
  }
  ASSERT_EQ(std::set<flat::NodeId>(state.calls.begin(), state.calls.end()).size(), 4);
}

TEST_F(TestMetaClient, JsonRequest) {
  auto call = [&](std::string payload, bool readonly = false, uint64_t limit = JsonReq::kMaxRequestSize) {
    return folly::coro::blockingWait(metaClient_->jsonRequest(rootUser, std::move(payload), readonly, limit));
  };
  auto result = call(R"({"op":"capabilities"})", true);
  ASSERT_OK(result);
  auto doc = folly::parseJson(result->payload);
  ASSERT_EQ(doc["operations"][0]["op"].asString(), "capabilities");
  ASSERT_EQ(doc["operations"][0]["access"].asString(), "read");
  ASSERT_EQ(doc["version"].asInt(), 1);
  ASSERT_ERROR(call(R"({"op":"future-operation"})"), StatusCode::kNotSupported);
  ASSERT_ERROR(call(R"({"op":"capabilities","version":2})"), StatusCode::kNotSupported);
  for (auto input : {"[1]", "{", "{}", R"({"op":1})", R"({"op":"capabilities","args":[]})"}) {
    ASSERT_ERROR(call(input), StatusCode::kInvalidArg);
  }
  // No client-side JSON schema or small fixed buffer: unknown fields survive.
  std::string prefix = R"({"op":"capabilities","extension":")";
  std::string suffix = R"("})";
  auto maximum = prefix + std::string(JsonReq::kMaxRequestSize - prefix.size() - suffix.size(), 'x') + suffix;
  ASSERT_OK(call(maximum));
  JsonReq oversized(rootUser, maximum + " ", false);
  oversized.maxResponseSize = 1 << 20;
  ASSERT_ERROR(folly::coro::blockingWait(metaOperator_->jsonRequest(oversized)), MetaCode::kFileTooLarge);
  ASSERT_EQ(doc["max_request_bytes"].asInt(), 16 * 1024 * 1024);
  ASSERT_EQ(doc["max_response_bytes"].asInt(), 16 * 1024 * 1024);
  ASSERT_ERROR(call(R"({"op":"capabilities"})", false, 1), MetaCode::kFileTooLarge);
  ASSERT_ERROR(call(std::string(JsonReq::kMaxRequestSize + 1, 'x')), MetaCode::kFileTooLarge);
  ASSERT_ERROR(call(R"({"op":"capabilities"})", false, JsonReq::kMaxResponseSize + 1), MetaCode::kFileTooLarge);
}

TEST_F(TestMetaClient, InvalidJsonReadAccessStillRejectsExecution) {
  for (auto [payload, error] : {std::pair{"{", StatusCode::kInvalidArg},
                                std::pair{"{}", StatusCode::kInvalidArg},
                                std::pair{R"({"op":"unknown"})", StatusCode::kNotSupported},
                                std::pair{R"({"op":"capabilities","version":2})", StatusCode::kNotSupported}}) {
    JsonReq req(rootUser, payload, true);
    req.maxResponseSize = JsonReq::kMaxResponseSize;
    EXPECT_EQ(server::JsonOperations::access(req), serde::MethodAccess::Read);
    ASSERT_ERROR(folly::coro::blockingWait(server::JsonOperations::execute(*metaOperator_, req)), error);
  }
}

TEST_F(TestMetaClient, JsonRequestBoundInode) {
  const std::string payload = R"({"op":"capabilities","inode":"forged","bound_inode":"forged","args":{"inode":999}})";
  auto call = [&](std::optional<InodeId> inode) {
    return folly::coro::blockingWait(
        metaClient_->jsonRequest(rootUser, payload, true, JsonReq::kMaxResponseSize, inode));
  };
  for (auto inode : {InodeId::root(), InodeId(42)}) {
    auto result = call(inode);
    ASSERT_OK(result);
    EXPECT_EQ(folly::parseJson(result->payload)["bound_inode"].asString(), inode.toHexString());
  }
  auto unbound = call(std::nullopt);
  ASSERT_OK(unbound);
  EXPECT_FALSE(folly::parseJson(unbound->payload).count("bound_inode"));
  ASSERT_ERROR(call(InodeId::metaJson()), StatusCode::kInvalidArg);
  JsonReq invalid(rootUser, payload, false);
  invalid.maxResponseSize = JsonReq::kMaxResponseSize;
  invalid.inode = InodeId::virt();
  ASSERT_ERROR(folly::coro::blockingWait(metaOperator_->jsonRequest(invalid)), StatusCode::kInvalidArg);
}

TEST(TestMetaClientMock, JsonBoundRequestRetries) {
  struct Service : meta::MockMetaService {
    size_t &calls;
    std::optional<Uuid> uuid;
    std::optional<ClientId> client;
    explicit Service(size_t &calls)
        : calls(calls) {}
    CoTryTask<JsonRsp> jsonRequest(serde::CallContext &, const JsonReq &req) override {
      ++calls;
      if (!uuid) {
        uuid = req.uuid;
        client = req.client;
      }
      EXPECT_EQ(req.uuid, *uuid);
      EXPECT_EQ(req.client, *client);
      EXPECT_EQ(req.inode, InodeId(42));
      EXPECT_EQ(req.payload, "opaque request");
      EXPECT_EQ(req.maxResponseSize, 16000);
      EXPECT_TRUE(req.readonly);
      if (calls == 1) co_return makeError(RPCCode::kTimeout);
      co_return JsonRsp("response");
    }
  };
  size_t calls = 0;
  auto ctx = serde::ClientMockContext::create(std::make_unique<Service>(calls));
  MetaClientImpl::Config config;
  config.retry_default().set_retry_init_wait(1_ms);
  config.retry_default().set_retry_max_wait(1_ms);
  config.retry_default().set_retry_total_time(1_s);
  MetaClientImpl client(ClientId::random(),
                        config,
                        std::make_unique<MetaClientImpl::StubFactory>(ctx),
                        hf3fs::tests::FakeMgmtdClient::create({}, 1, 0),
                        nullptr,
                        true);
  auto result = folly::coro::blockingWait(client.jsonRequest({}, "opaque request", true, 16000, InodeId(42)));
  ASSERT_OK(result);
  EXPECT_EQ(result->payload, "response");
  EXPECT_EQ(calls, 2);
}

TEST(TestMetaClientMock, JsonRequestRetriesWithSameIdentity) {
  struct Service : meta::MockMetaService {
    size_t &calls;
    std::optional<Uuid> uuid;
    std::optional<ClientId> client;
    explicit Service(size_t &calls)
        : calls(calls) {}
    CoTryTask<JsonRsp> jsonRequest(serde::CallContext &, const JsonReq &req) override {
      ++calls;
      if (!uuid) {
        uuid = req.uuid;
        client = req.client;
      }
      EXPECT_EQ(req.uuid, *uuid);
      EXPECT_EQ(req.client, *client);
      EXPECT_EQ(req.payload, "not parsed by the client");
      EXPECT_FALSE(req.inode);
      EXPECT_TRUE(req.readonly);
      EXPECT_EQ(req.maxResponseSize, JsonReq::kMaxRequestSize);
      EXPECT_NE(req.client.uuid, Uuid::zero());
      EXPECT_NE(req.uuid, Uuid::zero());
      if (calls == 1) co_return makeError(RPCCode::kTimeout);
      co_return JsonRsp("response");
    }
  };
  size_t calls = 0;
  auto ctx = serde::ClientMockContext::create(std::make_unique<Service>(calls));
  MetaClientImpl::Config config;
  config.retry_default().set_retry_init_wait(1_ms);
  config.retry_default().set_retry_max_wait(1_ms);
  config.retry_default().set_retry_total_time(1_s);
  MetaClientImpl client(ClientId::random(),
                        config,
                        std::make_unique<MetaClientImpl::StubFactory>(ctx),
                        hf3fs::tests::FakeMgmtdClient::create({}, 1, 0),
                        nullptr,
                        true);
  auto result =
      folly::coro::blockingWait(client.jsonRequest({}, "not parsed by the client", true, JsonReq::kMaxRequestSize));
  ASSERT_OK(result);
  EXPECT_EQ(result->payload, "response");
  ASSERT_EQ(calls, 2);
}

TEST(TestMetaClientMock, JsonResponseUsesCallerCapacity) {
  struct Service : meta::MockMetaService {
    CoTryTask<JsonRsp> jsonRequest(serde::CallContext &, const JsonReq &) override {
      co_return JsonRsp(std::string(1024 * 1024, 'x'));
    }
  };
  auto ctx = serde::ClientMockContext::create(std::make_unique<Service>());
  MetaClientImpl::Config config;
  MetaClientImpl client(ClientId::random(),
                        config,
                        std::make_unique<MetaClientImpl::StubFactory>(ctx),
                        hf3fs::tests::FakeMgmtdClient::create({}, 1, 0),
                        nullptr,
                        true);
  auto call = [&](uint64_t capacity) {
    return folly::coro::blockingWait(client.jsonRequest({}, "{}", false, capacity));
  };
  auto result = call(1024 * 1024);
  ASSERT_OK(result);
  ASSERT_EQ(result->payload.size(), 1024 * 1024);
  ASSERT_ERROR(call(1024 * 1024 - 1), MetaCode::kFileTooLarge);
}

TEST(TestMetaClientMock, JsonFailuresRespectNodeHealth) {
  for (auto [error, threshold] :
       {std::pair{RPCCode::kInvalidMethodID, 1u}, std::pair{RPCCode::kTimeout, 2u}, std::pair{RPCCode::kTimeout, 1u}}) {
    struct State {
      status_code_t error;
      std::vector<flat::NodeId> jsonCalls;
      std::vector<flat::NodeId> syncCalls;
    } state{error, {}, {}};
    struct Service : meta::MockMetaService {
      flat::NodeId node;
      State &state;
      Service(flat::NodeId node, State &state)
          : node(node),
            state(state) {}
      CoTryTask<JsonRsp> jsonRequest(serde::CallContext &, const JsonReq &) override {
        state.jsonCalls.push_back(node);
        if (node == state.jsonCalls.front()) co_return makeError(state.error);
        co_return JsonRsp("response");
      }
      CoTryTask<SyncRsp> sync(serde::CallContext &, const SyncReq &) override {
        state.syncCalls.push_back(node);
        co_return SyncRsp{Inode{}};
      }
    };
    auto mgmtd = hf3fs::tests::FakeMgmtdClient::create({}, 5, 0);
    std::vector<flat::NodeId> nodes;
    robin_hood::unordered_map<net::Address, serde::ClientMockContext> contexts;
    for (const auto &[id, node] : mgmtd->getRoutingInfo()->raw()->nodes) {
      nodes.push_back(id);
      for (auto address : node.extractAddresses("MetaSerde")) {
        contexts.emplace(address, serde::ClientMockContext::create(std::make_unique<Service>(id, state)));
      }
    }
    MetaClientImpl::Config config;
    config.retry_default().set_max_failures_before_failover(threshold);
    config.retry_default().set_retry_init_wait(1_ms);
    config.retry_default().set_retry_max_wait(1_ms);
    config.retry_default().set_retry_total_time(1_s);
    MetaClientImpl client(ClientId::random(),
                          config,
                          std::make_unique<MetaClientImpl::StubFactory>(std::move(contexts)),
                          mgmtd,
                          nullptr,
                          true);
    auto result = folly::coro::blockingWait(client.jsonRequest({}, "{}", false, JsonReq::kMaxResponseSize));
    if (error == RPCCode::kInvalidMethodID) {
      ASSERT_ERROR(result, StatusCode::kNotSupported);
      ASSERT_EQ(state.jsonCalls.size(), 1);
    } else {
      ASSERT_OK(result);
      ASSERT_EQ(state.jsonCalls.size(), threshold + 1);
      for (size_t i = 0; i < threshold; ++i) EXPECT_EQ(state.jsonCalls[i], state.jsonCalls.front());
      EXPECT_NE(state.jsonCalls.back(), state.jsonCalls.front());
    }
    auto selected = state.jsonCalls.front();
    InodeId inode(1);
    while (Weight::select(nodes, inode) != selected && inode.u64() < 10000) inode = InodeId(inode.u64() + 1);
    ASSERT_EQ(Weight::select(nodes, inode), selected);
    ASSERT_OK(folly::coro::blockingWait(client.sync({}, inode, false, false, std::nullopt)));
    ASSERT_EQ(state.syncCalls.size(), 1);
    if (error == RPCCode::kTimeout) {
      EXPECT_NE(state.syncCalls.front(), selected);
    } else {
      EXPECT_EQ(state.syncCalls.front(), selected);
    }
  }
}

TEST(TestMetaClientError, Error) {
  for (status_code_t code = 1; code < std::numeric_limits<status_code_t>::max(); code++) {
    auto success = ErrorHandling::success(Status(code));
    auto retryable = ErrorHandling::retryable(Status(code));
    auto serverError = ErrorHandling::serverError(Status(code));
    if (serverError) {
      ASSERT_FALSE(success);
      if (code != RPCCode::kInvalidMethodID) {
        ASSERT_TRUE(retryable);
      }
    }
  }
}

TEST_F(TestMetaClient, CheckRoutingInfo) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    Inode file = meta::server::Inode::newFile(
        InodeId(),
        Acl(),
        Layout::newChainRange(flat::ChainTableId(5), flat::ChainTableVersion(2), 4096, 16, 1),
        {});
    auto dir = meta::server::Inode::newDirectory(InodeId(), InodeId(), "name", Acl(), Layout(), {});

    auto routing = mgmtdClient_->getRoutingInfo()->raw();
    CO_ASSERT_FALSE(RoutingInfoChecker::checkRoutingInfo(file, *routing));
    CO_ASSERT_TRUE(RoutingInfoChecker::checkRoutingInfo(dir, *routing));

    mgmtdClient_->addChainTable(flat::ChainTableId(5), 1024);
    routing = mgmtdClient_->getRoutingInfo()->raw();
    CO_ASSERT_FALSE(RoutingInfoChecker::checkRoutingInfo(file, *routing));
    CO_ASSERT_TRUE(RoutingInfoChecker::checkRoutingInfo(dir, *routing));
    CO_ASSERT_FALSE(RoutingInfoChecker::checkRoutingInfo(OpenRsp(file, false), *routing));
    CO_ASSERT_FALSE(RoutingInfoChecker::checkRoutingInfo(CloseRsp(file), *routing));
    CO_ASSERT_FALSE(RoutingInfoChecker::checkRoutingInfo(StatRsp(file), *routing));
    CO_ASSERT_FALSE(RoutingInfoChecker::checkRoutingInfo(SyncRsp(file), *routing));
    CO_ASSERT_FALSE(RoutingInfoChecker::checkRoutingInfo(BatchStatRsp({std::optional(file)}), *routing));

    mgmtdClient_->addChainTable(flat::ChainTableId(5), 1024);
    routing = mgmtdClient_->getRoutingInfo()->raw();
    CO_ASSERT_TRUE(RoutingInfoChecker::checkRoutingInfo(file, *routing));
    CO_ASSERT_TRUE(RoutingInfoChecker::checkRoutingInfo(dir, *routing));
    CO_ASSERT_TRUE(RoutingInfoChecker::checkRoutingInfo(OpenRsp(file, false), *routing));
    CO_ASSERT_TRUE(RoutingInfoChecker::checkRoutingInfo(CloseRsp(file), *routing));
    CO_ASSERT_TRUE(RoutingInfoChecker::checkRoutingInfo(StatRsp(file), *routing));
    CO_ASSERT_TRUE(RoutingInfoChecker::checkRoutingInfo(SyncRsp(file), *routing));
    CO_ASSERT_TRUE(RoutingInfoChecker::checkRoutingInfo(BatchStatRsp({std::optional(file)}), *routing));
  }());
}

TEST_F(TestMetaClient, RecursiveDirectoryIterator_dfs) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    RecursiveDirectoryIterator iter(*metaClient_, rootUser, "");
    auto result = iter.dfs(InodeId::root(), "a/b");
    while (auto entry = co_await result.next()) {
      XLOGF(INFO, "path: {}", entry->path);
      CO_ASSERT_GE(entry->path.string(), "a/b");
    }
  }());
}

TEST_F(TestMetaClient, RecursiveDirectoryIterator_seek) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    RecursiveDirectoryIterator iter(*metaClient_, rootUser, "a");
    CO_AWAIT_ASSERT_OK(iter.open());

    CO_AWAIT_ASSERT_OK(iter.seek("d/e"));
    while (auto entry = co_await iter.next()) {
      XLOGF(INFO, "path: {}", entry->path);
      CO_ASSERT_EQ(entry->path.begin()->string(), "d");
      CO_ASSERT_GE(entry->path.string(), "d/e");
    }

    CO_AWAIT_ASSERT_OK(iter.seek("b/x"));
    while (auto entry = co_await iter.next()) {
      XLOGF(INFO, "path: {}", entry->path);
      CO_ASSERT_EQ(entry->path.begin()->string(), "d");
    }

    CO_AWAIT_ASSERT_OK(iter.seek("d/x"));
    while (auto entry = co_await iter.next()) {
      XLOGF(INFO, "path: {}", entry->path);
      CO_ASSERT_TRUE(false);
    }
  }());
}

TEST_F(TestMetaClient, RecursiveDirectoryIterator_open) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    RecursiveDirectoryIterator iter0(*metaClient_, rootUser, "x");
    CO_AWAIT_ASSERT_ERROR(MetaCode::kNotFound, iter0.open());
    RecursiveDirectoryIterator iter1(*metaClient_, rootUser, "a/x");
    CO_AWAIT_ASSERT_ERROR(MetaCode::kNotFound, iter1.open());
    RecursiveDirectoryIterator iter2(*metaClient_, rootUser, "a/b/c");
    CO_AWAIT_ASSERT_OK(iter2.open());
  }());
}

TEST_F(TestMetaClient, AtimeCollectorAcceptance) {
  const auto id = InodeId(100);
  EXPECT_FALSE(metaClient_->reportAtime(id));
  auto &collector = metaClientConfig_.atime_collector();
  collector.set_enable(true);
  // Below the shard count, the per-shard capacity is zero.
  collector.set_max_buffer_entries(1);
  EXPECT_FALSE(metaClient_->reportAtime(id));
  collector.set_max_buffer_entries(100000);
  EXPECT_TRUE(metaClient_->reportAtime(id));
  collector.set_max_buffer_entries(1);
  EXPECT_TRUE(metaClient_->reportAtime(id));  // Already queued despite capacity.
  EXPECT_FALSE(metaClient_->reportAtime(InodeId(101)));
  collector.set_enable(false);
  EXPECT_FALSE(metaClient_->reportAtime(id));
}

TEST_F(TestMetaClient, ReadAtimeRetriesRejectedCollectorOnNextSample) {
  fuse::FuseConfig config;
  config.meta().atime_collector().set_enable(true);
  const auto now = UtcTime::fromMicroseconds(2000000000000000);
  Inode snapshot(InodeId(100), InodeData{File{}});
  snapshot.atime = snapshot.mtime = snapshot.ctime = now - 2_d;
  fuse::RcInode inode(snapshot, 1, SteadyClock::now());
  auto &collector = metaClientConfig_.atime_collector();
  collector.set_enable(true);
  collector.set_max_buffer_entries(1);

  auto claim = inode.recordReadAndTryReportAtime(4096, config, now);
  ASSERT_TRUE(claim);
  ASSERT_FALSE(metaClient_->reportAtime(snapshot.id));
  inode.readAtime.cancelReport(*claim);
  EXPECT_EQ(inode.readAtime.latestRead(), now);
  EXPECT_FALSE(inode.recordReadAndTryReportAtime(4096, config, now + 10_min - 1_us));

  collector.set_max_buffer_entries(100000);
  auto retry = inode.recordReadAndTryReportAtime(4096, config, now + 10_min);
  ASSERT_TRUE(retry);
  ASSERT_TRUE(metaClient_->reportAtime(snapshot.id));
  EXPECT_FALSE(inode.recordReadAndTryReportAtime(4096, config, now + 20_min));
  EXPECT_TRUE(inode.recordReadAndTryReportAtime(4096, config, now + 1_d + 10_min));
}

class TestMetaClientAtime : public TestMetaClient {
 public:
  TestMetaClientAtime()
      : TestMetaClient(SkipInit{}) {
    metaConfig_.atime().set_enable(true);
    metaConfig_.atime().set_flush_min_count(1);
    metaConfig_.atime().set_flush_max_delay(0_s);
    metaConfig_.atime().set_check_interval(50_ms);
    metaConfig_.atime().set_atime_granularity(3600_s);
    metaConfig_.atime().set_relatime_threshold(0_s);
    metaConfig_.atime().set_enable_forward(false);

    init(1, false);
  }
};

TEST_F(TestMetaClientAtime, batchUpdateAtime) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    // Create a file.
    auto create = co_await metaOperator_->create({rootUser, PathAt("testfile"), {}, O_EXCL, Permission(0644)});
    CO_ASSERT_OK(create);
    auto inodeId = create->stat.id;

    // Set atime to the epoch.
    {
      auto txn = kvEngine_->createReadWriteTransaction();
      auto loadResult = co_await meta::server::Inode::load(*txn, inodeId);
      CO_ASSERT_OK(loadResult);
      CO_ASSERT_TRUE(loadResult->has_value());
      loadResult->value().atime = UtcTime::fromSeconds(0);
      loadResult->value().mtime = UtcTime::fromSeconds(0);
      loadResult->value().ctime = UtcTime::fromSeconds(0);
      CO_ASSERT_OK(co_await loadResult->value().store(*txn));
      CO_ASSERT_OK(co_await txn->commit());
    }

    // Send batchUpdateAtime through the client.
    std::vector<InodeId> inodes = {inodeId};
    CO_ASSERT_OK(co_await metaClient_->batchUpdateAtime(rootUser, inodes));

    // Wait for the flush.
    co_await folly::coro::sleep(std::chrono::milliseconds(300));

    // Check that atime advanced and was rounded down to the hour.
    {
      auto txn = kvEngine_->createReadonlyTransaction();
      auto loadResult = co_await meta::server::Inode::snapshotLoad(*txn, inodeId);
      CO_ASSERT_OK(loadResult);
      CO_ASSERT_TRUE(loadResult->has_value());
      auto atime = loadResult->value().atime;
      CO_ASSERT_GT(atime.toSeconds(), 0);
      CO_ASSERT_EQ(atime.toSeconds() % 3600, 0);
    }
  }());
}

TEST_F(TestMetaClientAtime, batchSplit) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    // Create multiple files.
    std::vector<InodeId> inodeIds;
    for (int i = 0; i < 20; i++) {
      auto name = fmt::format("file{}", i);
      auto create = co_await metaOperator_->create({rootUser, PathAt(name), {}, O_EXCL, Permission(0644)});
      CO_ASSERT_OK(create);
      inodeIds.push_back(create->stat.id);
    }

    // Set atime to the epoch.
    for (auto id : inodeIds) {
      auto txn = kvEngine_->createReadWriteTransaction();
      auto loadResult = co_await meta::server::Inode::load(*txn, id);
      CO_ASSERT_OK(loadResult);
      loadResult->value().atime = UtcTime::fromSeconds(0);
      loadResult->value().mtime = UtcTime::fromSeconds(0);
      loadResult->value().ctime = UtcTime::fromSeconds(0);
      CO_ASSERT_OK(co_await loadResult->value().store(*txn));
      CO_ASSERT_OK(co_await txn->commit());
    }

    // Use a small batch size to exercise automatic request splitting.
    metaClientConfig_.set_max_atime_batch_size(5);

    CO_ASSERT_OK(co_await metaClient_->batchUpdateAtime(rootUser, inodeIds));

    co_await folly::coro::sleep(std::chrono::milliseconds(300));

    // Check that every file received an atime update.
    for (auto id : inodeIds) {
      auto txn = kvEngine_->createReadonlyTransaction();
      auto loadResult = co_await meta::server::Inode::snapshotLoad(*txn, id);
      CO_ASSERT_OK(loadResult);
      CO_ASSERT_TRUE(loadResult->has_value());
      CO_ASSERT_GT(loadResult->value().atime.toSeconds(), 0) << fmt::format("inode {} atime not updated", id);
    }
  }());
}

}  // namespace
}  // namespace hf3fs::meta::client::tests
