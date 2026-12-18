#include <cstdlib>
#include <fcntl.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/GtestHelpers.h>
#include <folly/experimental/coro/Sleep.h>
#include <folly/experimental/coro/Task.h>
#include <functional>
#include <gtest/gtest-typed-test.h>
#include <gtest/gtest.h>
#include <optional>
#include <string>
#include <string_view>

#include "common/utils/Coroutine.h"
#include "common/utils/FaultInjection.h"
#include "fbs/core/user/User.h"
#include "fbs/meta/Common.h"
#include "fmt/core.h"
#include "gtest/gtest.h"
#include "meta/store/DirEntry.h"
#include "meta/store/Idempotent.h"
#include "meta/store/Inode.h"
#include "meta/store/MetaStore.h"
#include "meta/store/ops/BatchOperation.h"
#include "tests/GtestHelpers.h"
#include "tests/meta/MetaTestBase.h"

namespace hf3fs::meta::server {
namespace {

template <typename KV>
class TestRename : public MetaTestBase<KV> {};

using KVTypes = MetaKVTypes;
TYPED_TEST_SUITE(TestRename, KVTypes);

TYPED_TEST(TestRename, Basic) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = this->createMockCluster();
    auto &meta = cluster.meta().getOperator();

    FAULT_INJECTION_SET(10, 3);

    // create a, rename a -> b, stat a -> InodeId::root(), stat b -> Inode
    CO_ASSERT_OK(co_await meta.create({SUPER_USER, "a", {}, O_RDONLY, p644}));
    CO_ASSERT_OK(co_await this->warmCache(meta, "a"));
    CO_ASSERT_OK(co_await this->warmCache(meta, "b"));
    CO_ASSERT_OK(co_await meta.rename({SUPER_USER, "a", "b"}));
    auto a = co_await meta.stat({SUPER_USER, "a", AtFlags(AT_SYMLINK_FOLLOW)});
    CO_ASSERT_ERROR(a, MetaCode::kNotFound);
    auto b = co_await meta.stat({SUPER_USER, "b", AtFlags(AT_SYMLINK_FOLLOW)});
    CO_ASSERT_OK(b);

    // create file c, d, rename c -> d, c will replace d
    InodeId cId;
    auto c = co_await meta.create({SUPER_USER, "c", {}, O_RDONLY, p644});
    auto d = co_await meta.create({SUPER_USER, "d", {}, O_RDONLY, p644});
    CO_ASSERT_OK(c);
    CO_ASSERT_OK(d);
    cId = c->stat.id;
    CO_ASSERT_OK(co_await this->warmCache(meta, "c"));
    CO_ASSERT_OK(co_await this->warmCache(meta, "d"));

    // rename c -> d with RENAME_NOREPLACE
    {
      auto req = RenameReq(SUPER_USER, "c", "d");
      req.flags = RENAME_NOREPLACE;
      auto renameResult = co_await meta.rename(req);
      CO_ASSERT_ERROR(renameResult, MetaCode::kExists);
    }

    // check rename return inode
    auto renameResult = co_await meta.rename({SUPER_USER, "c", "d"});
    CO_ASSERT_OK(renameResult);
    CO_ASSERT_TRUE(renameResult->stat.has_value());
    CO_ASSERT_EQ(renameResult->stat->id, cId);
    auto statResult = co_await meta.stat({SUPER_USER, "d", AtFlags(AT_SYMLINK_FOLLOW)});
    CO_ASSERT_OK(statResult);
    CO_ASSERT_EQ(statResult->stat, renameResult->stat);

    auto c1 = co_await meta.stat({SUPER_USER, "c", AtFlags(AT_SYMLINK_FOLLOW)});
    CO_ASSERT_ERROR(c1, MetaCode::kNotFound);
    auto d1 = co_await meta.stat({SUPER_USER, "d", AtFlags(AT_SYMLINK_FOLLOW)});
    CO_ASSERT_OK(d1);
    CO_ASSERT_EQ(d1->stat.id, cId);

    // create directory e, f/g, rename e -> f, should return not empty
    auto f = co_await meta.mkdirs({SUPER_USER, "e", p755, false});
    auto g = co_await meta.mkdirs({SUPER_USER, "f/g", p755, true});
    CO_ASSERT_OK(f);
    CO_ASSERT_OK(g);

    CO_ASSERT_ERROR(co_await meta.rename({SUPER_USER, "e", "f"}), MetaCode::kNotEmpty);

    // remove f/g
    FAULT_INJECTION_SET(0, 0);
    CO_ASSERT_OK(co_await meta.remove({SUPER_USER, "f/g", AtFlags(), false}));

    // rename e -> f again
    FAULT_INJECTION_SET(10, 3);
    CO_ASSERT_OK(co_await meta.rename({SUPER_USER, "e", "f"}));
  }());
}

TYPED_TEST(TestRename, HardLink) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    config.mock_meta().gc().set_enable(true);
    config.mock_meta().gc().set_gc_directory_delay(0_s);
    config.mock_meta().gc().set_gc_file_delay(0_s);
    auto cluster = this->createMockCluster(config);
    auto &meta = cluster.meta().getOperator();

    FAULT_INJECTION_SET(10, 3);
    CO_ASSERT_OK(co_await meta.create({SUPER_USER, "a", {}, O_RDONLY, p644}));
    CO_ASSERT_OK(co_await meta.hardLink({SUPER_USER, "a", "b", AtFlags()}));
    auto stata = co_await meta.stat({SUPER_USER, "a", AtFlags(AT_SYMLINK_FOLLOW)});
    auto statb = co_await meta.stat({SUPER_USER, "b", AtFlags(AT_SYMLINK_FOLLOW)});
    CO_ASSERT_OK(stata);
    CO_ASSERT_OK(statb);
    CO_ASSERT_EQ(stata->stat.id, statb->stat.id);
    CO_ASSERT_EQ(stata->stat.nlink, 2);
    CO_ASSERT_EQ(statb->stat.nlink, 2);

    CO_ASSERT_OK(co_await meta.rename({SUPER_USER, "a", "b"}));
    auto stata2 = co_await meta.stat({SUPER_USER, "a", AtFlags(AT_SYMLINK_FOLLOW)});
    CO_ASSERT_OK(stata2);
    CO_ASSERT_EQ(stata2->stat, stata->stat);
    auto statb2 = co_await meta.stat({SUPER_USER, "b", AtFlags(AT_SYMLINK_FOLLOW)});
    CO_ASSERT_OK(statb2);
    CO_ASSERT_EQ(stata->stat.id, statb2->stat.id);
    CO_ASSERT_EQ(statb2->stat.nlink, 2);

    CO_ASSERT_OK(co_await meta.remove({SUPER_USER, "a", AtFlags(), true}));
    CO_ASSERT_OK(co_await meta.remove({SUPER_USER, "b", AtFlags(), true}));

    // disable fault injection, READ_ONLY_TRANSACTION used by following check doesn't retry
    FAULT_INJECTION_SET(0, 0);
    co_await folly::coro::sleep(2_s);
    CO_ASSERT_INODE_NOT_EXISTS(statb2->stat.id);
  }());
}

