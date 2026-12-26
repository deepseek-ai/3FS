#include <array>
#include <fcntl.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/Task.h>
#include <gtest/gtest.h>
#include <optional>
#include <string>

#include "common/kv/ITransaction.h"
#include "common/utils/Coroutine.h"
#include "common/utils/FaultInjection.h"
#include "common/utils/Result.h"
#include "common/utils/StatusCode.h"
#include "meta/store/Inode.h"
#include "meta/store/MetaStore.h"
#include "tests/meta/MetaTestBase.h"
#include "tests/meta/MonitorSamples.h"

namespace hf3fs::meta::server {
namespace {

template <typename KV>
class TestStat : public MetaTestBase<KV> {};

using KVTypes = MetaKVTypes;
TYPED_TEST_SUITE(TestStat, KVTypes);

TYPED_TEST(TestStat, Basic) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = this->createMockCluster();
    auto &meta = cluster.meta().getOperator();

    // create a
    CO_ASSERT_OK(co_await meta.mkdirs({SUPER_USER, "a/b/c", p755, true}));

    auto result = co_await meta.stat({SUPER_USER, "a", AtFlags(AT_SYMLINK_NOFOLLOW)});
    CO_ASSERT_OK(result);
    auto a = result->stat;
    CO_ASSERT_ERROR(co_await meta.stat({SUPER_USER, "b", AtFlags(AT_SYMLINK_NOFOLLOW)}), MetaCode::kNotFound);
    CO_ASSERT_OK(co_await meta.stat({SUPER_USER, PathAt(a.id, "b"), AtFlags(AT_SYMLINK_NOFOLLOW)}));

    result = co_await meta.stat({SUPER_USER, a.id, AtFlags(AT_SYMLINK_NOFOLLOW)});
    CO_ASSERT_OK(result);
    CO_ASSERT_EQ(result->stat, std::optional(a));

    // create file
    auto cresult = co_await meta.create({SUPER_USER, "file", {}, O_RDONLY, p755});
    CO_ASSERT_OK(cresult);
    auto file = cresult->stat;

    CO_ASSERT_ERROR(co_await meta.stat({SUPER_USER, PathAt(file.id, "."), AtFlags(AT_SYMLINK_NOFOLLOW)}),
                    MetaCode::kNotDirectory);

    result = co_await meta.stat({SUPER_USER, file.id, AtFlags(AT_SYMLINK_NOFOLLOW)});
    CO_ASSERT_OK(result);
    CO_ASSERT_EQ(result->stat, std::optional(file));
    CO_ASSERT_OK(co_await this->warmCache(meta, file.id));
  }());
}

TYPED_TEST(TestStat, FollowSymlink) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = this->createMockCluster();
    auto &meta = cluster.meta().getOperator();

    // create a/b/c
    CO_ASSERT_OK(co_await meta.mkdirs({SUPER_USER, "a/b/c", p755, true}));
    // symlink a/d -> a/b
    CO_ASSERT_OK(co_await meta.symlink({SUPER_USER, "a/d", "/a/b"}));
    // a/d is symlink but not the last symlink
    CO_ASSERT_OK(co_await meta.stat({SUPER_USER, "a/d/c", AtFlags(AT_SYMLINK_NOFOLLOW)}));
  }());
}

