#include <array>
#include <fcntl.h>
#include <folly/Random.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/GtestHelpers.h>
#include <folly/experimental/coro/Task.h>
#include <gtest/gtest.h>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "common/kv/ITransaction.h"
#include "common/kv/mem/MemKV.h"
#include "common/kv/mem/MemKVEngine.h"
#include "common/utils/Coroutine.h"
#include "common/utils/FaultInjection.h"
#include "common/utils/Path.h"
#include "common/utils/RandomUtils.h"
#include "common/utils/Result.h"
#include "common/utils/StatusCode.h"
#include "fbs/core/user/User.h"
#include "fbs/meta/Common.h"
#include "fbs/meta/Schema.h"
#include "fbs/meta/Service.h"
#include "fdb/FDB.h"
#include "fmt/core.h"
#include "gtest/gtest.h"
#include "meta/store/Inode.h"
#include "meta/store/MetaStore.h"
#include "meta/store/ops/BatchOperation.h"
#include "tests/GtestHelpers.h"
#include "tests/meta/MetaTestBase.h"
#include "tests/meta/MonitorSamples.h"

namespace hf3fs::meta::server {
namespace {

template <typename KV>
class TestCreate : public MetaTestBase<KV> {};

using KVTypes = MetaKVTypes;
TYPED_TEST_SUITE(TestCreate, KVTypes);

TYPED_TEST(TestCreate, LegacyEngineFlagAndInodeRemainCompatible) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config cfg;
    CO_ASSERT_OK(cfg.mock_meta().update(toml::parse(R"(
      enable_new_chunk_engine = true
      iflags_chunk_engine = false
    )")));
    auto cluster = this->createMockCluster(cfg);
    auto &meta = cluster.meta().getOperator();
    auto dir = co_await meta.mkdirs({SUPER_USER, "legacy-engine", p755, false});
    CO_ASSERT_OK(dir);
    // The old flag is accepted as inert metadata even when its old gate is off.
    CO_ASSERT_OK(co_await meta.setAttr(SetAttrReq::setIFlags(SUPER_USER, dir->stat.id, IFlags(FS_NEW_CHUNK_ENGINE))));
    auto child = co_await meta.mkdirs({SUPER_USER, "legacy-engine/child", p755, false});
    CO_ASSERT_OK(child);
    CO_ASSERT_TRUE(child->stat.acl.iflags & FS_NEW_CHUNK_ENGINE);
    CO_ASSERT_EQ(child->stat.id.u64() & InodeId::kNewChunkEngineMask, 0);
    auto created = co_await meta.create({SUPER_USER, "legacy-engine/child/file", {}, O_RDONLY, p644});
    CO_ASSERT_OK(created);
    CO_ASSERT_EQ(created->stat.id.u64() & InodeId::kNewChunkEngineMask, 0);
    auto link = co_await meta.symlink({SUPER_USER, "legacy-engine/child/link", "file"});
    CO_ASSERT_OK(link);
    CO_ASSERT_EQ(link->stat.id.u64() & InodeId::kNewChunkEngineMask, 0);

    // Simulate an inode written by an old server. Neither reading it nor an
    // unrelated metadata write may clear bit 56 or change chunk addressing.
    Inode legacy(created->stat);
    legacy.id = InodeId(legacy.id.u64() | InodeId::kNewChunkEngineMask);
    legacy.asFile().length = 17;
    auto chunk = legacy.asFile().getChunkId(legacy.id, 0);
    CO_ASSERT_OK(chunk);
    READ_WRITE_TRANSACTION_OK({
      CO_ASSERT_OK(co_await legacy.store(*txn));
      auto entry = DirEntry::newFile(child->stat.id, "stored-file", legacy.id);
      CO_ASSERT_OK(co_await entry.store(*txn));
    });
    CO_ASSERT_OK(co_await meta.setAttr(SetAttrReq::setIFlags(SUPER_USER, legacy.id, IFlags(FS_HUGE_FILE_FL))));
    auto loaded = co_await meta.stat({SUPER_USER, "legacy-engine/child/stored-file", AtFlags()});
    CO_ASSERT_OK(loaded);
    CO_ASSERT_EQ(loaded->stat.id, legacy.id);
    CO_ASSERT_EQ(loaded->stat.asFile().length, 17);
    auto loadedChunk = loaded->stat.asFile().getChunkId(loaded->stat.id, 0);
    CO_ASSERT_OK(loadedChunk);
    CO_ASSERT_EQ(*loadedChunk, *chunk);
  }());
}

TYPED_TEST(TestCreate, Basic) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config cfg;
    cfg.mock_meta().set_check_file_hole(true);
    auto cluster = this->createMockCluster(cfg);
    auto &meta = cluster.meta().getOperator();

