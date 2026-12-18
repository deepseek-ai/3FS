#include <chrono>
#include <fcntl.h>
#include <fmt/core.h>
#include <folly/Random.h>
#include <folly/executors/CPUThreadPoolExecutor.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/GtestHelpers.h>
#include <folly/experimental/coro/Invoke.h>
#include <folly/experimental/coro/Sleep.h>
#include <folly/futures/Future.h>
#include <folly/logging/xlog.h>
#include <gtest/gtest-param-test.h>
#include <map>
#include <string_view>
#include <vector>

#include "client/mgmtd/ICommonMgmtdClient.h"
#include "client/storage/StorageClient.h"
#include "common/utils/Coroutine.h"
#include "common/utils/Result.h"
#include "common/utils/UtcTime.h"
#include "fbs/core/user/User.h"
#include "fbs/meta/Common.h"
#include "fbs/meta/Schema.h"
#include "gtest/gtest.h"
#include "meta/components/GcManager.h"
#include "meta/components/SessionManager.h"
#include "meta/store/Inode.h"
#include "tests/GtestHelpers.h"
#include "tests/meta/MetaTestBase.h"

namespace hf3fs::meta::server {

TEST(TestGcDelayConfig, validation) {
  for (auto key : {"gc_file_delay_steps", "gc_directory_delay_steps"}) {
    SCOPED_TRACE(key);
    GcConfig config;
    ASSERT_TRUE(config.set_gc_file_delay_steps({}));
    ASSERT_TRUE(config.set_gc_directory_delay_steps({}));
    const auto valid = R"([{used_ratio = 0.0, delay = "12h"}, {used_ratio = 0.75, delay = "0s"}])";
    ASSERT_OK(config.update(toml::parse(fmt::format("{} = {}", key, valid)), true));
    for (
        const auto &invalid : {
            R"([{used_ratio = 0.1, delay = "1h"}])",
            R"([{used_ratio = 0.0, delay = "1h"}, {used_ratio = 0.0, delay = "0s"}])",
            R"([{used_ratio = 0.0, delay = "1h"}, {used_ratio = 1.1, delay = "0s"}])",
            R"([{used_ratio = 0.0, delay = "1h"}, {used_ratio = 0.8, delay = "2h"}])",
            R"([{used_ratio = 0.0, delay = "1h"}, {used_ratio = 0.8, delay = "0s"}, {used_ratio = 0.7, delay = "0s"}])",
            R"([{used_ratio = 0.0, delay = "1h"}, {used_ratio = nan, delay = "0s"}])",
            R"([{used_ratio = 0.0, delay = "-1s"}])",
        }) {
      EXPECT_FALSE(config.update(toml::parse(fmt::format("{} = {}", key, invalid)), true)) << invalid;
    }
    ASSERT_OK(config.update(toml::parse(fmt::format("{} = []", key)), true));
    EXPECT_TRUE(config.gc_file_delay_steps().empty());
    EXPECT_TRUE(config.gc_directory_delay_steps().empty());
  }
}

TEST(TestGcDelayConfig, SessionSafetyWindowRequiresRestart) {
  GcConfig config;
  // Admitted directory tasks rely on this window; hot updates must not enlarge it retroactively.
  for (std::string_view update : {"session_snapshot_max_age = '3min'", "session_check_grace = '1min'"}) {
    EXPECT_FALSE(config.atomicallyUpdate(update, true));
    EXPECT_EQ(config.session_snapshot_max_age(), 2_min);
    EXPECT_EQ(config.session_check_grace(), 30_s);
  }
  ASSERT_OK(config.atomicallyUpdate(std::string_view(R"(
    session_snapshot_max_age = '3min'
    session_check_grace = '1min'
  )"),
                                    false));
  EXPECT_EQ(config.session_snapshot_max_age(), 3_min);
  EXPECT_EQ(config.session_check_grace(), 1_min);
}

TEST(TestGcDelayConfig, FileBatchLimits) {
  GcConfig config;
  for (size_t size : {1ul, 128ul, 512ul, 1024ul}) {
    EXPECT_TRUE(config.set_gc_file_batch_size(size));
  }
  EXPECT_FALSE(config.set_gc_file_batch_size(0));
  EXPECT_FALSE(config.set_gc_file_batch_size(1025));
}

template <typename KV>
class TestGcManager : public MetaTestBase<KV> {
 protected:
  template <typename Handler>
  static auto runReadWrite(GcManager &manager, Handler handler) {
    return manager.runReadWrite(std::move(handler));
  }
};

using KVTypes = ::testing::Types<mem::MemKV, fdb::DB>;
TYPED_TEST_SUITE(TestGcManager, KVTypes);

TYPED_TEST(TestGcManager, deferredTransactionOwnsHandler) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    config.mock_meta().gc().set_enable(false);
    auto cluster = this->createMockCluster(config);
    auto &manager = cluster.meta().getGcManager();
    std::weak_ptr<int> lifetime;
    {
      auto value = std::make_shared<int>(42);
      lifetime = value;
      auto pending =
          this->runReadWrite(manager, [value = std::move(value)](IReadWriteTransaction &txn) -> CoTryTask<void> {
            co_return co_await txn.set("gc-handler-lifetime", fmt::to_string(*value));
          });
      // The temporary lambda and helper stack are gone; the deferred task must own its capture.
      CO_ASSERT_FALSE(lifetime.expired());
      CO_ASSERT_OK(co_await std::move(pending));
    }
    CO_ASSERT_TRUE(lifetime.expired());
    auto txn = this->kvEngine()->createReadonlyTransaction();
    auto stored = co_await txn->get("gc-handler-lifetime");
    CO_ASSERT_OK(stored);
    CO_ASSERT_TRUE(stored->has_value());
    CO_ASSERT_EQ(**stored, "42");
  }());
}