TYPED_TEST(TestRename, HardLinkExchange) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    config.mock_meta().gc().set_enable(true);
    config.mock_meta().gc().set_gc_directory_delay(0_s);
    config.mock_meta().gc().set_gc_file_delay(0_s);
    auto cluster = this->createMockCluster(config);
    auto &meta = cluster.meta().getOperator();

    FAULT_INJECTION_SET(10, 3);
    CO_ASSERT_OK(co_await meta.create({SUPER_USER, "a", {}, O_RDONLY, p644}));
    CO_ASSERT_OK(co_await meta.hardLink({SUPER_USER, "a", "b", AtFlags()}));
    auto stata = co_await meta.stat({SUPER_USER, "a", AtFlags(AT_SYMLINK_FOLLOW)});
    auto statb = co_await meta.stat({SUPER_USER, "b", AtFlags(AT_SYMLINK_FOLLOW)});
    CO_ASSERT_OK(stata);
    CO_ASSERT_OK(statb);
    CO_ASSERT_EQ(stata->stat.id, statb->stat.id);
    CO_ASSERT_EQ(stata->stat.nlink, 2);
    CO_ASSERT_EQ(statb->stat.nlink, 2);

    auto req = RenameReq(SUPER_USER, "a", "b");
    req.flags = RENAME_EXCHANGE;
    CO_ASSERT_OK(co_await meta.rename(req));

    stata = co_await meta.stat({SUPER_USER, "a", AtFlags(AT_SYMLINK_FOLLOW)});
    statb = co_await meta.stat({SUPER_USER, "b", AtFlags(AT_SYMLINK_FOLLOW)});
    CO_ASSERT_OK(stata);
    CO_ASSERT_OK(statb);
    CO_ASSERT_EQ(stata->stat.id, statb->stat.id);
    CO_ASSERT_EQ(stata->stat.nlink, 2);
    CO_ASSERT_EQ(statb->stat.nlink, 2);
  }());
}

TYPED_TEST(TestRename, Directory) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = this->createMockCluster();
    auto &meta = cluster.meta().getOperator();

    {
      CO_ASSERT_OK(co_await meta.mkdirs({SUPER_USER, "dir1", p777, false}));
      CO_ASSERT_OK(co_await meta.mkdirs({SUPER_USER, "dir2", p777, false}));
      auto stat1 = (co_await meta.stat({SUPER_USER, "dir1", AtFlags()}))->stat;
      CO_ASSERT_EQ(stat1.asDirectory().name, "dir1");
      CO_ASSERT_OK(co_await meta.rename({SUPER_USER, "dir1", "dir2"}));
      auto stat2 = (co_await meta.stat({SUPER_USER, "dir2", AtFlags()}))->stat;
      CO_ASSERT_EQ(stat2.asDirectory().name, "dir2");
      CO_ASSERT_EQ(stat2.id, stat1.id);
    }

    {
      CO_ASSERT_OK(co_await meta.mkdirs({SUPER_USER, "p1/a", p777, true}));
      CO_ASSERT_OK(co_await meta.mkdirs({SUPER_USER, "p2/b", p777, true}));
      auto p1 = (co_await meta.stat({SUPER_USER, "p1", AtFlags()}))->stat;
      auto p2 = (co_await meta.stat({SUPER_USER, "p2", AtFlags()}))->stat;
      auto origa = (co_await meta.stat({SUPER_USER, "p1/a", AtFlags()}))->stat;
      auto origb = (co_await meta.stat({SUPER_USER, "p2/b", AtFlags()}))->stat;

      auto req = RenameReq(SUPER_USER, "p1/a", "p2/b");
      req.flags = RENAME_EXCHANGE;
      CO_ASSERT_OK(co_await meta.rename(req));
      auto newa = (co_await meta.stat({SUPER_USER, "p1/a", AtFlags()}))->stat;
      auto newb = (co_await meta.stat({SUPER_USER, "p2/b", AtFlags()}))->stat;
      CO_ASSERT_EQ(origa.id, newb.id);
      CO_ASSERT_EQ(origb.id, newa.id);
      CO_ASSERT_EQ(newa.asDirectory().parent, p1.id);
      CO_ASSERT_EQ(newa.asDirectory().name, "a");
      CO_ASSERT_EQ(newb.asDirectory().parent, p2.id);
      CO_ASSERT_EQ(newb.asDirectory().name, "b");
    }

    {
      CO_ASSERT_OK(co_await meta.mkdirs({SUPER_USER, "dira/dirb/dirc", p777, true}));
      CO_ASSERT_OK(co_await meta.create({SUPER_USER, "dira/filed", {}, O_RDONLY, p644}));
      CO_ASSERT_OK(co_await meta.create({SUPER_USER, "dira/dirb/filee", {}, O_RDONLY, p644}));

      for (auto [src, dst] : std::vector<std::pair<std::string, std::string>>{{"dira", "dira/dirb"},
                                                                              {"dira", "dira/dirb/dirc"},
                                                                              {"dira/dirb", "dira"},
                                                                              {"dira/dirb/dirc", "dira"},
                                                                              {"dira", "dira/filed"},
                                                                              {"dira", "dira/dirb/filee"},
                                                                              {"dira/filed", "dira"},
                                                                              {"dira/dirb/filee", "dira"}}) {
        auto req = RenameReq(SUPER_USER, src, dst);
        req.flags = RENAME_EXCHANGE;
        CO_ASSERT_ERROR(co_await meta.rename(req), StatusCode::kInvalidArg);
      }
    }
  }());
}