    CO_ASSERT_OK(co_await this->warmCache(meta, "file"));

    // create "file", should success
    CO_ASSERT_OK(co_await meta.create({SUPER_USER, "file", {}, O_RDONLY, p644}));

    // create "file" again should success
    CO_ASSERT_OK(co_await meta.create({SUPER_USER, "file", {}, O_RDONLY, p644}));

    // Writable creates accept a sessionless open by default.
    CO_ASSERT_OK(co_await meta.create({SUPER_USER, "sessionless", {}, O_RDWR, p644}));

    // create "file" again with or without O_EXCL
    CO_ASSERT_ERROR(co_await meta.create({SUPER_USER, "file", {}, O_EXCL, p644}), MetaCode::kExists);
    CO_ASSERT_OK(co_await meta.create({SUPER_USER, "file", {}, O_RDONLY, p644}));

    // other have no create permission, but can open files that already exists.
    flat::UserInfo otherUser(Uid(1), Gid(1), String());
    CO_ASSERT_OK(co_await meta.create({otherUser, "file", {}, O_RDONLY, p644}));
    CO_ASSERT_ERROR(co_await meta.create({otherUser, "file2", {}, O_RDONLY, p644}), MetaCode::kNoPermission);

    // create under a directory that not exist
    CO_ASSERT_ERROR(co_await meta.create({SUPER_USER, "directory/file", {}, O_RDONLY, p644}), MetaCode::kNotFound);
    CO_ASSERT_ERROR(
        co_await meta.create({SUPER_USER, PathAt(MetaTestHelper::randomInodeId(), "file"), {}, O_RDONLY, p644}),
        MetaCode::kNotFound);

    CO_ASSERT_ERROR(co_await meta.create({SUPER_USER, "/", {}, O_RDONLY, p644}), StatusCode::kInvalidArg);
    CO_ASSERT_ERROR(co_await meta.create({SUPER_USER, "a/", {}, O_RDONLY, p644}), StatusCode::kInvalidArg);
    CO_ASSERT_ERROR(co_await meta.create({SUPER_USER, "/a/b/.", {}, O_RDONLY, p644}), StatusCode::kInvalidArg);
    CO_ASSERT_ERROR(co_await meta.create({SUPER_USER, "/a/..", {}, O_RDONLY, p644}), StatusCode::kInvalidArg);

    // create under directory
    CO_ASSERT_OK(co_await meta.mkdirs({SUPER_USER, "directory/sub-directory", p755, true}));
    CO_ASSERT_OK(co_await meta.create({SUPER_USER, "directory/file", {}, O_EXCL, p644}));
    auto oresult = co_await meta.open({SUPER_USER, "directory", {}, O_DIRECTORY});
    CO_ASSERT_OK(oresult);
    CO_ASSERT_OK(co_await meta.create({SUPER_USER, PathAt(oresult->stat.id, "file2"), {}, O_EXCL, p644}));

    CO_ASSERT_ERROR(co_await meta.create({SUPER_USER, "directory/sub-directory", {}, O_RDONLY, p644}),
                    MetaCode::kIsDirectory);