TYPED_TEST(TestGcManager, basic) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    config.mock_meta().gc().set_remove_chunks_batch_size(1);
    config.mock_meta().gc().set_gc_directory_delay(2_s);
    config.mock_meta().gc().set_gc_file_delay(4_s);
    config.mock_meta().gc().set_scan_batch(64);
    auto cluster = this->createMockCluster(config);
    auto &meta = cluster.meta().getOperator();
    auto &storage = cluster.meta().getStorageClient();
    auto mgmtd = cluster.mgmtdClient();
    auto layout = Layout::newEmpty(ChainTableId(1), 512 << 10, 4);

    std::vector<std::pair<InodeId, SessionInfo>> sessions;
    for (int i = 0; i < 10; i++) {
      auto session = MetaTestHelper::randomSession();
      auto result = co_await meta.create({SUPER_USER, std::to_string(i) + ".writing", session, O_RDWR, p644});
      CO_ASSERT_OK(result);
      co_await randomWrite(meta, storage, result->stat, folly::Random::rand64(100ULL << 30), 1ULL << 20);
      CO_ASSERT_OK(co_await meta.sync({SUPER_USER, result->stat.id, true, std::nullopt, std::nullopt}));
      sessions.push_back({result->stat.id, session});
    }

    for (int i = 0; i < 512; i++) {
      auto result = co_await meta.create({SUPER_USER, std::to_string(i) + ".file", std::nullopt, O_RDONLY, p644});
      CO_ASSERT_OK(result);
      co_await randomWrite(meta, storage, result->stat, folly::Random::rand64(100ULL << 30), 1ULL << 20);
      CO_ASSERT_OK(co_await meta.sync({SUPER_USER, result->stat.id, true, std::nullopt, std::nullopt}));
    }

    for (int i = 0; i < 10; i++) {
      auto result = co_await meta.create({SUPER_USER, std::to_string(i) + ".migration", std::nullopt, O_RDONLY, p644});
      CO_ASSERT_OK(result);
      co_await randomWrite(meta, storage, result->stat, folly::Random::rand64(100ULL << 30), 1ULL << 20);
      CO_ASSERT_OK(co_await meta.sync({SUPER_USER, result->stat.id, true, std::nullopt, std::nullopt}));
      CO_ASSERT_OK(co_await meta.startMigration({SUPER_USER, result->stat.id, layout}));
      CO_ASSERT_OK(co_await meta.completeMigration({SUPER_USER, result->stat.id}));
      co_await randomWrite(meta, storage, result->stat, folly::Random::rand64(100ULL << 30), 1ULL << 20);
    }

    GET_INODE_CNTS(numInodes);
    GET_DIRENTRY_CNTS(numDirentries);
    CO_ASSERT_SESSION_CNTS(10);

    auto query = co_await queryTotalChunks(storage, *mgmtd);
    CO_ASSERT_OK(query);
    CO_ASSERT_NE(*query, 0);

    auto begin = UtcClock::now();
    for (int i = 0; i < 10; i++) {
      CO_ASSERT_OK(co_await meta.remove({SUPER_USER, std::to_string(i) + ".writing", AtFlags(), false}));
    }
    for (int i = 0; i < 512; i++) {
      CO_ASSERT_OK(co_await meta.remove({SUPER_USER, std::to_string(i) + ".file", AtFlags(), false}));
    }
    for (int i = 0; i < 10; i++) {
      CO_ASSERT_OK(co_await meta.remove({SUPER_USER, std::to_string(i) + ".migration", AtFlags(), false}));
    }

    auto start = std::chrono::steady_clock::now();
    bool finish = false;
    while (!finish) {
      CO_ASSERT_LE(std::chrono::steady_clock::now() - start, std::chrono::seconds(60));
      co_await folly::coro::sleep(std::chrono::seconds(1));
      GET_INODE_CNTS(cnts);
      if (cnts == numInodes - 512 - 10) {
        finish = true;
      } else {
        if (cnts < numInodes) {
          CO_ASSERT_GE(UtcClock::now(), begin + 4_s);
        }
        fmt::print("{} inodes left\n", cnts);
      }
    }

    CO_ASSERT_INODE_CNTS(numInodes - 512 - 10);
    // GC tasks live in their own key space: the busy files waiting in retry batches hold no dirents.
    CO_ASSERT_DIRENTRY_CNTS(numDirentries - 512 - 10 - 10);

    for (auto [inode, session] : sessions) {
      CO_ASSERT_OK(co_await meta.close({SUPER_USER, inode, session, true, {}, {}}));
    }

    start = std::chrono::steady_clock::now();
    finish = false;
    while (!finish) {
      CO_ASSERT_LE(std::chrono::steady_clock::now() - start, std::chrono::seconds(60));
      co_await folly::coro::sleep(std::chrono::seconds(1));
      GET_INODE_CNTS(cnts);
      auto chunks = co_await queryTotalChunks(storage, *mgmtd);
      CO_ASSERT_OK(chunks);
      // Removing an inode only hands its layout to an execution task. Wait for storage work as
      // well; an idle execution shard can still be backing off when the last inode disappears.
      if (cnts == numInodes - 512 - 10 - 10 && *chunks == 0) {
        finish = true;
      } else {
        fmt::print("{} inodes left\n", cnts);
      }
    }

    CO_ASSERT_INODE_CNTS(numInodes - 512 - 10 - 10);
    CO_ASSERT_DIRENTRY_CNTS(numDirentries - 512 - 10 - 10);
    CO_ASSERT_SESSION_CNTS(0);

    auto queryAfterRemove = co_await queryTotalChunks(storage, *mgmtd);
    CO_ASSERT_OK(queryAfterRemove);
    CO_ASSERT_EQ(*queryAfterRemove, 0);

    co_return;
  }());
}