// Exercise the RPC directly: Linux VFS checks must not hide server-side bugs.
TYPED_TEST(TestRename, Renameat2TypeMatrix) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = this->createMockCluster();
    auto &meta = cluster.meta().getOperator();
    // file, empty directory, nonempty directory, dangling symlink, absent.
    auto create = [&](const std::string &path, int type) -> CoTask<void> {
      if (type == 0) {
        CO_ASSERT_OK(co_await meta.create({SUPER_USER, path, {}, O_RDONLY, p644}));
      } else if (type == 1 || type == 2) {
        CO_ASSERT_OK(co_await meta.mkdirs({SUPER_USER, path, p777, false}));
        if (type == 2) {
          CO_ASSERT_OK(co_await meta.create({SUPER_USER, path + "/child", {}, O_RDONLY, p644}));
        }
      } else if (type == 3) {
        CO_ASSERT_OK(co_await meta.symlink({SUPER_USER, path, "missing-target"}));
      }
    };
    int index = 0;
    for (auto flags : {0, RENAME_NOREPLACE, RENAME_EXCHANGE}) {
      for (int srcType = 0; srcType < 4; ++srcType) {
        for (int dstType = 0; dstType < 5; ++dstType) {
          SCOPED_TRACE(fmt::format("flags={}, srcType={}, dstType={}", flags, srcType, dstType));
          auto base = "matrix-" + std::to_string(index++);
          CO_ASSERT_OK(co_await meta.mkdirs({SUPER_USER, base + "/p", p777, true}));
          CO_ASSERT_OK(co_await meta.mkdirs({SUPER_USER, base + "/q", p777, true}));
          auto src = base + "/p/src", dst = base + "/q/dst";
          co_await create(src, srcType);
          co_await create(dst, dstType);
          auto beforeSrc = co_await meta.stat({SUPER_USER, src, AtFlags()});
          auto beforeDst = co_await meta.stat({SUPER_USER, dst, AtFlags()});
          CO_ASSERT_OK(beforeSrc);
          bool srcDir = srcType == 1 || srcType == 2;
          bool dstDir = dstType == 1 || dstType == 2;
          auto expected = StatusCode::kOK;
          if (flags == RENAME_NOREPLACE && dstType != 4) {
            expected = MetaCode::kExists;
          } else if (flags == RENAME_EXCHANGE && dstType == 4) {
            expected = MetaCode::kNotFound;
          } else if (flags == 0 && dstType != 4) {
            if (!srcDir && dstDir)
              expected = MetaCode::kIsDirectory;
            else if (srcDir && !dstDir)
              expected = MetaCode::kNotDirectory;
            else if (dstType == 2)
              expected = MetaCode::kNotEmpty;
          }
          auto req = RenameReq(SUPER_USER, src, dst);
          req.flags = flags;
          auto result = co_await meta.rename(req);
          auto afterSrc = co_await meta.stat({SUPER_USER, src, AtFlags()});
          auto afterDst = co_await meta.stat({SUPER_USER, dst, AtFlags()});
          if (expected != StatusCode::kOK) {
            CO_ASSERT_ERROR(result, expected);
            CO_ASSERT_OK(afterSrc);
            CO_ASSERT_EQ(afterSrc->stat, beforeSrc->stat);
            if (dstType != 4) {
              CO_ASSERT_OK(beforeDst);
              CO_ASSERT_OK(afterDst);
              CO_ASSERT_EQ(afterDst->stat, beforeDst->stat);
            } else {
              CO_ASSERT_ERROR(afterDst, MetaCode::kNotFound);
            }
            continue;
          }
          CO_ASSERT_OK(result);
          CO_ASSERT_OK(afterDst);
          CO_ASSERT_EQ(afterDst->stat.id, beforeSrc->stat.id);
          CO_ASSERT_EQ(afterDst->stat.nlink, beforeSrc->stat.nlink);
          if (srcDir) {
            auto parent = co_await meta.stat({SUPER_USER, base + "/q", AtFlags()});
            CO_ASSERT_OK(parent);
            CO_ASSERT_EQ(afterDst->stat.asDirectory().parent, parent->stat.id);
            CO_ASSERT_EQ(afterDst->stat.asDirectory().name, "dst");
          }
          if (srcType == 2) CO_ASSERT_OK(co_await meta.stat({SUPER_USER, dst + "/child", AtFlags()}));
          if (srcType == 3) CO_ASSERT_EQ(afterDst->stat.asSymlink().target.string(), "missing-target");
          if (flags == RENAME_EXCHANGE) {
            CO_ASSERT_OK(beforeDst);
            CO_ASSERT_OK(afterSrc);
            CO_ASSERT_EQ(afterSrc->stat.id, beforeDst->stat.id);
            CO_ASSERT_EQ(afterSrc->stat.nlink, beforeDst->stat.nlink);
            if (dstDir) {
              auto parent = co_await meta.stat({SUPER_USER, base + "/p", AtFlags()});
              CO_ASSERT_OK(parent);
              CO_ASSERT_EQ(afterSrc->stat.asDirectory().parent, parent->stat.id);
              CO_ASSERT_EQ(afterSrc->stat.asDirectory().name, "src");
            }
            if (dstType == 2) CO_ASSERT_OK(co_await meta.stat({SUPER_USER, src + "/child", AtFlags()}));
            if (dstType == 3) CO_ASSERT_EQ(afterSrc->stat.asSymlink().target.string(), "missing-target");
            // A retransmission must not exchange the names back.
            CO_ASSERT_OK(co_await meta.rename(req));
            auto retryDst = co_await meta.stat({SUPER_USER, dst, AtFlags()});
            CO_ASSERT_OK(retryDst);
            CO_ASSERT_EQ(retryDst->stat.id, beforeSrc->stat.id);
          } else {
            CO_ASSERT_ERROR(afterSrc, MetaCode::kNotFound);
            CO_ASSERT_OK(co_await meta.rename(req));
          }
        }
      }
    }
  }());
}

TYPED_TEST(TestRename, Renameat2SameInode) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = this->createMockCluster();
    auto &meta = cluster.meta().getOperator();
    CO_ASSERT_OK(co_await meta.create({SUPER_USER, "file", {}, O_RDONLY, p644}));
    CO_ASSERT_OK(co_await meta.hardLink({SUPER_USER, "file", "alias", AtFlags()}));
    CO_ASSERT_OK(co_await meta.mkdirs({SUPER_USER, "dir", p777, false}));
    CO_ASSERT_OK(co_await meta.symlink({SUPER_USER, "link", "missing"}));
    CO_ASSERT_OK(co_await meta.hardLink({SUPER_USER, "link", "link-alias", AtFlags()}));
    for (auto flags : {0, RENAME_NOREPLACE, RENAME_EXCHANGE}) {
      for (auto [src, dst] : std::vector<std::pair<std::string, std::string>>{{"file", "file"},
                                                                              {"file", "alias"},
                                                                              {"dir", "dir"},
                                                                              {"link", "link"},
                                                                              {"link", "link-alias"}}) {
        auto before = co_await meta.stat({SUPER_USER, src, AtFlags()});
        CO_ASSERT_OK(before);
        auto req = RenameReq(SUPER_USER, src, dst);
        req.flags = flags;
        auto result = co_await meta.rename(req);
        if (flags == RENAME_NOREPLACE)
          CO_ASSERT_ERROR(result, MetaCode::kExists);
        else
          CO_ASSERT_OK(result);
        auto afterSrc = co_await meta.stat({SUPER_USER, src, AtFlags()});
        auto afterDst = co_await meta.stat({SUPER_USER, dst, AtFlags()});
        CO_ASSERT_OK(afterSrc);
        CO_ASSERT_OK(afterDst);
        CO_ASSERT_EQ(afterSrc->stat, before->stat);
        CO_ASSERT_EQ(afterDst->stat, before->stat);
      }
    }
  }());
}

TYPED_TEST(TestRename, Renameat2NoReplaceLoop) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = this->createMockCluster();
    auto &meta = cluster.meta().getOperator();
    CO_ASSERT_OK(co_await meta.mkdirs({SUPER_USER, "a/b", p777, true}));
    auto before = co_await meta.stat({SUPER_USER, "a", AtFlags()});
    CO_ASSERT_OK(before);
    for (auto dst : {"a/new", "a/b/new"}) {
      auto req = RenameReq(SUPER_USER, "a", dst);
      req.flags = RENAME_NOREPLACE;
      CO_ASSERT_ERROR(co_await meta.rename(req), StatusCode::kInvalidArg);
      auto after = co_await meta.stat({SUPER_USER, "a", AtFlags()});
      CO_ASSERT_OK(after);
      CO_ASSERT_EQ(after->stat, before->stat);
      CO_ASSERT_OK(co_await meta.stat({SUPER_USER, "a/b", AtFlags()}));
      CO_ASSERT_ERROR(co_await meta.stat({SUPER_USER, dst, AtFlags()}), MetaCode::kNotFound);
    }
  }());
}

TYPED_TEST(TestRename, Renameat2InvalidFlagsAndMissingSource) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = this->createMockCluster();
    auto &meta = cluster.meta().getOperator();
    CO_ASSERT_OK(co_await meta.create({SUPER_USER, "file", {}, O_RDONLY, p644}));
    for (auto flags : {RENAME_NOREPLACE | RENAME_EXCHANGE,
                       RENAME_WHITEOUT,
                       RENAME_WHITEOUT | RENAME_EXCHANGE,
                       RENAME_WHITEOUT | RENAME_NOREPLACE,
                       8,
                       65535}) {
      auto req = RenameReq(SUPER_USER, "file", "file");
      req.flags = flags;
      CO_ASSERT_ERROR(co_await meta.rename(req), StatusCode::kInvalidArg);
    }
    // The dedicated trash operation is a separate protocol mode, not a flag.
    for (auto flags : {RENAME_NOREPLACE, RENAME_EXCHANGE}) {
      auto req = RenameReq(SUPER_USER, "file", "trash-target", true);
      req.flags = flags;
      CO_ASSERT_ERROR(co_await meta.rename(req), StatusCode::kInvalidArg);
      CO_ASSERT_ERROR(co_await meta.stat({SUPER_USER, "trash-target", AtFlags()}), MetaCode::kNotFound);
    }
    for (auto flags : {0, RENAME_NOREPLACE, RENAME_EXCHANGE}) {
      auto req = RenameReq(SUPER_USER, "missing", "file");
      req.flags = flags;
      CO_ASSERT_ERROR(co_await meta.rename(req), MetaCode::kNotFound);
    }
    CO_ASSERT_OK(co_await meta.stat({SUPER_USER, "file", AtFlags()}));
  }());
}

