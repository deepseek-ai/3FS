#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <folly/File.h>
#include <folly/ScopeGuard.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/Sleep.h>
#include <fstream>
#include <gtest/gtest.h>
#include <map>
#include <mutex>
#include <set>
#include <sstream>

#include "client/cli/admin/AdminEnv.h"
#include "client/cli/admin/SetLayout.h"
#include "client/cli/common/Dispatcher.h"
#include "client/meta/MetaClientImpl.h"
#include "stubs/MetaService/MockMetaServiceStub.h"
#include "tests/FakeMgmtdClient.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::client::cli::tests {
namespace {
using namespace hf3fs::meta;

struct Tree {
  std::map<InodeId, Inode> inodes;
  std::map<InodeId, std::vector<DirEntry>> entries;
  std::map<InodeId, status_code_t> statErrors, setErrors, listErrors;
  std::vector<InodeId> updated;
  std::vector<InodeId> setRequests;
  std::vector<std::pair<InodeId, String>> listed;
  size_t pageSize = 2;
  uint64_t generatedChildren = 0;
  std::atomic<uint64_t> generatedUpdated{0};
  std::atomic<uint64_t> listedDuringSlowUpdate{0};
  std::function<void(uint64_t)> onGeneratedUpdate;
  std::atomic<size_t> active{0}, maxActive{0}, activeLists{0}, maxActiveLists{0};
  std::mutex mutex;
  bool delay = false;
  InodeId slowList{0};
  InodeId slowUpdate{0};
  uint64_t slowFirstUpdates = 0;
  bool failGeneratedUpdates = false;
  std::atomic<uint32_t> updatingSlow{0};
  std::atomic<bool> progressedDuringSlowUpdate{false};
  std::atomic<bool> listingSlow{false};
  std::atomic<bool> progressedDuringSlowList{false};
  InodeId progressInode{0};

  void add(uint64_t id, uint64_t parent, String name, InodeType type = InodeType::Directory) {
    Inode inode(InodeId(id), InodeData{Directory{}});
    inode.asDirectory().layout = Layout::newEmpty(flat::ChainTableId(1), 4096 * id, 8);
    if (type == InodeType::File) inode.type = File{inode.asDirectory().layout};
    if (type == InodeType::Symlink) inode.type = Symlink{"/tree"};
    inodes.emplace(inode.id, inode);
    entries.try_emplace(inode.id);
    if (parent != 0) {
      DirEntryData data;
      data.id = inode.id;
      data.type = type;
      if (type == InodeType::Directory) data.dirAcl = Acl{};
      entries[InodeId(parent)].emplace_back(InodeId(parent), std::move(name), std::move(data));
      std::sort(entries[InodeId(parent)].begin(), entries[InodeId(parent)].end(), [](const auto &a, const auto &b) {
        return a.name < b.name;
      });
    }
  }

  CoTask<void> enter(bool list = false) {
    {
      std::lock_guard lock(mutex);
      maxActive = std::max(maxActive.load(), ++active);
      if (list) maxActiveLists = std::max(maxActiveLists.load(), ++activeLists);
    }
    if (delay) co_await folly::coro::sleep(std::chrono::milliseconds(1));
  }
  void leave(bool list = false) {
    --active;
    if (list) --activeLists;
  }
};

class LayoutService : public DummyMetaServiceStub {
 public:
  explicit LayoutService(Tree &tree)
      : tree_(tree) {}

  CoTryTask<StatRsp> stat(const StatReq &req) override {
    co_await tree_.enter();
    SCOPE_EXIT { tree_.leave(); };
    auto id = req.path.path ? InodeId(1) : req.path.parent;
    if (tree_.statErrors.count(id)) co_return makeError(tree_.statErrors.at(id));
    if (tree_.generatedChildren) {
      Inode inode(id, InodeData{Directory{}});
      inode.asDirectory().layout = Layout::newEmpty(flat::ChainTableId(1), 4096, 8);
      co_return StatRsp(std::move(inode));
    }
    co_return StatRsp(tree_.inodes.at(id));
  }