TYPED_TEST(TestGcManager, detachedDirOps) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    config.mock_meta().gc().set_enable(false);  // freeze the detached tree
    auto cluster = this->createMockCluster(config);
    auto &meta = cluster.meta().getOperator();

    CO_ASSERT_OK(co_await meta.mkdirs({SUPER_USER, "keep", p755, false}));
    auto dir = (co_await meta.mkdirs({SUPER_USER, "dir", p755, false}))->stat.id;
    CO_ASSERT_OK(co_await meta.create({SUPER_USER, PathAt(dir, "f"), {}, O_RDONLY, p644}));
    CO_ASSERT_OK(co_await meta.create({SUPER_USER, "keep/src", {}, O_RDONLY, p644}));

    CO_ASSERT_OK(co_await meta.remove({SUPER_USER, "dir", AtFlags(), true}));

    // the directory is detached (pending GC) but clients may still hold its inode id;
    // operations that would create or move references through it must fail
    CO_ASSERT_ERROR(co_await meta.hardLink({SUPER_USER, PathAt(dir, "f"), PathAt("keep/lnk"), AtFlags()}),
                    MetaCode::kNotFound);
    CO_ASSERT_ERROR(co_await meta.rename({SUPER_USER, PathAt(dir, "f"), PathAt("keep/moved")}), MetaCode::kNotFound);
    CO_ASSERT_ERROR(co_await meta.hardLink({SUPER_USER, PathAt("keep/src"), PathAt(dir, "lnk"), AtFlags()}),
                    MetaCode::kNotFound);
    CO_ASSERT_ERROR(co_await meta.rename({SUPER_USER, PathAt("keep/src"), PathAt(dir, "moved")}), MetaCode::kNotFound);
    // and so must anything that creates new entries or write sessions inside it
    CO_ASSERT_ERROR(co_await meta.mkdirs({SUPER_USER, PathAt(dir, "sub"), p755, false}), MetaCode::kNotFound);
    CO_ASSERT_ERROR(co_await meta.symlink({SUPER_USER, PathAt(dir, "sym"), "keep/src"}), MetaCode::kNotFound);
    CO_ASSERT_ERROR(co_await meta.create({SUPER_USER, PathAt(dir, "newf"), {}, O_RDONLY, p644}), MetaCode::kNotFound);
    auto session = MetaTestHelper::randomSession();
    CO_ASSERT_ERROR(co_await meta.open({SUPER_USER, PathAt(dir, "f"), session, O_RDWR}), MetaCode::kNotFound);
    // read access is untouched
    CO_ASSERT_OK(co_await meta.open({SUPER_USER, PathAt(dir, "f"), {}, O_RDONLY}));
    // the file inside the detached directory is untouched
    CO_ASSERT_OK(co_await meta.stat({SUPER_USER, PathAt(dir, "f"), AtFlags()}));
    co_return;
  }());
}