TYPED_TEST(TestRename, Renameat2Conflict) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    config.set_num_meta(1);
    auto cluster = this->createMockCluster(config);
    auto &meta = cluster.meta().getOperator();
    auto &store = cluster.meta().getStore();
    auto rename = [&](std::string src, std::string dst, int flags) {
      return [&, src, dst, flags](IReadWriteTransaction &txn) -> CoTask<void> {
        auto req = RenameReq(SUPER_USER, src, dst);
        req.flags = flags;
        CO_ASSERT_OK(co_await store.rename(req)->run(txn));
      };
    };
    for (bool reverse : {false, true}) {
      auto base = reverse ? std::string("reverse/") : std::string("forward/");
      CO_ASSERT_OK(co_await meta.mkdirs({SUPER_USER, base + "a/c", p777, true}));
      CO_ASSERT_OK(co_await meta.mkdirs({SUPER_USER, base + "b/d", p777, true}));
      // Neither operation alone forms a loop, but committing both would.
      auto first = rename(base + "a", base + "b/d/e", RENAME_NOREPLACE);
      auto second = rename(base + "b", base + "a/c/e", RENAME_NOREPLACE);
      if (reverse) {
        CO_ASSERT_CONFLICT(second, first);
      } else {
        CO_ASSERT_CONFLICT(first, second);
      }

      for (auto name : {"file1", "file2", "file3"}) {
        CO_ASSERT_OK(co_await meta.create({SUPER_USER, base + name, {}, O_RDONLY, p644}));
      }
      auto noReplace1 = rename(base + "file1", base + "new", RENAME_NOREPLACE);
      auto noReplace2 = rename(base + "file2", base + "new", RENAME_NOREPLACE);
      if (reverse) {
        CO_ASSERT_CONFLICT(noReplace2, noReplace1);
      } else {
        CO_ASSERT_CONFLICT(noReplace1, noReplace2);
      }
      // A concurrently created destination must conflict with NOREPLACE too.
      auto noReplaceCreate = rename(base + "file3", base + "created", RENAME_NOREPLACE);
      auto parent = co_await meta.stat({SUPER_USER, base, AtFlags()});
      CO_ASSERT_OK(parent);
      auto create = [&](IReadWriteTransaction &txn) -> CoTask<void> {
        auto req = CreateReq(SUPER_USER, PathAt(parent->stat.id, "created"), {}, O_RDONLY, p644);
        CO_ASSERT_OK(co_await BatchedOp::create(store, txn, req));
      };
      if (reverse) {
        CO_ASSERT_CONFLICT(noReplaceCreate, create);
        CO_ASSERT_OK(co_await meta.create({SUPER_USER, base + "file3", {}, O_RDONLY, p644}));
      } else {
        CO_ASSERT_CONFLICT(create, noReplaceCreate);
      }
      // One source has moved; exchange the two remaining names concurrently.
      auto remaining = base + (reverse ? "file1" : "file2");
      auto exchange1 = rename(base + "new", remaining, RENAME_EXCHANGE);
      auto exchange2 = rename(remaining, base + "file3", RENAME_EXCHANGE);
      if (reverse) {
        CO_ASSERT_CONFLICT(exchange2, exchange1);
      } else {
        CO_ASSERT_CONFLICT(exchange1, exchange2);
      }
    }
  }());
}

TYPED_TEST(TestRename, Renameat2Permissions) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = this->createMockCluster();
    auto &meta = cluster.meta().getOperator();
    auto user = flat::UserInfo{Uid(1234), Gid(1234), String()};
    CO_ASSERT_OK(co_await meta.mkdirs({SUPER_USER, "writable", p777, false}));
    CO_ASSERT_OK(co_await meta.mkdirs({SUPER_USER, "readonly", p755, false}));
    CO_ASSERT_OK(co_await meta.mkdirs({SUPER_USER, "sticky", Permission(01777), false}));
    for (auto dir : {"writable", "readonly", "sticky"}) {
      CO_ASSERT_OK(co_await meta.create({SUPER_USER, std::string(dir) + "/file", {}, O_RDONLY, p644}));
    }
    for (auto flags : {0, RENAME_NOREPLACE, RENAME_EXCHANGE}) {
      for (auto dir : {"readonly", "sticky"}) {
        auto src = std::string(dir) + "/file";
        auto dst = flags == RENAME_EXCHANGE ? "writable/file" : "writable/new";
        auto req = RenameReq(user, src, dst);
        req.flags = flags;
        CO_ASSERT_ERROR(co_await meta.rename(req), MetaCode::kNoPermission);
        CO_ASSERT_OK(co_await meta.stat({SUPER_USER, src, AtFlags()}));
      }
      auto dst = flags == RENAME_EXCHANGE ? "readonly/file" : "readonly/new";
      auto req = RenameReq(user, "writable/file", dst);
      req.flags = flags;
      CO_ASSERT_ERROR(co_await meta.rename(req), MetaCode::kNoPermission);
      CO_ASSERT_OK(co_await meta.stat({SUPER_USER, "writable/file", AtFlags()}));
    }
    auto req = RenameReq(user, "writable/file", "sticky/file");
    req.flags = RENAME_EXCHANGE;
    CO_ASSERT_ERROR(co_await meta.rename(req), MetaCode::kNoPermission);
  }());
}

TYPED_TEST(TestRename, Renameat2Retry) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    auto cluster = this->createMockCluster(config);
    auto &meta = cluster.meta().getOperator();
    FAULT_INJECTION_SET(10, 3);
    for (bool idempotent : {false, true}) {
      config.mock_meta().set_idempotent_rename(idempotent);
      for (auto flags : {RENAME_NOREPLACE, RENAME_EXCHANGE}) {
        auto src = fmt::format("src-{}-{}", idempotent, flags);
        auto dst = fmt::format("dst-{}-{}", idempotent, flags);
        auto created = co_await meta.create({SUPER_USER, src, {}, O_RDONLY, p644});
        CO_ASSERT_OK(created);
        std::optional<InodeId> dstId;
        if (flags == RENAME_EXCHANGE) {
          auto target = co_await meta.create({SUPER_USER, dst, {}, O_RDONLY, p644});
          CO_ASSERT_OK(target);
          dstId = target->stat.id;
        }
        auto req = RenameReq(SUPER_USER, src, dst);
        req.flags = flags;
        for (int retry = 0; retry < 3; ++retry) {
          CO_ASSERT_OK(co_await meta.rename(req));
          auto result = co_await meta.stat({SUPER_USER, dst, AtFlags()});
          CO_ASSERT_OK(result);
          CO_ASSERT_EQ(result->stat.id, created->stat.id);
          auto source = co_await meta.stat({SUPER_USER, src, AtFlags()});
          if (dstId) {
            CO_ASSERT_OK(source);
            CO_ASSERT_EQ(source->stat.id, *dstId);
          } else {
            CO_ASSERT_ERROR(source, MetaCode::kNotFound);
          }
        }
      }
    }
  }());
}