    READ_ONLY_TRANSACTION({
      auto result = co_await DirEntryList::snapshotLoad(*txn, InodeId::root(), "", 4096);
      CO_ASSERT_OK(result);
      CO_ASSERT_EQ(result->entries.size(), 4);  // file, sessionless, directory, startup-created trash
      for (size_t i = 0; i < result->entries.size(); i++) {
        fmt::print("{}/{} -> {}\n", result->entries.at(i).parent, result->entries.at(i).name, result->entries.at(i).id);
      }
    });
  }());
}

TYPED_TEST(TestCreate, BatchOperationNameSplitsLocalAndForwarded) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    // One meta owns the parent, so a request marked as already forwarded is not
    // forwarded a second time.
    config.set_num_meta(1);
    auto cluster = this->createMockCluster(config);
    auto &meta = cluster.meta().getOperator();
    const auto parent = InodeId::root();

    CollectedSamples{};
    CO_ASSERT_OK(co_await meta.create({SUPER_USER, PathAt(parent, "direct"), {}, O_RDONLY, p644}));
    CreateReq forwarded{SUPER_USER, PathAt(parent, "forwarded"), {}, O_RDONLY, p644};
    // A forwarded RPC reaches the owner with the source node recorded here.
    forwarded.forward = flat::NodeId(4242);
    CO_ASSERT_OK(co_await meta.create(std::move(forwarded)));

    const CollectedSamples samples;
    EXPECT_EQ(samples.sumInstance("meta_server.op_total", "create_local"), 1);
    EXPECT_EQ(samples.sumInstance("meta_server.op_total", "create_forwarded"), 1);
    // Single-name creates go straight to the batch path, so the plain name is
    // not used for them.
    EXPECT_EQ(samples.sumInstance("meta_server.op_total", "create"), 0);

    // A path-form create first runs the open-existing pre-check, recorded as
    // `create`. An existing file ends the request there.
    auto dir = co_await meta.mkdirs({SUPER_USER, "dir", p755, false});
    CO_ASSERT_OK(dir);
    CO_ASSERT_OK(co_await meta.create({SUPER_USER, PathAt(dir->stat.id, "existing"), {}, O_RDONLY, p644}));
    CollectedSamples{};
    CO_ASSERT_OK(co_await meta.create({SUPER_USER, "dir/existing", {}, O_RDONLY, p644}));
    const CollectedSamples existing;
    EXPECT_EQ(existing.sumInstance("meta_server.op_total", "create"), 1);
    EXPECT_EQ(existing.sumInstance("meta_server.op_total", "create_local"), 0);

    // A new file continues as (parent, name) into the batch path, so the same
    // RPC is recorded under both names.
    CollectedSamples{};
    CO_ASSERT_OK(co_await meta.create({SUPER_USER, "dir/new", {}, O_RDONLY, p644}));
    const CollectedSamples created;
    EXPECT_EQ(created.sumInstance("meta_server.op_total", "create"), 1);
    EXPECT_EQ(created.sumInstance("meta_server.op_total", "create_local"), 1);
  }());
}

TYPED_TEST(TestCreate, TestSetGid) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = this->createMockCluster();
    auto &meta = cluster.meta().getOperator();

    auto shareGroup = Gid(12345);
    CO_ASSERT_OK(co_await meta.mkdirs({SUPER_USER, "shared", Permission(S_ISGID | 0777), false}));
    CO_ASSERT_OK(co_await meta.setAttr(
        SetAttrReq::setPermission(SUPER_USER, "shared", AtFlags(), std::nullopt, shareGroup, std::nullopt)));
    auto dir = co_await meta.mkdirs({SUPER_USER, "shared/subdir1/subdir2", Permission(0070), true});
    CO_ASSERT_OK(dir);
    CO_ASSERT_TRUE(dir->stat.acl.perm & S_ISGID) << fmt::format("{:o}", dir->stat.acl.uid);

    auto file = co_await meta.create({SUPER_USER, "shared/subdir1/subdir2/file", {}, O_RDONLY, Permission(0640)});
    CO_ASSERT_OK(file);
    CO_ASSERT_EQ(file->stat.acl.gid, shareGroup);
    CO_ASSERT_FALSE(file->stat.acl.perm & S_ISGID);

    CO_ASSERT_OK(
        co_await meta.open({flat::UserInfo{Uid(1), shareGroup, ""}, "shared/subdir1/subdir2/file", {}, O_RDONLY}));
  }());
}