TYPED_TEST(TestGcManager, recursive) {
  MockCluster::Config config;
  config.mock_meta().gc().set_remove_chunks_batch_size(1);
  config.mock_meta().gc().set_gc_directory_delay(3_s);
  config.mock_meta().gc().set_gc_file_delay(3_s);
  config.mock_meta().gc().set_scan_batch(128);
  auto cluster = this->createMockCluster(config);
  auto &meta = cluster.meta().getOperator();
  folly::CPUThreadPoolExecutor exec(4);
  std::vector<folly::SemiFuture<Void>> tasks;

  InodeId dir, dir1, dir2, dir3, dir4;
  folly::coro::blockingWait([&]() -> CoTask<void> {
    dir = (co_await meta.mkdirs({SUPER_USER, "dir", p644, false}))->stat.id;
    dir1 = (co_await meta.mkdirs({SUPER_USER, "dir/dir1", p644, false}))->stat.id;
    dir2 = (co_await meta.mkdirs({SUPER_USER, "dir/dir2", p644, false}))->stat.id;
    dir3 = (co_await meta.mkdirs({SUPER_USER, "dir/dir3", p644, false}))->stat.id;
    dir4 = (co_await meta.mkdirs({SUPER_USER, "dir/dir4", p644, false}))->stat.id;
  }());

  auto worker = [&meta, dir, dir1, dir2, dir3, dir4](const size_t i) -> CoTask<void> {
    for (int j = 0; j < 64; j++) {
      auto fname = fmt::format("{}.{}", i, j);
      CO_ASSERT_OK(co_await meta.create({SUPER_USER, PathAt(dir, fname), {}, O_RDONLY | O_EXCL, p644}));
      CO_ASSERT_OK(co_await meta.create({SUPER_USER, PathAt(dir1, fname), {}, O_RDONLY | O_EXCL, p644}));
      CO_ASSERT_OK(co_await meta.create({SUPER_USER, PathAt(dir2, fname), {}, O_RDONLY | O_EXCL, p644}));
      CO_ASSERT_OK(co_await meta.create({SUPER_USER, PathAt(dir3, fname), {}, O_RDONLY | O_EXCL, p644}));
      CO_ASSERT_OK(co_await meta.create({SUPER_USER, PathAt(dir4, fname), {}, O_RDONLY | O_EXCL, p644}));
      CO_ASSERT_OK(co_await meta.hardLink({SUPER_USER, PathAt(dir, fname), PathAt(dir, fname + ".1"), AtFlags()}));
    }
    co_return;
  };
  for (size_t i = 0; i < 4; i++) {
    auto task = folly::coro::co_invoke(worker, i).scheduleOn(&exec).start();
    tasks.push_back(std::move(task));
  }

  for (auto &task : tasks) {
    task.wait();
  }

  folly::coro::blockingWait([&]() -> CoTask<void> {
    GET_INODE_CNTS(numInodes);
    GET_DIRENTRY_CNTS(numEntries);

    auto expectedInodes = numInodes - 5 - 4 * 5 * 64;
    auto expectedEntries = numEntries - 5 - 4 * 6 * 64;

    auto begin = UtcClock::now();
    CO_ASSERT_OK(co_await meta.remove({SUPER_USER, "dir", AtFlags(), true}));

    auto start = std::chrono::steady_clock::now();
    bool finish = false;
    while (!finish) {
      CO_ASSERT_LE(std::chrono::steady_clock::now() - start, std::chrono::seconds(120));
      co_await folly::coro::sleep(std::chrono::seconds(1));
      GET_INODE_CNTS(cnts);
      if (cnts < numInodes) {
        // Descendants are reclaimed in place after the root's directory delay, without another
        // per-file delay. Check the bound even if the whole tree completed between two polls.
        CO_ASSERT_GE(UtcClock::now(), begin + config.mock_meta().gc().gc_directory_delay());
      }
      if (cnts <= expectedInodes) {
        finish = true;
      } else {
        fmt::print("{} inodes left\n", cnts);
      }
    }

    CO_ASSERT_INODE_CNTS(expectedInodes);
    CO_ASSERT_DIRENTRY_CNTS(expectedEntries);
  }());
}