TYPED_TEST(TestStat, UncachedStatAlwaysChecksParentAndIntermediatePermissions) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    auto cluster = this->createMockCluster(config);
    auto &meta = cluster.meta().getOperator();
    auto parent = co_await meta.mkdirs({SUPER_USER, "private", p700, false});
    CO_ASSERT_OK(parent);
    CO_ASSERT_OK(co_await meta.create({SUPER_USER, "private/file", {}, O_RDONLY, p644}));
    CO_ASSERT_OK(co_await meta.symlink({SUPER_USER, "link", "private/file"}));
    config.mock_meta().meta_cache().set_enable_read(false);
    const flat::UserInfo other{Uid(1234), Gid(1234), String()};
    const std::vector<PathAt> paths{PathAt(parent->stat.id, "file"),
                                    PathAt(parent->stat.id, "."),
                                    PathAt(InodeId::root(), "private/file")};
    for (bool checkParent : {false, true, false}) {
      config.mock_meta().set_stat_check_parent(checkParent);
      for (auto flags : {AtFlags(AT_SYMLINK_NOFOLLOW), AtFlags(AT_SYMLINK_FOLLOW)}) {
        for (const auto &path : paths)
          CO_ASSERT_ERROR(co_await meta.stat({other, path, flags}), MetaCode::kNoPermission);
        auto batch = co_await meta.batchStatByPath({other, paths, flags});
        CO_ASSERT_OK(batch);
        CO_ASSERT_EQ(batch->inodes.size(), paths.size());
        for (const auto &result : batch->inodes) CO_ASSERT_ERROR(result, MetaCode::kNoPermission);
      }
      CO_ASSERT_ERROR(co_await meta.stat({other, "link", AtFlags(AT_SYMLINK_FOLLOW)}), MetaCode::kNoPermission);
    }
  }());
}

TYPED_TEST(TestStat, FaultInjection) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = this->createMockCluster();
    auto &meta = cluster.meta().getOperator();

    std::vector<std::string> paths;
    for (auto i = 0; i < 10; i++) {
      std::string path = std::to_string(i);
      auto result = co_await meta.create({SUPER_USER, path, {}, O_RDONLY, p644});
      CO_ASSERT_OK(result);
      paths.push_back(path);
    }

    paths.push_back("not_exists");
    for (auto i = 0; i < 100; i++) {
      FAULT_INJECTION_SET(10, 3);  // 10%, 3 faults
      auto path = paths[folly::Random::rand32(paths.size())];
      auto result = co_await meta.stat({SUPER_USER, path, AtFlags(AT_SYMLINK_FOLLOW)});
      if (path == "not_exists") {
        CO_ASSERT_ERROR(result, MetaCode::kNotFound);
      } else {
        CO_ASSERT_OK(result);
      }
    }
  }());
}

using TestRealCacheStatPaths = MetaTestBase<RealCacheFDB>;