TYPED_TEST(TestRename, ExchangeRetryAfterNamespaceChanges) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    auto cluster = this->createMockCluster(config);
    auto &meta = cluster.meta().getOperator();
    for (bool idempotent : {false, true}) {
      config.mock_meta().set_idempotent_rename(idempotent);
      for (int scenario = 0; scenario < 3; ++scenario) {
        auto base = fmt::format("replay-{}-{}", idempotent, scenario);
        CO_ASSERT_OK(co_await meta.mkdirs({SUPER_USER, base, p777, false}));
        for (auto name : {"a", "b", "c", "d"}) {
          CO_ASSERT_OK(co_await meta.create({SUPER_USER, base + "/" + name, {}, O_RDONLY, p644}));
        }
        auto req = RenameReq(SUPER_USER, base + "/a", base + "/b");
        req.flags = RENAME_EXCHANGE;
        auto first = co_await meta.rename(req);
        CO_ASSERT_OK(first);
        // The response is lost. Other requests mutate the names before retry.
        if (scenario == 0) {
          CO_ASSERT_OK(co_await meta.rename({SUPER_USER, base + "/c", base + "/b"}));
        } else if (scenario == 1) {
          CO_ASSERT_OK(co_await meta.rename({SUPER_USER, base + "/b", base + "/c"}));
        } else {
          CO_ASSERT_OK(co_await meta.rename({SUPER_USER, base + "/c", base + "/a"}));
          CO_ASSERT_OK(co_await meta.rename({SUPER_USER, base + "/d", base + "/b"}));
        }
        std::vector<std::optional<meta::Inode>> before;
        for (auto name : {"a", "b", "c", "d"}) {
          auto stat = co_await meta.stat({SUPER_USER, base + "/" + name, AtFlags()});
          if (stat.hasError()) {
            CO_ASSERT_ERROR(stat, MetaCode::kNotFound);
            before.emplace_back(std::nullopt);
          } else {
            before.emplace_back(stat->stat);
          }
        }
        for (int retry = 0; retry < 2; ++retry) {
          auto replay = co_await meta.rename(req);
          CO_ASSERT_OK(replay);
          CO_ASSERT_EQ(replay->stat, first->stat);
          int index = 0;
          for (auto name : {"a", "b", "c", "d"}) {
            const auto &expected = before[index++];
            auto stat = co_await meta.stat({SUPER_USER, base + "/" + name, AtFlags()});
            if (expected) {
              CO_ASSERT_OK(stat);
              CO_ASSERT_EQ(stat->stat, *expected);
            } else {
              CO_ASSERT_ERROR(stat, MetaCode::kNotFound);
            }
          }
        }
      }
    }
  }());
}

TYPED_TEST(TestRename, RenameIdempotentRecordPolicy) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    auto cluster = this->createMockCluster(config);
    auto &meta = cluster.meta().getOperator();
    for (bool idempotent : {false, true}) {
      config.mock_meta().set_idempotent_rename(idempotent);
      for (auto flags : {0, RENAME_NOREPLACE, RENAME_EXCHANGE}) {
        auto src = fmt::format("policy-src-{}-{}", idempotent, flags);
        auto dst = fmt::format("policy-dst-{}-{}", idempotent, flags);
        CO_ASSERT_OK(co_await meta.create({SUPER_USER, src, {}, O_RDONLY, p644}));
        if (flags == RENAME_EXCHANGE) {
          CO_ASSERT_OK(co_await meta.create({SUPER_USER, dst, {}, O_RDONLY, p644}));
        }
        auto req = RenameReq(SUPER_USER, src, dst);
        req.flags = flags;
        auto result = co_await meta.rename(req);
        CO_ASSERT_OK(result);
        // Verify the persisted record, not only the operation's policy helper.
        auto txn = this->kvEngine()->createReadWriteTransaction();
        auto record = co_await Idempotent::load<RenameRsp>(*txn, req.client.uuid, req.uuid, req);
        CO_ASSERT_OK(record);
        CO_ASSERT_EQ(record->has_value(), idempotent || flags == RENAME_EXCHANGE);
        if (record->has_value()) {
          CO_ASSERT_OK(record->value());
          CO_ASSERT_EQ(record->value()->stat, result->stat);
        }
      }
    }
  }());
}

TYPED_TEST(TestRename, ExchangeRequiresRequestIdentity) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    config.mock_meta().set_idempotent_rename(false);
    auto cluster = this->createMockCluster(config);
    auto &meta = cluster.meta().getOperator();
    auto a = co_await meta.create({SUPER_USER, "a", {}, O_RDONLY, p644});
    auto b = co_await meta.create({SUPER_USER, "b", {}, O_RDONLY, p644});
    CO_ASSERT_OK(a);
    CO_ASSERT_OK(b);
    for (bool missingClient : {false, true}) {
      auto req = RenameReq(SUPER_USER, "a", "b");
      req.flags = RENAME_EXCHANGE;
      if (missingClient)
        req.client.uuid = Uuid::zero();
      else
        req.uuid = Uuid::zero();
      CO_ASSERT_ERROR(co_await meta.rename(req), StatusCode::kInvalidArg);
      auto afterA = co_await meta.stat({SUPER_USER, "a", AtFlags()});
      auto afterB = co_await meta.stat({SUPER_USER, "b", AtFlags()});
      CO_ASSERT_OK(afterA);
      CO_ASSERT_OK(afterB);
      CO_ASSERT_EQ(afterA->stat.id, a->stat.id);
      CO_ASSERT_EQ(afterB->stat.id, b->stat.id);
    }
  }());
}

TYPED_TEST(TestRename, CAS) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = this->createMockCluster();
    auto &meta = cluster.meta().getOperator();

    auto cas = std::string(R"(__hf3fs_symlink_cas:{"expected": "target1", "dummy": 0})");

    CO_ASSERT_OK(co_await meta.symlink({SUPER_USER, "symlink", "target1"}));
    CO_ASSERT_OK(co_await meta.symlink({SUPER_USER, cas, "target2"}));
    CO_ASSERT_OK(co_await meta.rename({SUPER_USER, cas, "symlink"}));
    auto stat = co_await meta.stat({SUPER_USER, "symlink", AtFlags()});
    CO_ASSERT_OK(stat);
    CO_ASSERT_EQ(stat->stat.asSymlink().target.string(), "target2");

    CO_ASSERT_ERROR(co_await meta.rename({SUPER_USER, cas, "symlink"}), MetaCode::kNotFound);
    CO_ASSERT_OK(co_await meta.symlink({SUPER_USER, cas, "target2"}));
    CO_ASSERT_ERROR(co_await meta.rename({SUPER_USER, cas, "symlink"}), StatusCode::kInvalidArg);

    CO_ASSERT_OK(co_await meta.symlink({SUPER_USER, "__hf3fs_symlink_cas:invliad_args", "invalid-target"}));
    CO_ASSERT_ERROR(co_await meta.rename({SUPER_USER, "__hf3fs_symlink_cas:invliad_args", "symlink"}),
                    StatusCode::kInvalidArg);

    CO_ASSERT_OK(co_await meta.symlink({SUPER_USER, "__hf3fs_symlink_cas:{}", "invalid-target"}));
    CO_ASSERT_ERROR(co_await meta.rename({SUPER_USER, "__hf3fs_symlink_cas:{}", "symlink"}), StatusCode::kInvalidArg);

    cas = fmt::format(R"(__hf3fs_symlink_cas:{{"expected": {}, "dummy": 0}})", stat->stat.id.u64());
    CO_ASSERT_OK(co_await meta.symlink({SUPER_USER, cas, "target3"}));
    CO_ASSERT_OK(co_await meta.rename({SUPER_USER, cas, "symlink"}));
    CO_ASSERT_EQ((co_await meta.stat({SUPER_USER, "symlink", AtFlags()}))->stat.asSymlink().target.string(), "target3");

    CO_ASSERT_OK(co_await meta.symlink({SUPER_USER, cas, "target3"}));
    CO_ASSERT_ERROR(co_await meta.rename({SUPER_USER, cas, "symlink"}), StatusCode::kInvalidArg);
  }());
}