TYPED_TEST(TestGcManager, delayThreshold) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    config.mock_meta().gc().set_enable(true);
    config.mock_meta().gc().set_gc_file_delay(5_min);
    auto cluster = this->createMockCluster(config);
    auto &meta = cluster.meta().getOperator();
    auto &storage = cluster.meta().getStorageClient();

    // create file, write then delete
    auto session = MetaTestHelper::randomSession();
    auto result = co_await meta.create({SUPER_USER, "file", session, O_RDWR, p644});
    CO_ASSERT_OK(result);
    co_await randomWrite(meta, storage, result->stat, folly::Random::rand64(100ULL << 30), 1ULL << 20);
    CO_ASSERT_OK(co_await meta.close({SUPER_USER, result->stat.id, session, true, std::nullopt, std::nullopt}));
    CO_ASSERT_OK(co_await meta.remove({SUPER_USER, "file", AtFlags(), false}));

    co_await folly::coro::sleep(std::chrono::seconds(1));
    CO_ASSERT_OK(co_await meta.stat({SUPER_USER, result->stat.id, AtFlags()}));

    // only enable gc delay if free space > 95
    config.mock_meta().gc().set_gc_delay_free_space_threshold(95);
    // Policy refresh and GC run asynchronously. Wait for deletion with fresh
    // transactions; keep the deadline below gc_file_delay so the threshold matters.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (true) {
      bool exists = true;
      READ_ONLY_TRANSACTION({
        auto loaded = co_await Inode::snapshotLoad(*txn, result->stat.id);
        CO_ASSERT_OK(loaded);
        exists = loaded->has_value();
      });
      if (!exists) break;
      CO_ASSERT_LT(std::chrono::steady_clock::now(), deadline);
      co_await folly::coro::sleep(std::chrono::milliseconds(100));
    }
  }());
}