  CoTryTask<SetAttrRsp> setAttr(const SetAttrReq &req) override {
    co_await tree_.enter();
    SCOPE_EXIT { tree_.leave(); };
    EXPECT_FALSE(req.path.path);
    auto id = req.path.parent;
    if (!tree_.generatedChildren) {
      std::lock_guard lock(tree_.mutex);
      tree_.setRequests.push_back(id);
    }
    if (tree_.setErrors.count(id)) co_return makeError(tree_.setErrors.at(id));
    if (id == tree_.slowUpdate || id.u64() <= tree_.slowFirstUpdates) {
      ++tree_.updatingSlow;
      co_await folly::coro::sleep(std::chrono::milliseconds(100));
      --tree_.updatingSlow;
    }
    if (id == tree_.progressInode && tree_.listingSlow) tree_.progressedDuringSlowList = true;
    if (id == tree_.progressInode && tree_.updatingSlow) tree_.progressedDuringSlowUpdate = true;
    if (tree_.generatedChildren) {
      if (tree_.failGeneratedUpdates) co_return makeError(MetaCode::kNoPermission);
      auto count = ++tree_.generatedUpdated;
      if (tree_.onGeneratedUpdate) tree_.onGeneratedUpdate(count);
      Inode inode(id, InodeData{Directory{}});
      inode.asDirectory().layout = *req.layout;
      co_return SetAttrRsp(std::move(inode));
    }
    auto &inode = tree_.inodes.at(id);
    EXPECT_TRUE(inode.isDirectory());
    inode.asDirectory().layout = *req.layout;
    {
      std::lock_guard lock(tree_.mutex);
      tree_.updated.push_back(id);
    }
    co_return SetAttrRsp(inode);
  }

  CoTryTask<ListRsp> list(const ListReq &req) override {
    co_await tree_.enter(true);
    SCOPE_EXIT { tree_.leave(true); };
    EXPECT_FALSE(req.path.path);
    EXPECT_FALSE(req.status);
    auto id = req.path.parent;
    {
      std::lock_guard lock(tree_.mutex);
      if (!tree_.generatedChildren) tree_.listed.emplace_back(id, req.prev);
    }
    if (tree_.listErrors.count(id)) co_return makeError(tree_.listErrors.at(id));
    if (id == tree_.slowList) {
      tree_.listingSlow = true;
      co_await folly::coro::sleep(std::chrono::milliseconds(100));
      tree_.listingSlow = false;
    }
    ListRsp response;
    if (tree_.generatedChildren) {
      if (tree_.updatingSlow) ++tree_.listedDuringSlowUpdate;
      if (id != InodeId(1)) co_return response;
      uint64_t next = req.prev.empty() ? 0 : std::stoull(req.prev.substr(1)) + 1;
      while (next < tree_.generatedChildren && response.entries.size() < size_t(req.limit)) {
        DirEntryData data;
        data.id = InodeId(next + 2);
        data.type = InodeType::Directory;
        data.dirAcl = Acl{};
        response.entries.emplace_back(id, fmt::format("d{:010}", next++), std::move(data));
      }
      response.more = next < tree_.generatedChildren;
      co_return response;
    }
    const auto &entries = tree_.entries.at(id);
    for (const auto &entry : entries) {
      if (entry.name <= req.prev) continue;
      if (response.entries.size() == std::min(tree_.pageSize, size_t(req.limit))) {
        response.more = true;
        break;
      }
      response.entries.push_back(entry);
    }
    co_return response;
  }

 private:
  Tree &tree_;
};

class TestSetLayout : public ::testing::Test {
 protected:
  void SetUp() override {
    tree_.add(1, 0, "tree");
    tree_.add(2, 1, "a");
    tree_.add(3, 2, "x");
    tree_.add(4, 1, "b");
    tree_.add(5, 4, "y");
    tree_.add(6, 1, "file", InodeType::File);
    tree_.add(7, 1, "link", InodeType::Symlink);
    config_.set_coalesce_stat(false);
    auto holder = std::make_shared<MockMetaStubHolder>();
    holder->setStub(std::make_unique<LayoutService>(tree_));
    auto factory =
        std::make_unique<meta::client::MetaClientImpl::StubFactory>(stubs::StubMockContext<IMetaServiceStub>{holder});
    client_ = std::make_shared<meta::client::MetaClientImpl>(ClientId::random(),
                                                             config_,
                                                             std::move(factory),
                                                             hf3fs::tests::FakeMgmtdClient::create(),
                                                             nullptr,
                                                             false);
    env_.metaClientGetter = [this] { return client_; };
    ASSERT_OK(folly::coro::blockingWait(registerSetLayoutHandler(dispatcher_)));
  }