TYPED_TEST(TestRename, Trash) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    config.mock_meta().gc().set_enable(true);
    config.mock_meta().gc().set_gc_directory_delay(0_s);
    config.mock_meta().gc().set_gc_file_delay(0_s);
    auto cluster = this->createMockCluster(config);
    auto &meta = cluster.meta().getOperator();

    CO_ASSERT_OK(co_await meta.mkdirs({SUPER_USER, "dir", p777, true}));
    CO_ASSERT_OK(co_await meta.create({SUPER_USER, "dir/a", {}, O_RDONLY, p644}));
    CO_ASSERT_OK(co_await meta.create({SUPER_USER, "dir/b", {}, O_RDONLY, p644}));
    CO_ASSERT_OK(co_await meta.rename({SUPER_USER, "dir/a", "trash/trash_name", true}));
    CO_ASSERT_ERROR(co_await meta.rename({SUPER_USER, "dir/b", "trash/trash_name", true}), MetaCode::kExists);
  }());
}

TYPED_TEST(TestRename, TrashRequiresExplicitFlagForRoot) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    config.mock_meta().gc().set_enable(false);
    // Old configurations remain loadable, but cannot restore direct moves.
    CO_ASSERT_TRUE(config.mock_meta().atomicallyUpdate(std::string_view("allow_directly_move_to_trash = true"), true));
    CO_ASSERT_EQ(config.mock_meta().toString().find("allow_directly_move_to_trash"), std::string::npos);
    auto cluster = this->createMockCluster(config);
    auto &meta = cluster.meta().getOperator();
    CO_ASSERT_OK(co_await meta.mkdirs({SUPER_USER, "outside/subdir", p777, true}));
    CO_ASSERT_OK(co_await meta.mkdirs({SUPER_USER, "trash/root-policy/existing", p777, true}));

    for (auto flags : {0, RENAME_NOREPLACE}) {
      auto req = RenameReq(SUPER_USER, "outside", "trash/root-policy/moved");
      req.flags = flags;
      CO_ASSERT_ERROR(co_await meta.rename(req), MetaCode::kNoPermission);
    }
    auto exchange = RenameReq(SUPER_USER, "outside", "trash/root-policy/existing");
    exchange.flags = RENAME_EXCHANGE;
    CO_ASSERT_ERROR(co_await meta.rename(exchange), MetaCode::kNoPermission);
    std::swap(exchange.src, exchange.dest);
    exchange.uuid = Uuid::random();
    CO_ASSERT_ERROR(co_await meta.rename(exchange), MetaCode::kNoPermission);
    CO_ASSERT_OK(co_await meta.stat({SUPER_USER, "outside/subdir", AtFlags()}));

    CO_ASSERT_OK(co_await meta.rename({SUPER_USER, "outside", "trash/root-policy/moved", true}));
    CO_ASSERT_ERROR(co_await meta.stat({SUPER_USER, "outside", AtFlags()}), MetaCode::kNotFound);
    CO_ASSERT_OK(co_await meta.rename({SUPER_USER, "trash/root-policy/moved", "trash/root-policy/renamed"}));
    CO_ASSERT_OK(co_await meta.stat({SUPER_USER, "trash/root-policy/renamed/subdir", AtFlags()}));
    CO_ASSERT_OK(co_await meta.rename({SUPER_USER, "trash/root-policy/renamed", "restored"}));
    CO_ASSERT_OK(co_await meta.stat({SUPER_USER, "restored/subdir", AtFlags()}));
  }());
}

TYPED_TEST(TestRename, GC) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    config.mock_meta().gc().set_enable(true);
    config.mock_meta().gc().set_gc_directory_delay(0_s);
    config.mock_meta().gc().set_gc_file_delay(0_s);
    auto cluster = this->createMockCluster(config);
    auto &meta = cluster.meta().getOperator();

    // rename directory to trash, should be owner and rwx permission
    CO_ASSERT_OK(co_await meta.setAttr(SetAttrReq::setPermission(SUPER_USER, "trash", AtFlags(), {}, {}, p777)));
    auto ua = flat::UserInfo(flat::Uid(1), flat::Gid(1));
    auto ub = flat::UserInfo(flat::Uid(2), flat::Gid(2));
    CO_ASSERT_OK(co_await meta.mkdirs({SUPER_USER, "ua", p777, true}));
    CO_ASSERT_OK(co_await meta.mkdirs({ua, "ua/data-500", flat::Permission(0500), true}));
    CO_ASSERT_OK(co_await meta.mkdirs({ua, "ua/data-777", p777, true}));
    CO_ASSERT_OK(co_await meta.mkdirs({ua, "trash/ua", p777, true}));
    CO_ASSERT_ERROR(co_await meta.rename({ua, "ua/data-777", "trash/data-777"}), MetaCode::kNoPermission);
    auto noReplace = RenameReq(ua, "ua/data-777", "trash/data-777");
    noReplace.flags = RENAME_NOREPLACE;
    CO_ASSERT_ERROR(co_await meta.rename(noReplace), MetaCode::kNoPermission);
    CO_ASSERT_OK(co_await meta.rename({ua, "ua/data-777", "trash/data-777", true}));
    CO_ASSERT_ERROR(co_await meta.rename({ua, "ua/data-500", "trash/data-500", true}), MetaCode::kNoPermission);
    CO_ASSERT_OK(co_await meta.rename({ua, "trash/ua", "trash/ua-dest"}));

    CO_ASSERT_OK(co_await meta.mkdirs({ua, "ua/dir_has_root", p777, true}));
    CO_ASSERT_OK(co_await meta.mkdirs({SUPER_USER, "ua/dir_has_root/root", p700, true}));
    CO_ASSERT_ERROR(co_await meta.rename({ua, "ua/dir_has_root", "trash/dir_has_root", true}), MetaCode::kNoPermission);

    // rename directory to another directory which is under GC, should fail
    CO_ASSERT_OK(co_await meta.mkdirs({SUPER_USER, "dir1/subdir", p777, true}));
    CO_ASSERT_OK(co_await meta.mkdirs({SUPER_USER, "dir2", p777, false}));
    auto stat = (co_await meta.stat({SUPER_USER, "dir1", AtFlags()}))->stat;
    CO_ASSERT_OK(co_await meta.remove({SUPER_USER, "dir1", AtFlags(), true}));
    CO_ASSERT_ERROR(co_await meta.rename({SUPER_USER, "dir2", PathAt(stat.id, "dir")}), MetaCode::kNotFound);
    CO_ASSERT_ERROR(co_await meta.rename({SUPER_USER, "dir2", PathAt(InodeId::gcRoot(), "orphan")}),
                    MetaCode::kNoPermission);

    // rename replace a file, the file should be removed by GC.
    InodeId oldDstId;
    // create src and dst
    auto createSrc = co_await meta.create({SUPER_USER, "a", {}, O_RDONLY, p644});
    auto createDst = co_await meta.create({SUPER_USER, "b", {}, O_RDONLY, p644});
    CO_ASSERT_OK(createSrc);
    CO_ASSERT_OK(createDst);
    oldDstId = createDst->stat.id;

    // do rename to replace old dst
    CO_ASSERT_OK(co_await meta.rename({SUPER_USER, "a", "b"}));
    // wait GC tasks
    std::this_thread::sleep_for(std::chrono::seconds(1));
    // GC should remove old dst
    CO_ASSERT_INODE_NOT_EXISTS(oldDstId);
  }());
}