TYPED_TEST(TestCreate, ConflictSet) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    config.set_num_meta(1);
    auto cluster = this->createMockCluster(config);
    auto &store = cluster.meta().getStore();
    auto &meta = cluster.meta().getOperator();

    {
      auto path = "create-new-file";
      auto session = MetaTestHelper::randomSession();
      InodeId inodeId;
      CHECK_CONFLICT_SET(
          [&](auto &txn) -> CoTask<void> {
            auto req = CreateReq(SUPER_USER, Path(path), session, O_RDWR, p644);
            auto createResult = co_await BatchedOp::create(store, txn, req);
            CO_ASSERT_OK(createResult);
            inodeId = createResult->stat.id;
          },
          (std::vector<String>{
              MetaTestHelper::getInodeKey(InodeId::root()),           // parent Inode
              MetaTestHelper::getDirEntryKey(InodeId::root(), path),  // dir entry
              MetaTestHelper::getInodeKey(inodeId),
          }),
          (std::vector<String>{
              MetaTestHelper::getDirEntryKey(InodeId::root(), path),  // dir entry
              MetaTestHelper::getInodeKey(inodeId),
              MetaTestHelper::getInodeSessionKey(FileSession::create(inodeId, session)),
              // MetaTestHelper::getClientSessionKey(FileSession::create(inodeId, session)),
          }),
          true);
    }

    {
      auto path = "create-trunc-exists-file";
      auto result = co_await meta.create({SUPER_USER, path, {}, O_RDONLY, p644});
      CO_ASSERT_OK(result);
      auto session = MetaTestHelper::randomSession();
      InodeId inodeId;
      CHECK_CONFLICT_SET(
          [&](auto &txn) -> CoTask<void> {
            auto req = CreateReq(SUPER_USER, Path(path), session, O_TRUNC | O_WRONLY, p644);
            auto createResult = co_await BatchedOp::create(store, txn, req);
            CO_ASSERT_OK(createResult);
            inodeId = createResult->stat.id;
          },
          (std::vector<String>{MetaTestHelper::getInodeKey(inodeId)}),
          (std::vector<String>{
              MetaTestHelper::getInodeSessionKey(FileSession::create(inodeId, session)),
              // MetaTestHelper::getClientSessionKey(FileSession::create(inodeId, session))
          }),
          true);
    }

    {
      auto path = "create-open-exists-file";
      auto result = co_await meta.create({SUPER_USER, path, {}, O_RDONLY | O_CREAT, p644});
      CO_ASSERT_OK(result);
      CHECK_CONFLICT_SET(
          [&](auto &txn) -> CoTask<void> {
            auto req = CreateReq(SUPER_USER, Path(path), {}, O_RDONLY | O_CREAT, p644);
            CO_ASSERT_OK(co_await BatchedOp::create(store, txn, req));
          },
          (std::vector<String>{}),
          (std::vector<String>{}),
          true);
    }
  }());
}