TEST_F(TestRealCacheStatPaths, PathExpressionsMatchUncachedResolution) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    auto cluster = createMockCluster(config);
    auto &meta = cluster.meta().getOperator();
    auto directory = co_await meta.mkdirs({SUPER_USER, "dir/sub", p755, true});
    CO_ASSERT_OK(directory);
    auto file = co_await meta.create({SUPER_USER, "file", {}, O_RDONLY, p644});
    CO_ASSERT_OK(file);
    CO_ASSERT_OK(co_await meta.symlink({SUPER_USER, "link", "dir"}));
    CO_ASSERT_OK(co_await meta.symlink({SUPER_USER, "dangling", "missing"}));
    CO_ASSERT_OK(co_await meta.create({SUPER_USER, PathAt(directory->stat.id, "child"), {}, O_RDONLY, p644}));
    CO_ASSERT_OK(co_await meta.create({SUPER_USER, ".hidden", {}, O_RDONLY, p644}));
    CO_ASSERT_OK(co_await meta.create({SUPER_USER, "..name", {}, O_RDONLY, p644}));

    // Requests answered by the cache report hit or client in meta_server.op_total.
    auto collectCached = [] {
      const CollectedSamples samples;
      return samples.sum("meta_server.op_total", "hit") + samples.sum("meta_server.op_total", "client");
    };

    // Include invalid/non-directory starting inodes: absolute paths must keep
    // the resolver's semantics rather than inspect the supplied parent first.
    const std::array parents{InodeId::root(), directory->stat.id, file->stat.id, InodeId(UINT64_MAX)};
    const std::array paths{"/",         "//",   "///",   "//host",     "//host/",       "/file",  "//file",
                           "/dir//sub", "",     ".",     "..",         "./file",        "dir/..", "dir/sub",
                           "dir//sub",  "dir/", "file/", "file/child", "missing/child", "link/",  "link/sub",
                           "dangling/"};
    for (auto parent : parents) {
      for (const char *path : paths) {
        for (int flag : {0, AT_SYMLINK_NOFOLLOW, AT_SYMLINK_FOLLOW}) {
          SCOPED_TRACE(fmt::format("parent={}, path={}, flags={}", parent, path, flag));
          const StatReq request{SUPER_USER, PathAt(parent, Path(path)), AtFlags(flag)};
          config.mock_meta().meta_cache().set_enable_read(false);
          auto expected = co_await meta.stat(request);
          config.mock_meta().meta_cache().set_enable_read(true);
          collectCached();
          auto actual = co_await meta.stat(request);
          CO_ASSERT_EQ(actual.hasError(), expected.hasError());
          if (expected) {
            EXPECT_EQ(actual->stat, expected->stat);
          } else {
            EXPECT_EQ(actual.error().code(), expected.error().code());
          }
          // Equality alone could miss an accidental special-name fast path
          // (notably "//host"). Require ordinary resolution for every row.
          EXPECT_EQ(collectCached(), 0);
        }
      }
    }

    // FUSE's common forms must still hit the real RDMA cache, including a
    // negative lookup and a symlink queried without following its target.
    CO_ASSERT_OK(co_await warmCache(meta, file->stat.id));
    CO_ASSERT_OK(co_await warmCache(meta, PathAt(InodeId::root(), "file")));
    CO_ASSERT_OK(co_await warmCache(meta, PathAt(InodeId::root(), "missing")));
    CO_ASSERT_OK(co_await warmCache(meta, PathAt(InodeId::root(), "link")));
    CO_ASSERT_OK(co_await warmCache(meta, PathAt(directory->stat.id, "child")));
    CO_ASSERT_OK(co_await warmCache(meta, PathAt(InodeId::root(), ".hidden")));
    CO_ASSERT_OK(co_await warmCache(meta, PathAt(InodeId::root(), "..name")));
    // AT_EMPTY_PATH is the explicit inode-addressing exception for an empty string.
    CollectedSamples{};
    auto byEmpty = co_await meta.stat({SUPER_USER, PathAt(file->stat.id, Path("")), AtFlags(AT_EMPTY_PATH)});
    CO_ASSERT_OK(byEmpty);
    EXPECT_EQ(byEmpty->stat, file->stat);
    EXPECT_EQ(CollectedSamples().sumInstance("meta_server.op_total", "stat_getattr"), 1);
  }());
}

}  // namespace
TYPED_TEST(TestStat, DotDotChecksRealParentPermission) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = this->createMockCluster();
    auto &meta = cluster.meta().getOperator();
    auto parent = co_await meta.mkdirs({SUPER_USER, "private", p700, false});
    CO_ASSERT_OK(parent);
    auto child = co_await meta.mkdirs({SUPER_USER, "private/open", p755, false});
    CO_ASSERT_OK(child);
    CO_ASSERT_OK(co_await meta.create({SUPER_USER, "private/file", {}, O_RDONLY, p644}));

    // a user holding the child's inode id must not get into its parent through ".."
    const flat::UserInfo other{Uid(1234), Gid(1234), String()};
    CO_ASSERT_ERROR(co_await meta.stat({other, PathAt(child->stat.id, "../file"), AtFlags()}), MetaCode::kNoPermission);
    // and the failed walk must not leave a wrong ACL cached for the parent
    CO_ASSERT_ERROR(co_await meta.stat({other, PathAt(parent->stat.id, "file"), AtFlags()}), MetaCode::kNoPermission);
  }());
}

}  // namespace hf3fs::meta::server