TYPED_TEST(TestRename, NonDirectoryRenameThroughDeletedAncestor) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    config.mock_meta().gc().set_enable(false);
    auto cluster = this->createMockCluster(config);
    auto &meta = cluster.meta().getOperator();
    auto deep = co_await meta.mkdirs({SUPER_USER, "old/tree/a/b", p755, true});
    CO_ASSERT_OK(deep);
    CO_ASSERT_OK(co_await meta.mkdirs({SUPER_USER, "live", p755, false}));
    for (auto path : {Path("old/tree/a/b"), Path("live")}) {
      CO_ASSERT_OK(co_await meta.create({SUPER_USER, path / "file", {}, O_RDONLY, p644}));
      CO_ASSERT_OK(co_await meta.symlink({SUPER_USER, path / "link", "target"}));
    }
    CO_ASSERT_OK(co_await meta.remove({SUPER_USER, "old/tree", AtFlags(), true}));
    for (bool removeOldParent : {false, true}) {
      if (removeOldParent) CO_ASSERT_OK(co_await meta.remove({SUPER_USER, "old", AtFlags(), false}));
      CO_ASSERT_ERROR(co_await meta.getRealPath({SUPER_USER, deep->stat.id, true}), MetaCode::kNotFound);
      for (auto name : {"file", "link"}) {
        auto original = co_await meta.stat({SUPER_USER, PathAt(deep->stat.id, name), AtFlags(AT_SYMLINK_NOFOLLOW)});
        CO_ASSERT_OK(original);
        for (auto flags : {0, RENAME_NOREPLACE, RENAME_EXCHANGE}) {
          SCOPED_TRACE(fmt::format("oldParentRemoved={}, name={}, flags={}", removeOldParent, name, flags));
          auto target = flags == RENAME_EXCHANGE ? name : "new-name";
          auto out = RenameReq(SUPER_USER, PathAt(deep->stat.id, name), Path("live") / target);
          out.flags = flags;
          CO_ASSERT_OK(co_await meta.rename(out));
          auto kept = co_await meta.stat({SUPER_USER, Path("live") / target, AtFlags(AT_SYMLINK_NOFOLLOW)});
          CO_ASSERT_OK(kept);
          CO_ASSERT_EQ(kept->stat.id, original->stat.id);
          auto in = RenameReq(SUPER_USER, Path("live") / target, PathAt(deep->stat.id, name));
          in.flags = flags;
          CO_ASSERT_OK(co_await meta.rename(in));
          auto returned = co_await meta.stat({SUPER_USER, PathAt(deep->stat.id, name), AtFlags(AT_SYMLINK_NOFOLLOW)});
          CO_ASSERT_OK(returned);
          CO_ASSERT_EQ(returned->stat.id, original->stat.id);
        }
      }
    }
  }());
}

TYPED_TEST(TestRename, DirectoryRenameThroughDeletedAncestor) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    config.mock_meta().gc().set_enable(false);
    auto cluster = this->createMockCluster(config);
    auto &meta = cluster.meta().getOperator();
    auto deep = co_await meta.mkdirs({SUPER_USER, "old/tree/a/b", p755, true});
    CO_ASSERT_OK(deep);
    CO_ASSERT_OK(co_await meta.mkdirs({SUPER_USER, "live", p755, false}));
    CO_ASSERT_OK(co_await meta.mkdirs({SUPER_USER, "incoming", p755, false}));
    for (auto name : {"ordinary", "noreplace", "exchange", "trash-source"}) {
      CO_ASSERT_OK(co_await meta.mkdirs({SUPER_USER, PathAt(deep->stat.id, name), p755, false}));
    }
    CO_ASSERT_OK(co_await meta.create({SUPER_USER, "live/file", {}, O_RDONLY, p644}));
    CO_ASSERT_OK(co_await meta.remove({SUPER_USER, "old/tree", AtFlags(), true}));
    for (bool removeOldParent : {false, true}) {
      if (removeOldParent) CO_ASSERT_OK(co_await meta.remove({SUPER_USER, "old", AtFlags(), false}));
      for (auto flags : {0, RENAME_NOREPLACE, RENAME_EXCHANGE}) {
        // Loop detection already loads every destination ancestor for directory moves.
        auto req =
            RenameReq(SUPER_USER, "incoming", PathAt(deep->stat.id, flags == RENAME_EXCHANGE ? "ordinary" : "new"));
        req.flags = flags;
        CO_ASSERT_ERROR(co_await meta.rename(req), MetaCode::kNotFound);
      }
    }
    // Existing trash source reads do not forbid moving a detached subtree out.
    {
      auto before = co_await meta.stat({SUPER_USER, PathAt(deep->stat.id, "trash-source"), AtFlags()});
      CO_ASSERT_OK(before);
      CO_ASSERT_OK(co_await meta.rename({SUPER_USER, PathAt(deep->stat.id, "trash-source"), "trash/rescue", true}));
      auto after = co_await meta.stat({SUPER_USER, "trash/rescue", AtFlags()});
      CO_ASSERT_OK(after);
      CO_ASSERT_EQ(after->stat.id, before->stat.id);
    }
    // Otherwise do not add source-ancestor reads just to block a move. GC must handle the move itself.
    auto ordinary = RenameReq(SUPER_USER, PathAt(deep->stat.id, "ordinary"), "live/ordinary");
    CO_ASSERT_OK(co_await meta.rename(ordinary));
    auto noReplace = RenameReq(SUPER_USER, PathAt(deep->stat.id, "noreplace"), "live/noreplace");
    noReplace.flags = RENAME_NOREPLACE;
    CO_ASSERT_OK(co_await meta.rename(noReplace));
    // A non-directory exchanged into the old tree does not require a loop check.
    auto exchange = RenameReq(SUPER_USER, PathAt(deep->stat.id, "exchange"), "live/file");
    exchange.flags = RENAME_EXCHANGE;
    CO_ASSERT_OK(co_await meta.rename(exchange));

    // An unexpected self-parent boundary is outside the live namespace, not an assertion failure.
    auto detached = co_await meta.mkdirs({SUPER_USER, "detached", p755, false});
    CO_ASSERT_OK(detached);
    READ_WRITE_TRANSACTION_OK({
      auto inode = co_await Inode::load(*txn, detached->stat.id);
      CO_ASSERT_OK(inode);
      CO_ASSERT_TRUE(inode->has_value());
      inode->value().asDirectory().parent = detached->stat.id;
      CO_ASSERT_OK(co_await inode->value().store(*txn));
    });
    CO_ASSERT_ERROR(co_await meta.rename({SUPER_USER, "incoming", PathAt(detached->stat.id, "new")}),
                    MetaCode::kNoPermission);
  }());
}

using TestRenameMem = TestRename<mem::MemKV>;

TEST_F(TestRenameMem, NonDirectoryRenameConflictSet) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    config.mock_meta().gc().set_enable(false);
    auto cluster = this->createMockCluster(config);
    auto &meta = cluster.meta().getOperator();
    auto &store = cluster.meta().getStore();
    auto srcParent = co_await meta.mkdirs({SUPER_USER, "src/a/b", p755, true});
    auto dstParent = co_await meta.mkdirs({SUPER_USER, "dst/a/b", p755, true});
    CO_ASSERT_OK(srcParent);
    CO_ASSERT_OK(dstParent);
    for (auto name : {"file", "link"}) {
      if (std::string_view(name) == "file") {
        CO_ASSERT_OK(co_await meta.create({SUPER_USER, PathAt(srcParent->stat.id, name), {}, O_RDONLY, p644}));
      } else {
        CO_ASSERT_OK(co_await meta.symlink({SUPER_USER, PathAt(srcParent->stat.id, name), "target"}));
      }
      auto src = co_await meta.stat({SUPER_USER, PathAt(srcParent->stat.id, name), AtFlags(AT_SYMLINK_NOFOLLOW)});
      CO_ASSERT_OK(src);
      for (auto flags : {0, RENAME_NOREPLACE}) {
        auto req = RenameReq(SUPER_USER, PathAt(srcParent->stat.id, name), PathAt(dstParent->stat.id, name));
        req.flags = flags;
        // Exact read-set matching excludes both grandparents and the root. PathAt avoids normal path traversal.
        CHECK_CONFLICT_SET([&](auto &txn) -> CoTask<void> { CO_ASSERT_OK(co_await store.rename(req)->run(txn)); },
                           (std::vector<String>{Inode::packKey(srcParent->stat.id),
                                                Inode::packKey(dstParent->stat.id),
                                                Inode::packKey(src->stat.id),
                                                DirEntry::packKey(srcParent->stat.id, name),
                                                DirEntry::packKey(dstParent->stat.id, name)}),
                           (std::vector<String>{DirEntry::packKey(srcParent->stat.id, name),
                                                DirEntry::packKey(dstParent->stat.id, name)}),
                           true);
      }
    }
  }());
}