TYPED_TEST(TestCreate, Concurrent) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    config.set_num_meta(1);
    auto cluster = this->createMockCluster(config);
    auto &store = cluster.meta().getStore();

    // concurrent create on same path should conflict
    for (int i = 0; i < 100; i++) {
      auto path = std::to_string(i) + ".txt";
      auto createTask = [&](auto &txn) -> CoTask<void> {
        auto req = CreateReq(SUPER_USER, Path(path), {}, O_RDONLY, p644);
        auto createResult = co_await BatchedOp::create(store, txn, req);
        CO_ASSERT_OK(createResult);
      };
      CO_ASSERT_CONFLICT(createTask, createTask);
    }

    // concurrent create a different path is conflict because per directory chain allocation counter.
    // concurrent create on different path shouldn't conflict
    // for (int i = 0; i < 100; i++) {
    //   auto create1 = [&](auto &txn) -> CoTask<void> {
    //     auto req = CreateReq(SUPER_USER, Path(std::to_string(i) + ".1"), {}, O_RDONLY, p644);
    //     auto createResult = co_await BatchedOp::create(store, txn, req);
    //     CO_ASSERT_OK(createResult);
    //   };
    //   auto create2 = [&](auto &txn) -> CoTask<void> {
    //     auto req = CreateReq(SUPER_USER, Path(std::to_string(i) + ".2"), {}, O_RDONLY, p644);
    //     auto createResult = co_await BatchedOp::create(store, txn, req);
    //     CO_ASSERT_OK(createResult);
    //   };
    //   CO_ASSERT_NO_CONFLICT(create1, create2);
    // }
  }());
}

TYPED_TEST(TestCreate, FaultInjection) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = this->createMockCluster();
    auto &meta = cluster.meta().getOperator();

    auto result = co_await meta.mkdirs({SUPER_USER, "dirA/dirB/dirC", p755, true});
    CO_ASSERT_OK(result);
    std::vector<Path> parents =
        {"/", "/dirA", "/dirA/dirB", "/dirA/dirB/dirC", "/dirA/dirB/../", "/dirA/dirB/../dirB", "not_exists"};

    for (auto i = 0; i < 100; i++) {
      FAULT_INJECTION_SET(10, 3);  // 10%, 3 faults.
      auto parent = parents[folly::Random::rand32(parents.size())];
      auto path = parent;
      path.append(std::to_string(i));
      auto result = co_await meta.create({SUPER_USER, path, {}, O_RDONLY, p644});
      if (parent == "not_exists") {
        CO_ASSERT_ERROR(result, MetaCode::kNotFound);
      } else {
        CO_ASSERT_OK(result);
      }
    }
  }());
}

TYPED_TEST(TestCreate, OTrunc) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config cfg;
    cfg.mock_meta().set_check_file_hole(true);
    auto cluster = this->createMockCluster(cfg);
    auto &meta = cluster.meta().getOperator();

    for (size_t i = 0; i < 10; i++) {
      auto fname = fmt::format("truncate-inplace-{}", i);
      auto create = co_await meta.create({SUPER_USER, fname, {}, O_EXCL, p644});
      CO_ASSERT_OK(create);
      CO_ASSERT_OK(co_await meta.sync(
          {SUPER_USER, create->stat.id, true, std::nullopt, std::nullopt, false, VersionedLength{1_MB, 0}}));

      auto createAgain = co_await meta.create({SUPER_USER, fname, MetaTestHelper::randomSession(), O_RDWR, p644});
      CO_ASSERT_OK(createAgain);
      CO_ASSERT_FALSE(createAgain->needTruncate);

      auto session = MetaTestHelper::randomSession();
      auto open = co_await meta.create({SUPER_USER, fname, session, O_TRUNC | O_RDWR, p644});
      CO_ASSERT_OK(open);
      CO_ASSERT_EQ(open->stat.id, create->stat.id);
      CO_ASSERT_TRUE(open->needTruncate);
      CO_ASSERT_NE(open->stat.asFile().length, 0);
    }
  }());
}

TYPED_TEST(TestCreate, EventLog) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = this->createMockCluster();
    auto &meta = cluster.meta().getOperator();

    for (size_t i = 0; i < 10; i++) {
      FAULT_INJECTION_SET(10, 2);
      auto create = co_await meta.create({SUPER_USER, fmt::format("{}", i), {}, O_EXCL, p644});
      CO_ASSERT_OK(create);
    }

    for (size_t i = 0; i < 10; i++) {
      // create again, shouldn't have log.
      FAULT_INJECTION_SET(10, 2);
      auto create = co_await meta.create({SUPER_USER, fmt::format("{}", i), {}, O_RDONLY, p644});
      CO_ASSERT_OK(create);
    }

    // todo: how to verify log counts here?
  }());
}

