#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/GtestHelpers.h>
#include <folly/logging/xlog.h>
#include <gtest/gtest.h>
#include <set>
#include <string>
#include <vector>

#include "client/meta/MetaClientImpl.h"
#include "client/meta/RecursiveDirectoryIterator.h"
#include "client/storage/StorageClient.h"
#include "client/storage/StorageClientInMem.h"
#include "common/app/ClientId.h"
#include "common/app/NodeId.h"
#include "common/kv/mem/MemKVEngine.h"
#include "common/utils/CPUExecutorGroup.h"
#include "common/utils/Coroutine.h"
#include "common/utils/Result.h"
#include "fbs/core/user/User.h"
#include "fbs/mgmtd/ChainRef.h"
#include "fbs/mgmtd/MgmtdTypes.h"
#include "meta/service/MetaOperator.h"
#include "meta/service/MetaSerdeService.h"
#include "tests/FakeMgmtdClient.h"
#include "tests/GtestHelpers.h"
#include "tests/meta/UntrackedTestTransaction.h"

namespace hf3fs::meta::client::tests {
namespace {

using flat::ChainTableId;
using flat::ChainTableVersion;
using flat::Gid;
using flat::Uid;
using flat::UserInfo;
using meta::Permission;

const UserInfo rootUser{Uid{0}, Gid{0}};
const Permission p777{0777};
const Permission p644{0644};

const std::vector<std::tuple<ChainTableId, size_t, size_t>> kChainTables = {
    std::tuple<ChainTableId, size_t, size_t>(ChainTableId(1), 128, 1),
    std::tuple<ChainTableId, size_t, size_t>(ChainTableId(2), 512, 2),
    std::tuple<ChainTableId, size_t, size_t>(ChainTableId(3), 0, 1),
};

class TestRecursiveDirectoryIteratorResume : public ::testing::Test {
 public:
  TestRecursiveDirectoryIteratorResume() {
    metaConfig_.set_dynamic_stripe(true);
    metaConfig_.set_dynamic_stripe_initial(1);
    metaConfig_.set_dynamic_stripe_initial_file_size(0_B);
    metaConfig_.set_dynamic_stripe_growth(2);
    metaConfig_.set_test_random_layout_version(true);
    // Force real server-side pagination: the list limit hint is aligned up to
    // this page size (see DirEntryList::alignLimit), so iterators with
    // bufferSize=1 produce two-entry pages instead of a single 32-entry page.
    metaConfig_.meta_cache().set_list_page_size(2);
    metaClientConfig_.set_dynamic_stripe(true);
    init();
  }

 protected:
  struct IterResult {
    bool ok = true;
    std::string stage;
    std::string error;
    std::vector<std::string> entries;
    std::vector<std::string> files;
  };