TYPED_TEST(TestRename, ConflictSet) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = this->createMockCluster();
    auto &meta = cluster.meta().getOperator();
    auto &store = cluster.meta().getStore();

    for (int i = 0; i < 100; i++) {
      std::string src = std::to_string(i) + ".src";
      std::string dst = std::to_string(i) + ".dst";
      InodeId srcId;
      // create src first
      auto result = co_await meta.mkdirs({SUPER_USER, src, p755, false});
      CO_ASSERT_OK(result);
      srcId = result->stat.id;

      CHECK_CONFLICT_SET(
          [&](auto &txn) -> CoTask<void> {
            auto req = RenameReq(SUPER_USER, Path(src), Path(dst));
            auto removeResult = co_await store.rename(req)->run(txn);
            CO_ASSERT_OK(removeResult);
          },
          (std::vector<String>{
              MetaTestHelper::getDirEntryKey(InodeId::root(), src),  // src dirEntry
              MetaTestHelper::getDirEntryKey(InodeId::root(), dst),  // dst dirEntry
              MetaTestHelper::getInodeKey(InodeId::root()),          // dst parent Inode
              MetaTestHelper::getInodeKey(srcId),                    // src Inode
          }),
          (std::vector<String>{
              MetaTestHelper::getDirEntryKey(InodeId::root(), src),  // src dirEntry
              MetaTestHelper::getDirEntryKey(InodeId::root(), dst),  // dst dirEntry
              MetaTestHelper::getInodeKey(srcId),                    // src Inode
          }),
          false);
    }
  }());
}

TYPED_TEST(TestRename, Concurrent) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    config.set_num_meta(1);
    auto cluster = this->createMockCluster(config);
    auto &meta = cluster.meta().getOperator();
    auto &store = cluster.meta().getStore();

    auto rename = [&](Path src, Path dst) -> std::function<CoTask<void>(IReadWriteTransaction &)> {
      return [=, &store](auto &txn) -> CoTask<void> {  // rename src to dst
        auto req = RenameReq(SUPER_USER, Path(src), Path(dst));
        auto renameResult = co_await store.rename(req)->run(txn);
        CO_ASSERT_OK(renameResult);
      };
    };
    auto create =
        [&](InodeId parent, Path path, bool directory) -> std::function<CoTask<void>(IReadWriteTransaction &)> {
      EXPECT_FALSE(path.has_parent_path());
      return [=, &store](auto &txn) -> CoTask<void> {  // create or mkdir at dst
        if (directory) {
          auto req = MkdirsReq(SUPER_USER, PathAt(parent, path), p755, true);
          auto mkdirResult = co_await store.mkdirs(req)->run(txn);
          CO_ASSERT_OK(mkdirResult);
        } else {
          auto req = CreateReq(SUPER_USER, PathAt(parent, path), {}, O_RDONLY, p644);
          CO_ASSERT_OK(co_await BatchedOp::create(store, txn, req));
        }
      };
    };

    // rename src -> dst and concurrent create dst should conflict
    for (int i = 0; i < 100; i++) {
      std::string src = std::to_string(i) + ".src-1";
      std::string dst = std::to_string(i) + ".dst-1";
      // create src first
      CO_ASSERT_OK(co_await meta.create({SUPER_USER, src, {}, O_RDONLY, p644}));
      if (i % 2 == 0) {
        CO_ASSERT_CONFLICT(rename(src, dst), create(InodeId::root(), dst, i % 2 == 0));
      } else {
        CO_ASSERT_CONFLICT(create(InodeId::root(), dst, i % 2 == 0), rename(src, dst));
      }
    }

    // rename to same destination should conflict
    for (int i = 0; i < 100; i++) {
      std::string src1 = std::to_string(i) + ".src-2.1";
      std::string src2 = std::to_string(i) + ".src-2.2";
      std::string dst = std::to_string(i) + ".dst-2";
      for (auto path : {src1, src2}) {
        CO_ASSERT_OK(co_await meta.create({SUPER_USER, path, {}, O_RDONLY, p644}));
      }
      auto rename1 = rename(src1, dst);  // rename src1 to dst
      auto rename2 = rename(src2, dst);  // rename src2 to dst
      if (i % 2 == 0) {
        CO_ASSERT_CONFLICT(rename1, rename2);
      } else {
        CO_ASSERT_CONFLICT(rename2, rename1);
      }
    }

    // rename src to different dst should be conflict
    for (int i = 0; i < 100; i++) {
      std::string src = std::to_string(i) + ".src-3";
      std::string dst1 = std::to_string(i) + ".dst-3.1";
      std::string dst2 = std::to_string(i) + ".dst-3.2";
      // create src1, src2 first
      CO_ASSERT_OK(co_await meta.create({SUPER_USER, Path(src), {}, O_RDONLY, p644}));
      auto rename1 = rename(src, dst1);  // rename src to dst1
      auto rename2 = rename(src, dst2);  // rename src to dst2
      if (i % 2 == 0) {
        CO_ASSERT_CONFLICT(rename1, rename2);
      } else {
        CO_ASSERT_CONFLICT(rename2, rename1);
      }
    }

    // rename different srcs to different dsts shouldn't be conflict
    for (int i = 0; i < 100; i++) {
      std::string src1 = std::to_string(i) + ".src-4.1";
      std::string src2 = std::to_string(i) + ".src-4.2";
      std::string dst1 = std::to_string(i) + ".dst-4.1";
      std::string dst2 = std::to_string(i) + ".dst-4.2";
      for (auto path : {src1, src2}) {
        CO_ASSERT_OK(co_await meta.create({SUPER_USER, path, {}, O_RDONLY, p644}));
      }
      auto rename1 = rename(src1, dst1);  // rename src1 to dst1
      auto rename2 = rename(src2, dst2);  // rename src2 to dst2
      CO_ASSERT_NO_CONFLICT(rename1, rename2);
    }

    // rename replace a empty directory and create under directory should be conflict.
    for (int i = 0; i < 100; i++) {
      std::string src = std::to_string(i) + ".src-5";
      std::string dst = std::to_string(i) + ".dst-5";
      InodeId oldDstId;
      // create src and dst first
      auto result = co_await meta.mkdirs({SUPER_USER, src, p755, false});
      CO_ASSERT_OK(result);
      result = co_await meta.mkdirs({SUPER_USER, dst, p755, false});
      CO_ASSERT_OK(result);
      oldDstId = result->stat.id;
      if (i % 2 == 0) {
        CO_ASSERT_CONFLICT(rename(src, dst), create(oldDstId, "child", (i % 2 == 0)));
      } else {
        CO_ASSERT_CONFLICT(create(oldDstId, "child", (i % 2 == 0)), rename(src, dst));
      }
    }

    // mkdir /a /b/d, rename /a -> /b/d/e and rename /b/d -> /a/c should conflict
    // mkdir /a, /b/d/e
    CO_ASSERT_OK(co_await meta.mkdirs({SUPER_USER, "a", p755, true}));
    CO_ASSERT_OK(co_await meta.mkdirs({SUPER_USER, "b/d", p755, true}));
    if (folly::Random::oneIn(2)) {
      CO_ASSERT_CONFLICT(rename("/a", "/b/d/e"), rename("/b/d", "/a/c"));
    } else {
      CO_ASSERT_CONFLICT(rename("/b/d", "/a/c"), rename("/a", "/b/d/e"));
    }
  }());
}

}  // namespace
}  // namespace hf3fs::meta::server