TYPED_TEST(TestCreate, batch) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    config.set_num_meta(1);
    auto cluster = this->createMockCluster(config);
    auto &meta = cluster.meta().getOperator();
    auto &store = cluster.meta().getStore();
    auto &engine = *this->kvEngine();

    for (size_t i = 0; i < 10; i++) {
      auto dir1 = (co_await meta.mkdirs({SUPER_USER, fmt::format("{}.1", i), p755, false}))->stat.id;
      auto dir2 = (co_await meta.mkdirs({SUPER_USER, fmt::format("{}.2", i), p755, false}))->stat.id;
      std::vector<std::pair<CreateReq, Result<CreateRsp>>> reqs;
      auto cnts = folly::Random::rand32(200);
      for (auto i = 0u; i < cnts; i++) {
        auto path = folly::Random::rand32(10);
        auto user = folly::Random::oneIn(2) ? SUPER_USER : flat::UserInfo{Uid(1), Gid(1)};
        auto perm = folly::Random::rand32(0777);
        auto flags = folly::Random::rand32(O_RDWR + 1);
        for (auto flag : {O_CREAT, O_TRUNC, O_EXCL, O_DIRECTORY}) {
          if (folly::Random::oneIn(2)) {
            flags |= flag;
          }
        }
        FAULT_INJECTION_SET(5, 3);
        CreateReq req{user,
                      PathAt(dir1, folly::to<std::string>(path)),
                      flags != O_RDONLY ? MetaTestHelper::randomSession() : std::optional<SessionInfo>(),
                      OpenFlags(flags),
                      Permission(perm)};
        auto rsp = co_await meta.create(req);
        reqs.push_back({req, rsp});
      }

      std::vector<std::unique_ptr<BatchedOp::Waiter<CreateReq, CreateRsp>>> waiters;
      auto batch = std::make_unique<BatchedOp>(store, dir2);
      for (auto &[req, rsp] : reqs) {
        auto req1 = req;
        req1.path.parent = dir2;
        auto waiter = std::make_unique<BatchedOp::Waiter<CreateReq, CreateRsp>>(req1);
        batch->add(*waiter);
        waiters.emplace_back(std::move(waiter));
      }

      // Note: test can't pass with fault injection enabled, result may change if inject MaybeCommtted error.
      // FAULT_INJECTION_SET(5, 3);
      auto txn = engine.createReadWriteTransaction();
      auto driver = OperationDriver(*batch, Void{});
      CO_ASSERT_OK(co_await driver.run(std::move(txn), {}, false));

      for (auto i = 0u; i < reqs.size(); i++) {
        auto req = reqs[i].first;
        auto expected = reqs[i].second;
        auto result = waiters[i]->getResult();
        if (expected.hasError()) {
          CO_ASSERT_TRUE(result.hasError())
              << fmt::format("req {} expected {}, result {}", req, expected.error(), result.value());
          CO_ASSERT_EQ(result.error().code(), expected.error().code());
          CO_ASSERT_NE(result.error().code(), MetaCode::kFoundBug);
        } else {
          CO_ASSERT_FALSE(result.hasError())
              << fmt::format("req {} expected {}, result {}", req, expected.value(), result.error());
          CO_ASSERT_EQ(expected->stat.acl, result->stat.acl);
          CO_ASSERT_EQ(expected->needTruncate, result->needTruncate);
          CO_ASSERT_FALSE((expected->needTruncate && !req.flags.contains(O_TRUNC)));
        }
      }
    }
  }());
}

}  // namespace
}  // namespace hf3fs::meta::server