  String outputPath() const { return fmt::format("/proc/self/fd/{}", outputFile_.fd()); }

  Dispatcher::OutputTable readOutput() const {
    std::ifstream file(outputPath());
    Dispatcher::OutputTable lines;
    for (String line; std::getline(file, line);) lines.push_back({std::move(line)});
    return lines;
  }

  Result<Dispatcher::OutputTable> run(Dispatcher::Args options, bool fileOutput = true) {
    Dispatcher::Args args{"set-layout", "/tree"};
    if (fileOutput && std::find(options.begin(), options.end(), "--output") == options.end()) {
      args.insert(args.end(), {"--output", outputPath()});
    }
    args.insert(args.end(), options.begin(), options.end());
    return folly::coro::blockingWait(dispatcher_.run(env_, args));
  }

  folly::File outputFile_ = folly::File::temporary();
  Tree tree_;
  meta::client::MetaClientImpl::Config config_;
  std::shared_ptr<meta::client::MetaClientImpl> client_;
  AdminEnv env_;
  Dispatcher dispatcher_;
};

TEST_F(TestSetLayout, DfsPaginationAndPerDirectoryLayout) {
  auto result = run({"-r", "-c", "1", "--chain-table-id", "2", "--stripe-size", "4"});
  ASSERT_OK(result);
  EXPECT_EQ(tree_.updated, (std::vector<InodeId>{InodeId(1), InodeId(2), InodeId(3), InodeId(4), InodeId(5)}));
  EXPECT_TRUE(result->empty());
  EXPECT_EQ(readOutput(),
            (Dispatcher::OutputTable{{"Modified directory"},
                                     {"/tree"},
                                     {"/tree/a"},
                                     {"/tree/a/x"},
                                     {"/tree/b"},
                                     {"/tree/b/y"}}));
  for (uint64_t id = 1; id <= 5; ++id) {
    const auto &layout = tree_.inodes.at(InodeId(id)).asDirectory().layout;
    EXPECT_EQ(layout.tableId, flat::ChainTableId(2));
    EXPECT_EQ(layout.stripeSize, 4u);
    EXPECT_EQ(layout.chunkSize, 4096 * id);
  }
  EXPECT_EQ(tree_.inodes.at(InodeId(6)).asFile().layout.tableId, flat::ChainTableId(1));
  EXPECT_NE(std::find(tree_.listed.begin(), tree_.listed.end(), std::pair{InodeId(1), String("b")}),
            tree_.listed.end());
}

TEST_F(TestSetLayout, DepthZeroAndNonRecursiveDoNotList) {
  for (const Dispatcher::Args &args :
       {Dispatcher::Args{"--stripe-size", "4"}, Dispatcher::Args{"-r", "--max-depth", "0", "--stripe-size", "4"}}) {
    tree_.updated.clear();
    ASSERT_OK(run(args));
    EXPECT_EQ(tree_.updated, (std::vector<InodeId>{InodeId(1)}));
    EXPECT_TRUE(tree_.listed.empty());
  }
}

TEST_F(TestSetLayout, DepthOneIncludesChildrenButDoesNotListThem) {
  ASSERT_OK(run({"-r", "--max-depth", "1", "--stripe-size", "4"}));
  std::sort(tree_.updated.begin(), tree_.updated.end());
  EXPECT_EQ(tree_.updated, (std::vector<InodeId>{InodeId(1), InodeId(2), InodeId(4)}));
  for (const auto &[id, prev] : tree_.listed) EXPECT_EQ(id, InodeId(1));
}

TEST_F(TestSetLayout, ConcurrentEnumerationAndUpdatesShareLimit) {
  tree_.delay = true;
  tree_.pageSize = 128;
  for (uint64_t i = 10; i < 30; ++i) tree_.add(i, 1, fmt::format("dir{}", i));
  auto result = run({"-r", "-c", "4", "--stripe-size", "4"});
  ASSERT_OK(result);
  EXPECT_LE(tree_.maxActive.load(), 4u);
  EXPECT_GT(tree_.maxActive.load(), 1u);
  EXPECT_GT(tree_.maxActiveLists.load(), 1u);
  EXPECT_EQ(tree_.active.load(), 0u);
  EXPECT_EQ(tree_.updated.size(), 25u);
  EXPECT_TRUE(result->empty());
  EXPECT_EQ(readOutput().size(), 26u);
}

TEST_F(TestSetLayout, SlowEnumerationDoesNotBlockOtherSubtrees) {
  tree_.delay = true;
  tree_.pageSize = 128;
  tree_.slowList = InodeId(2);
  tree_.progressInode = InodeId(5);
  ASSERT_OK(run({"-r", "-t", "1", "-c", "2", "--stripe-size", "4"}));
  EXPECT_TRUE(tree_.progressedDuringSlowList);
  EXPECT_LE(tree_.maxActive.load(), 2u);
  EXPECT_GT(tree_.maxActive.load(), 1u);
}

TEST_F(TestSetLayout, SlowUpdateDoesNotBlockEnumerationOfItsSubtree) {
  tree_.delay = true;
  tree_.pageSize = 128;
  tree_.slowUpdate = InodeId(2);
  tree_.progressInode = InodeId(3);
  ASSERT_OK(run({"-r", "-t", "1", "-c", "2", "--stripe-size", "4"}));
  EXPECT_TRUE(tree_.progressedDuringSlowUpdate);
  EXPECT_LE(tree_.maxActive.load(), 2u);
  EXPECT_GT(tree_.maxActive.load(), 1u);
}

TEST_F(TestSetLayout, ConcurrentDeletionIsSkippedAtEveryStage) {
  tree_.statErrors[InodeId(2)] = MetaCode::kNotFound;
  tree_.listErrors[InodeId(2)] = MetaCode::kNotFound;
  tree_.setErrors[InodeId(4)] = MetaCode::kNotFound;
  tree_.listErrors[InodeId(4)] = MetaCode::kNotFound;
  tree_.add(8, 1, "c");
  tree_.listErrors[InodeId(8)] = MetaCode::kNotFound;
  auto result = run({"-r", "-c", "3", "--stripe-size", "4"});
  ASSERT_OK(result);
  EXPECT_TRUE(result->empty());
  auto lines = readOutput();
  std::sort(lines.begin() + 1, lines.end());
  EXPECT_EQ(lines, (Dispatcher::OutputTable{{"Modified directory"}, {"/tree"}, {"/tree/c"}}));
}

TEST_F(TestSetLayout, PartialFailureKeepsSuccessfulPathsAndContinues) {
  tree_.setErrors[InodeId(2)] = MetaCode::kNoPermission;
  tree_.listErrors[InodeId(4)] = MetaCode::kNoPermission;
  ::testing::internal::CaptureStderr();
  auto result = run({"-r", "--stripe-size", "4"});
  auto errors = ::testing::internal::GetCapturedStderr();
  std::ifstream file(outputPath());
  String output((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
  ASSERT_ERROR(result, MetaCode::kNoPermission);
  EXPECT_NE(output.find("/tree/a/x"), String::npos);
  EXPECT_NE(output.find("/tree/b"), String::npos);
  EXPECT_NE(errors.find("set-layout /tree/a"), String::npos);
  EXPECT_NE(errors.find("list /tree/b"), String::npos);
}

TEST_F(TestSetLayout, InvalidOptionsMakeNoChanges) {
  for (const Dispatcher::Args &args : {Dispatcher::Args{"-r", "-c", "0", "--stripe-size", "4"},
                                       Dispatcher::Args{"-r", "-t", "0", "--stripe-size", "4"},
                                       Dispatcher::Args{"-r", "--max-pending", "0", "--stripe-size", "4"},
                                       Dispatcher::Args{"-r", "--chunk-size", "4GB"},
                                       Dispatcher::Args{"--max-depth", "1", "--stripe-size", "4"},
                                       Dispatcher::Args{"-r"},
                                       Dispatcher::Args{"-r", "--stripe-size", "0"}}) {
    EXPECT_TRUE(run(args).hasError());
    EXPECT_TRUE(tree_.updated.empty());
    EXPECT_TRUE(tree_.listed.empty());
  }
}

TEST_F(TestSetLayout, TinyQueueWorksWithOneThreadAndMultipleProducers) {
  for (auto concurrency : {1, 2, 4}) {
    tree_.updated.clear();
    auto result = run({"-r", "-t", "1", "-c", std::to_string(concurrency), "--max-pending", "1", "--stripe-size", "4"});
    ASSERT_OK(result);
    EXPECT_EQ(tree_.updated.size(), 5u);
    EXPECT_TRUE(result->empty());
  }
}

TEST_F(TestSetLayout, FullQueuePausesEnumeration) {
  tree_.generatedChildren = 1000;
  tree_.slowFirstUpdates = 2;
  ASSERT_OK(run({"-r", "-t", "1", "-c", "2", "--max-pending", "1", "--stripe-size", "4"}));
  EXPECT_EQ(tree_.generatedUpdated.load(), 1001u);
  // The first update is delayed for 100ms: producers must not scan the tree
  // while their update queue is full. A few requests already in flight are OK.
  EXPECT_LT(tree_.listedDuringSlowUpdate.load(), 10u);
}

TEST_F(TestSetLayout, LargeGeneratedTreeStreamsOutputAndKeepsQueueBounded) {
  const auto *stressCount = std::getenv("HF3FS_SET_LAYOUT_STRESS_DIRS");
  tree_.generatedChildren = stressCount ? std::stoull(stressCount) : 20000;
  std::atomic<bool> streamed{false};
  tree_.onGeneratedUpdate = [&](uint64_t count) {
    if (count == tree_.generatedChildren / 2) {
      std::ifstream file(outputPath(), std::ios::ate);
      streamed = file.tellg() > std::streampos(1024);
    }
  };
  ::testing::internal::CaptureStderr();
  auto result = run({"-r", "-t", "2", "-c", "4", "--max-pending", "8", "--verbose", "--stripe-size", "4"});
  const auto progress = ::testing::internal::GetCapturedStderr();
  ASSERT_OK(result);
  EXPECT_TRUE(result->empty());
  if (tree_.generatedChildren >= 20000) EXPECT_TRUE(streamed);
  EXPECT_EQ(tree_.generatedUpdated.load(), tree_.generatedChildren + 1);
  EXPECT_EQ(tree_.updated.size(), 0u);
  const String label = "peak_pending_updates=";
  const auto pos = progress.rfind(label);
  ASSERT_NE(pos, String::npos);
  EXPECT_LE(std::stoull(progress.substr(pos + label.size())), 8u);
  std::ifstream file(outputPath());
  uint64_t lines = 0;
  for (String line; std::getline(file, line);) ++lines;
  EXPECT_EQ(lines, tree_.generatedChildren + 2);  // Root plus header.
}

TEST_F(TestSetLayout, ErrorsAreStreamedInsteadOfAccumulatedInTheResult) {
  tree_.generatedChildren = 1000;
  tree_.failGeneratedUpdates = true;
  ::testing::internal::CaptureStderr();
  auto result = run({"-r", "-c", "4", "--max-pending", "2", "--stripe-size", "4"});
  const auto errors = ::testing::internal::GetCapturedStderr();
  ASSERT_ERROR(result, MetaCode::kNoPermission);
  EXPECT_LT(result.error().message().size(), 200u);
  EXPECT_NE(result.error().message().find("1001 operations failed"), String::npos);
  EXPECT_NE(errors.find("/tree/d0000000999"), String::npos);
}

TEST_F(TestSetLayout, OutputFailureIsReportedBeforeMutating) {
  ::testing::internal::CaptureStderr();
  auto result = run({"-r", "--output", "/dev/full", "--stripe-size", "4"});
  const auto error = ::testing::internal::GetCapturedStderr();
  ASSERT_ERROR(result, StatusCode::kIOError);
  EXPECT_TRUE(tree_.updated.empty());
  EXPECT_NE(error.find("output may be incomplete"), String::npos);
}

TEST_F(TestSetLayout, OutputFailureDrainsBlockedProducers) {
  class FailingBuffer : public std::streambuf {
   public:
    std::streamsize xsputn(const char *, std::streamsize size) override {
      const auto written = std::min(remaining_, size);
      remaining_ -= written;
      return written;
    }
    int overflow(int ch) override {
      if (remaining_ == 0) return traits_type::eof();
      --remaining_;
      return ch;
    }

   private:
    std::streamsize remaining_ = 80;
  } buffer;
  tree_.generatedChildren = 1000;
  ::testing::internal::CaptureStderr();
  auto *saved = std::cout.rdbuf(&buffer);
  auto result = run({"-r", "-t", "1", "-c", "4", "--max-pending", "1", "--stripe-size", "4"}, false);
  std::cout.rdbuf(saved);
  std::cout.clear();
  const auto error = ::testing::internal::GetCapturedStderr();
  ASSERT_ERROR(result, StatusCode::kIOError);
  EXPECT_GT(tree_.generatedUpdated.load(), 0u);
  EXPECT_LT(tree_.generatedUpdated.load(), tree_.generatedChildren);
  EXPECT_NE(error.find("output may be incomplete"), String::npos);
}

TEST_F(TestSetLayout, EntryMustBeDirectory) {
  tree_.inodes.at(InodeId(1)).type = File{};
  ASSERT_ERROR(run({"-r", "--stripe-size", "4"}), MetaCode::kNotDirectory);
  EXPECT_TRUE(tree_.updated.empty());
  EXPECT_TRUE(tree_.listed.empty());
}

TEST_F(TestSetLayout, BlobDirectoriesAreSkippedBeforeSetLayout) {
  tree_.inodes.at(InodeId(2)).asDirectory().blobDir.emplace();
  tree_.entries.at(InodeId(2)).clear();  // Blob directories have no namespace children.
  tree_.setErrors[InodeId(2)] = StatusCode::kNotSupported;
  ::testing::internal::CaptureStderr();
  auto result = run({"-r", "--stripe-size", "4", "--verbose"});
  const auto progress = ::testing::internal::GetCapturedStderr();
  ASSERT_OK(result);
  EXPECT_EQ(tree_.updated.size(), 3u);
  EXPECT_EQ(std::count(tree_.setRequests.begin(), tree_.setRequests.end(), InodeId(2)), 0);
  EXPECT_NE(progress.find("skipped_blobdirs=1"), String::npos);

  tree_.setRequests.clear();
  tree_.inodes.at(InodeId(1)).asDirectory().blobDir.emplace();
  ASSERT_OK(run({"--stripe-size", "4"}));
  EXPECT_TRUE(tree_.setRequests.empty());
}

TEST_F(TestSetLayout, SameChainTablePreservesPinnedChainsAndVersion) {
  const auto layout = Layout::newChainList(flat::ChainTableId(1), flat::ChainTableVersion(7), 4096, {11, 12});
  tree_.inodes.at(InodeId(2)).asDirectory().layout = layout;
  for (int i = 0; i < 2; ++i) {
    ASSERT_OK(run({"-r", "--chain-table-id", "1"}));
    EXPECT_EQ(tree_.inodes.at(InodeId(2)).asDirectory().layout, layout);
  }
}

TEST_F(TestSetLayout, IncompatibleEntryLayoutDoesNotBlockOtherDirectories) {
  tree_.inodes.at(InodeId(1)).asDirectory().layout =
      Layout::newChainList(flat::ChainTableId(1), flat::ChainTableVersion(7), 4096, {11, 12});
  ::testing::internal::CaptureStderr();
  auto result = run({"-r", "--stripe-size", "4"});
  const auto errors = ::testing::internal::GetCapturedStderr();
  ASSERT_ERROR(result, MetaCode::kInvalidFileLayout);
  EXPECT_EQ(tree_.updated.size(), 4u);
  EXPECT_EQ(std::count(tree_.setRequests.begin(), tree_.setRequests.end(), InodeId(1)), 0);
  EXPECT_NE(errors.find("set-layout /tree"), String::npos);
}

TEST_F(TestSetLayout, ChainListRemainsSupported) {
  ASSERT_OK(run({"-r", "--chain-list", "11,12", "--chunk-size", "1MB"}));
  for (auto id : tree_.updated) {
    const auto &layout = tree_.inodes.at(id).asDirectory().layout;
    EXPECT_EQ(layout.tableId, flat::ChainTableId(0));
    EXPECT_EQ(layout.stripeSize, 2u);
    EXPECT_EQ(layout.getChainIndexList()[0], 11u);
    EXPECT_EQ(layout.getChainIndexList()[1], 12u);
  }
}

TEST_F(TestSetLayout, TableVersionAndChunkSizeAreApplied) {
  ASSERT_OK(run({"-r", "--chain-table-id", "2", "--chain-table-ver", "7", "--chunk-size", "1MB"}));
  for (auto id : tree_.updated) {
    const auto &layout = tree_.inodes.at(id).asDirectory().layout;
    EXPECT_EQ(layout.tableId, flat::ChainTableId(2));
    EXPECT_EQ(layout.tableVersion, flat::ChainTableVersion(7));
    EXPECT_EQ(layout.chunkSize, 1u << 20);
    EXPECT_EQ(layout.stripeSize, 8u);
  }
}
}  // namespace
}  // namespace hf3fs::client::cli::tests