  void init(int replicas = 3, bool dynStripe = true) {
    ASSERT_TRUE(metaConfig_.root_access().set_enable(std::vector<std::string>{}));
    mgmtdClient_ = hf3fs::tests::FakeMgmtdClient::create(kChainTables, replicas, 5);
    storageClientConfig_.set_implementation_type(storage::client::StorageClient::ImplementationType::InMem);
    storageClient_ =
        storage::client::StorageClient::create(ClientId::random(), storageClientConfig_, *mgmtdClient_, {});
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

  ~TestRecursiveDirectoryIteratorResume() override {
    metaOperator_->beforeStop();
    metaOperator_->afterStop();
  }

  // Collect the full traversal after seek(cursor). Unlike `while (auto item =
  // co_await iter.next())`, this distinguishes MetaCode::kIterEnd from real
  // errors and reports which stage failed.
  CoTask<IterResult> collect(const Path &base, const Path &cursor, uint32_t buf = 1) {
    IterResult out;
    RecursiveDirectoryIterator iter(*metaClient_, rootUser, base, buf);
    auto openRes = co_await iter.open();
    if (!openRes) {
      out.ok = false;
      out.stage = "open";
      out.error = openRes.error().describe();
      co_return out;
    }
    auto seekRes = co_await iter.seek(cursor);
    if (!seekRes) {
      out.ok = false;
      out.stage = "seek";
      out.error = seekRes.error().describe();
      co_return out;
    }
    while (true) {
      auto nextRes = co_await iter.next();
      if (!nextRes) {
        if (nextRes.error().code() != MetaCode::kIterEnd) {
          out.ok = false;
          out.stage = "next";
          out.error = nextRes.error().describe();
        }
        co_return out;
      }
      out.entries.push_back(nextRes->path.string());
      if (nextRes->entry.isFile()) {
        out.files.push_back(nextRes->path.string());
      }
    }
  }

  static void expectUnique(const std::vector<std::string> &entries) {
    std::set<std::string> unique(entries.begin(), entries.end());
    EXPECT_EQ(unique.size(), entries.size()) << "duplicate entries";
  }

  meta::server::Config metaConfig_;
  storage::client::StorageClient::Config storageClientConfig_;
  MetaClientImpl::Config metaClientConfig_;

  CPUExecutorGroup exec_{2, "TestIterResume"};
  std::shared_ptr<kv::IKVEngine> kvEngine_;
  std::unique_ptr<meta::server::MetaOperator> metaOperator_;
  std::unique_ptr<MetaClientImpl> metaClient_;
  std::shared_ptr<hf3fs::tests::FakeMgmtdClient> mgmtdClient_;
  std::shared_ptr<storage::client::StorageClient> storageClient_;
};

TEST_F(TestRecursiveDirectoryIteratorResume, SeekNestedPathResume) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    // resume_case/A/{01,02}, resume_case/Z/99
    CO_AWAIT_ASSERT_OK(metaClient_->mkdirs(rootUser, InodeId::root(), Path("resume_case/A"), p777, true));
    CO_AWAIT_ASSERT_OK(metaClient_->mkdirs(rootUser, InodeId::root(), Path("resume_case/Z"), p777, true));
    CO_AWAIT_ASSERT_OK(
        metaClient_->create(rootUser, InodeId::root(), Path("resume_case/A/01"), std::nullopt, p644, O_EXCL));
    CO_AWAIT_ASSERT_OK(
        metaClient_->create(rootUser, InodeId::root(), Path("resume_case/A/02"), std::nullopt, p644, O_EXCL));
    CO_AWAIT_ASSERT_OK(
        metaClient_->create(rootUser, InodeId::root(), Path("resume_case/Z/99"), std::nullopt, p644, O_EXCL));

    auto result = co_await collect("resume_case", "A/01", 1);
    CO_ASSERT_TRUE(result.ok) << result.stage << ": " << result.error;
    CO_ASSERT_EQ(result.entries, (std::vector<std::string>{"A/02", "Z", "Z/99"}));
    CO_ASSERT_EQ(result.files, (std::vector<std::string>{"A/02", "Z/99"}));
    expectUnique(result.entries);
  }());
}

TEST_F(TestRecursiveDirectoryIteratorResume, SeekCrossesServerPagesInBothDirectories) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    // p/A/{01..05} crosses pages inside A; p/{A,B,C,D,E} crosses pages in the
    // parent directory (page size forced to 2 by the fixture).
    CO_AWAIT_ASSERT_OK(metaClient_->mkdirs(rootUser, InodeId::root(), Path("p/A"), p777, true));
    for (auto name : {"p/A/01", "p/A/02", "p/A/03", "p/A/04", "p/A/05", "p/B", "p/C", "p/D", "p/E"}) {
      CO_AWAIT_ASSERT_OK(metaClient_->create(rootUser, InodeId::root(), Path(name), std::nullopt, p644, O_EXCL));
    }

    // Precondition: verify a single list RPC really returns a two-entry page
    // with more=true for both directories, so seek() below crosses pages.
    auto pStat = co_await metaClient_->stat(rootUser, InodeId::root(), Path("p"), false);
    CO_ASSERT_OK(pStat);
    auto pPage = co_await metaClient_->list(rootUser, pStat->id, std::nullopt, "", 1, true);
    CO_ASSERT_OK(pPage);
    CO_ASSERT_EQ(pPage->entries.size(), size_t(2));
    CO_ASSERT_TRUE(pPage->more);

    auto aStat = co_await metaClient_->stat(rootUser, pStat->id, Path("A"), false);
    CO_ASSERT_OK(aStat);
    auto aPage = co_await metaClient_->list(rootUser, aStat->id, std::nullopt, "02", 1, true);
    CO_ASSERT_OK(aPage);
    CO_ASSERT_EQ(aPage->entries.size(), size_t(2));
    CO_ASSERT_TRUE(aPage->more);

    auto r1 = co_await collect("p", "A/02", 1);
    CO_ASSERT_TRUE(r1.ok) << r1.stage << ": " << r1.error;
    CO_ASSERT_EQ(r1.entries, (std::vector<std::string>{"A/03", "A/04", "A/05", "B", "C", "D", "E"}));
    CO_ASSERT_EQ(r1.files, (std::vector<std::string>{"A/03", "A/04", "A/05", "B", "C", "D", "E"}));
    expectUnique(r1.entries);

    // Directory cursor: skip the directory entry itself, start at its contents.
    auto r2 = co_await collect("p", "A", 1);
    CO_ASSERT_TRUE(r2.ok) << r2.stage << ": " << r2.error;
    CO_ASSERT_EQ(r2.entries, (std::vector<std::string>{"A/01", "A/02", "A/03", "A/04", "A/05", "B", "C", "D", "E"}));

    // Missing cursor inside a paginated directory.
    auto r3 = co_await collect("p", "A/99", 1);
    CO_ASSERT_TRUE(r3.ok) << r3.stage << ": " << r3.error;
    CO_ASSERT_EQ(r3.entries, (std::vector<std::string>{"B", "C", "D", "E"}));

    // Missing top-level cursor.
    auto r4 = co_await collect("p", "ZZ", 1);
    CO_ASSERT_TRUE(r4.ok) << r4.stage << ": " << r4.error;
    CO_ASSERT_TRUE(r4.entries.empty());
  }());
}