TYPED_TEST(TestGcManager, recurisvePerm) {
  MockCluster::Config config;
  config.mock_meta().set_recursive_remove_perm_check(0);
  config.mock_meta().gc().set_enable(true);

  auto ua = flat::UserInfo(flat::Uid(1), flat::Gid(1));
  auto ub = flat::UserInfo(flat::Uid(2), flat::Gid(2));

  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = this->createMockCluster(config);
    auto &meta = cluster.meta().getOperator();

    CO_ASSERT_OK(co_await meta.mkdirs({SUPER_USER, "share", p777, true}));
    CO_ASSERT_OK(co_await meta.mkdirs({ua, "share/ua", p777, true}));
    CO_ASSERT_OK(co_await meta.mkdirs({ub, "share/ua/ub", p777, true}));
    CO_ASSERT_OK(co_await meta.mkdirs({ub, "share/ua/ub/noperm-empty", p700, true}));
    CO_ASSERT_OK(co_await meta.mkdirs({ub, "share/ua/ub/noperm-notempty/subdir", p700, true}));
    CO_ASSERT_OK(co_await meta.mkdirs({ua, "share/ua/protected-directory", p755, true}));
    CO_ASSERT_OK(co_await meta.setAttr(
        SetAttrReq::setIFlags(SUPER_USER, "share/ua/protected-directory", IFlags(FS_IMMUTABLE_FL))));
    CO_ASSERT_OK(co_await meta.mkdirs({ua, "share/ua/normal-dir", p755, true}));
    CO_ASSERT_OK(co_await meta.create({ua, "share/ua/normal-dir/protected1", {}, 0, p644}));
    CO_ASSERT_OK(co_await meta.create({ua, "share/ua/normal-dir/protected2", {}, 0, p644}));
    CO_ASSERT_OK(co_await meta.setAttr(
        SetAttrReq::setIFlags(SUPER_USER, "share/ua/normal-dir/protected1", IFlags(FS_IMMUTABLE_FL))));
    CO_ASSERT_OK(co_await meta.setAttr(
        SetAttrReq::setIFlags(SUPER_USER, "share/ua/normal-dir/protected2", IFlags(FS_IMMUTABLE_FL))));
    CO_ASSERT_OK(co_await meta.mkdirs({ua, "share/ua/data1/noperm/subdir", p755, true}));
    CO_ASSERT_OK(co_await meta.mkdirs({ua, "share/ua/data2/noperm/subdir", p755, true}));
    CO_ASSERT_OK(co_await meta.setAttr(
        SetAttrReq::setPermission(SUPER_USER, "share/ua/data1/noperm", AtFlags(), {}, {}, flat::Permission(0))));
    CO_ASSERT_OK(co_await meta.setAttr(
        SetAttrReq::setPermission(SUPER_USER, "share/ua/data2/noperm", AtFlags(), {}, {}, flat::Permission(0))));

    std::map<InodeId, size_t> preserved;
    for (const auto &[path, children] : std::vector<std::pair<const char *, size_t>>{
             {"share/ua/ub/noperm-notempty", 1},
             {"share/ua/protected-directory", 0},
             {"share/ua/normal-dir/protected1", 0},
             {"share/ua/normal-dir/protected2", 0},
             {"share/ua/data1/noperm", 1},
             {"share/ua/data2/noperm", 1},
         }) {
      auto original = co_await meta.stat({SUPER_USER, path, AtFlags()});
      CO_ASSERT_OK(original);
      preserved.emplace(original->stat.id, children);
    }
    CO_ASSERT_OK(co_await meta.remove({ua, "share/ua", AtFlags(), true}));
    bool recovered = false;
    for (size_t attempt = 0; attempt < 100; ++attempt) {
      auto orphans = co_await meta.list({SUPER_USER, "trash/gc-orphans"});
      if (orphans && orphans->entries.size() == preserved.size()) {
        for (const auto &entry : orphans->entries) {
          auto original = preserved.find(entry.id);
          CO_ASSERT_NE(original, preserved.end());
          auto prefix = fmt::format("{}-", entry.id);
          CO_ASSERT_TRUE(entry.name.starts_with(prefix));
          CO_ASSERT_OK(Uuid::fromHexString(entry.name.substr(prefix.size())));
          CO_ASSERT_FALSE(entry.isSymlink());
          if (entry.isDirectory()) {
            auto children = co_await meta.list({SUPER_USER, PathAt(entry.id)});
            CO_ASSERT_OK(children);
            CO_ASSERT_EQ(children->entries.size(), original->second);
          }
        }
        recovered = true;
        break;
      }
      co_await folly::coro::sleep(100_ms);
    }
    CO_ASSERT_TRUE(recovered);
  }());
}

}  // namespace hf3fs::meta::server