TEST_F(TestRecursiveDirectoryIteratorResume, ReSeekAfterExhaustionAndEmptyTree) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    CO_AWAIT_ASSERT_OK(metaClient_->mkdirs(rootUser, InodeId::root(), Path("q/empty"), p777, true));
    CO_AWAIT_ASSERT_OK(metaClient_->mkdirs(rootUser, InodeId::root(), Path("q/only/sub"), p777, true));
    CO_AWAIT_ASSERT_OK(
        metaClient_->create(rootUser, InodeId::root(), Path("q/only/sub/f"), std::nullopt, p644, O_EXCL));

    RecursiveDirectoryIterator iter(*metaClient_, rootUser, Path("q"), 1);
    CO_AWAIT_ASSERT_OK(iter.open());
    std::vector<std::string> firstAll;
    std::vector<std::string> firstFiles;
    while (true) {
      auto nextRes = co_await iter.next();
      if (!nextRes) {
        CO_ASSERT_EQ(nextRes.error().code(), MetaCode::kIterEnd);
        break;
      }
      firstAll.push_back(nextRes->path.string());
      if (nextRes->entry.isFile()) firstFiles.push_back(nextRes->path.string());
    }
    CO_ASSERT_EQ(firstAll, (std::vector<std::string>{"empty", "only", "only/sub", "only/sub/f"}));
    CO_ASSERT_EQ(firstFiles, (std::vector<std::string>{"only/sub/f"}));

    // Re-seek after the generator is exhausted: from "only/sub" (a directory
    // cursor) its contents come first.
    CO_AWAIT_ASSERT_OK(iter.seek("only/sub"));
    std::vector<std::string> secondAll;
    std::vector<std::string> secondFiles;
    while (true) {
      auto nextRes = co_await iter.next();
      if (!nextRes) {
        CO_ASSERT_EQ(nextRes.error().code(), MetaCode::kIterEnd);
        break;
      }
      secondAll.push_back(nextRes->path.string());
      if (nextRes->entry.isFile()) secondFiles.push_back(nextRes->path.string());
    }
    CO_ASSERT_EQ(secondAll, (std::vector<std::string>{"only/sub/f"}));
    CO_ASSERT_EQ(secondFiles, (std::vector<std::string>{"only/sub/f"}));

    // Resuming at the empty directory skips it and continues with its siblings.
    auto r = co_await collect("q", "empty", 1);
    CO_ASSERT_TRUE(r.ok) << r.stage << ": " << r.error;
    CO_ASSERT_EQ(r.entries, (std::vector<std::string>{"only", "only/sub", "only/sub/f"}));
  }());
}

TEST_F(TestRecursiveDirectoryIteratorResume, ExistingSeekContractStillPasses) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    // Mirror TestMetaClient::prepareEnv().
    CO_AWAIT_ASSERT_OK(metaClient_->mkdirs(rootUser, InodeId::root(), Path("a/b/c"), p777, true));
    CO_AWAIT_ASSERT_OK(metaClient_->create(rootUser, InodeId::root(), Path("a/b/d"), std::nullopt, p644, O_EXCL));
    CO_AWAIT_ASSERT_OK(metaClient_->create(rootUser, InodeId::root(), Path("a/b/c/d"), std::nullopt, p644, O_EXCL));
    CO_AWAIT_ASSERT_OK(metaClient_->symlink(rootUser, InodeId::root(), Path("a/d"), Path("/a/b/c")));
    CO_AWAIT_ASSERT_OK(metaClient_->symlink(rootUser, InodeId::root(), Path("a/d/e"), Path("../b/d")));
    CO_AWAIT_ASSERT_OK(metaClient_->symlink(rootUser, InodeId::root(), Path("a/d/f"), Path("../../b/d")));
    CO_AWAIT_ASSERT_OK(metaClient_->symlink(rootUser, InodeId::root(), Path("e"), Path("a/d")));
    CO_AWAIT_ASSERT_OK(metaClient_->mkdirs(rootUser, InodeId::root(), Path("e/g"), p777, false));

    // Existing RecursiveDirectoryIterator_dfs assertion, with strict iter end.
    {
      RecursiveDirectoryIterator iter(*metaClient_, rootUser, "");
      // dfs() returns the raw AsyncGenerator (no error channel), so the loop
      // stops when the generator returns empty.
      auto result = iter.dfs(InodeId::root(), "a/b");
      while (auto entry = co_await result.next()) {
        CO_ASSERT_GE(entry->path.string(), "a/b");
      }
    }

    // Existing RecursiveDirectoryIterator_seek assertions, with strict iter end.
    {
      RecursiveDirectoryIterator iter(*metaClient_, rootUser, "a");
      CO_AWAIT_ASSERT_OK(iter.open());

      CO_AWAIT_ASSERT_OK(iter.seek("d/e"));
      while (true) {
        auto nextRes = co_await iter.next();
        if (!nextRes) {
          CO_ASSERT_EQ(nextRes.error().code(), MetaCode::kIterEnd);
          break;
        }
        CO_ASSERT_EQ(nextRes->path.begin()->string(), "d");
        CO_ASSERT_GE(nextRes->path.string(), "d/e");
      }

      CO_AWAIT_ASSERT_OK(iter.seek("b/x"));
      while (true) {
        auto nextRes = co_await iter.next();
        if (!nextRes) {
          CO_ASSERT_EQ(nextRes.error().code(), MetaCode::kIterEnd);
          break;
        }
        CO_ASSERT_EQ(nextRes->path.begin()->string(), "d");
      }

      CO_AWAIT_ASSERT_OK(iter.seek("d/x"));
      while (true) {
        auto nextRes = co_await iter.next();
        if (!nextRes) {
          CO_ASSERT_EQ(nextRes.error().code(), MetaCode::kIterEnd);
          break;
        }
        CO_FAIL() << "unexpected entry: " << nextRes->path;
      }
    }
  }());
}

TEST_F(TestRecursiveDirectoryIteratorResume, CopyTaskBatchResumeLoopFindsAllFiles) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    // Mirrors CopyTask::run()'s discovery loop (CopyTask.cc:238-300) with
    // concurrency=1: open once, seek(lastFilePath) before every batch, take one
    // matching file per batch, then continue from the last matched file.
    CO_AWAIT_ASSERT_OK(metaClient_->mkdirs(rootUser, InodeId::root(), Path("m/A"), p777, true));
    CO_AWAIT_ASSERT_OK(metaClient_->mkdirs(rootUser, InodeId::root(), Path("m/Z"), p777, true));
    for (auto name : {"m/A/01", "m/A/02", "m/Z/99"}) {
      CO_AWAIT_ASSERT_OK(metaClient_->create(rootUser, InodeId::root(), Path(name), std::nullopt, p644, O_EXCL));
    }

    RecursiveDirectoryIterator dirIter(*metaClient_, rootUser, Path("m"));
    CO_AWAIT_ASSERT_OK(dirIter.open());

    constexpr size_t concurrency = 1;
    std::string lastFilePath;
    std::vector<std::string> found;
    while (true) {
      CO_AWAIT_ASSERT_OK(dirIter.seek(Path(lastFilePath)));
      size_t inBatch = 0;
      Result<DirEntryInode> last = makeError(MetaCode::kIterEnd);
      while (inBatch < concurrency) {
        last = co_await dirIter.next();
        if (!last) break;
        if (last->entry.isFile()) {
          lastFilePath = last->path.string();
          found.push_back(lastFilePath);
          inBatch++;
        }
      }
      if (!last && last.error().code() != MetaCode::kIterEnd) {
        CO_FAIL() << "iterate failed: " << last.error().describe();
      }
      if (inBatch == 0) {
        CO_ASSERT_EQ(last.error().code(), MetaCode::kIterEnd);
        break;
      }
    }

    CO_ASSERT_EQ(found, (std::vector<std::string>{"A/01", "A/02", "Z/99"}));
    CO_ASSERT_EQ(lastFilePath, "Z/99");
    expectUnique(found);
  }());
}

}  // namespace
}  // namespace hf3fs::meta::client::tests
