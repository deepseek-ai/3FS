#include <folly/File.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/json.h>
#include <fstream>
#include <gtest/gtest.h>

#include "client/cli/admin/AdminEnv.h"
#include "client/cli/admin/Stat.h"
#include "client/cli/common/Dispatcher.h"
#include "client/meta/MetaClientImpl.h"
#include "stubs/MetaService/MockMetaServiceStub.h"
#include "tests/FakeMgmtdClient.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::client::cli::tests {
namespace {
using namespace hf3fs::meta;

struct StatTree {
  Inode file;
  Inode directory;
};

class StatService : public DummyMetaServiceStub {
 public:
  explicit StatService(StatTree &tree)
      : tree_(tree) {}

  CoTryTask<StatRsp> stat(const StatReq &req) override {
    if (req.path.path && req.path.path->filename().string() == "dir") co_return StatRsp(tree_.directory);
    co_return StatRsp(tree_.file);
  }

  CoTryTask<ListRsp> list(const ListReq &) override {
    ListRsp rsp;
    DirEntryData data;
    data.id = tree_.file.id;
    data.type = InodeType::File;
    rsp.entries.emplace_back(tree_.directory.id, "file", data);
    rsp.inodes.push_back(tree_.file);
    co_return rsp;
  }

 private:
  StatTree &tree_;
};

class TestStatLayout : public ::testing::Test {
 protected:
  void SetUp() override {
    // The metadata client has its normal routing snapshot, but the CLI routing
    // getter below is unavailable. Parameter display must not call that getter.
    auto layout = Layout::newChainRange(flat::ChainTableId(999), flat::ChainTableVersion(7), 65536, 200, 1);
    layout.stripeQuotaChunks = 8;
    layout.stripeGrowthFactor = 4;
    tree_.file = Inode(InodeId(2), InodeData{File(layout)});
    tree_.directory = Inode(InodeId(1), InodeData{Directory{}});
    tree_.directory.asDirectory().layout = layout;
    config_.set_coalesce_stat(false);
    auto holder = std::make_shared<MockMetaStubHolder>();
    holder->setStub(std::make_unique<StatService>(tree_));
    auto factory =
        std::make_unique<meta::client::MetaClientImpl::StubFactory>(stubs::StubMockContext<IMetaServiceStub>{holder});
    auto mgmtd = hf3fs::tests::FakeMgmtdClient::create();
    for (int version = 0; version < 7; ++version) mgmtd->addChainTable(flat::ChainTableId(999), 200);
    client_ = std::make_shared<meta::client::MetaClientImpl>(ClientId::random(),
                                                             config_,
                                                             std::move(factory),
                                                             mgmtd,
                                                             nullptr,
                                                             false);
    env_.metaClientGetter = [this] { return client_; };
    env_.mgmtdClientGetter = [this]() -> std::shared_ptr<IMgmtdClientForAdmin> {
      ++routingRequests_;
      return nullptr;
    };
    ASSERT_OK(folly::coro::blockingWait(registerStatHandler(dispatcher_)));
  }

  Result<Dispatcher::OutputTable> run(Dispatcher::Args options, String path = "/file") {
    Dispatcher::Args args{"stat", std::move(path)};
    args.insert(args.end(), options.begin(), options.end());
    return folly::coro::blockingWait(dispatcher_.run(env_, args));
  }

  bool has(const Dispatcher::OutputTable &table, std::string_view field) {
    return std::any_of(table.begin(), table.end(), [&](const auto &row) { return !row.empty() && row[0] == field; });
  }

  String outputPath() { return fmt::format("/proc/self/fd/{}", output_.fd()); }

  std::vector<folly::dynamic> jsonLines() {
    std::ifstream file(outputPath());
    std::vector<folly::dynamic> lines;
    for (String line; std::getline(file, line);) lines.push_back(folly::parseJson(line));
    return lines;
  }

  StatTree tree_;
  meta::client::MetaClientImpl::Config config_;
  std::shared_ptr<meta::client::MetaClientImpl> client_;
  AdminEnv env_;
  Dispatcher dispatcher_;
  size_t routingRequests_ = 0;
  folly::File output_ = folly::File::temporary();
};

TEST_F(TestStatLayout, DefaultTableShowsParametersWithoutRouting) {
  for (const auto *path : {"/file", "/dir"}) {
    auto result = run({}, path);
    ASSERT_OK(result);
    EXPECT_TRUE(has(*result, "Layout-StripeQuotaChunks"));
    EXPECT_TRUE(has(*result, "Layout-ChainCount"));
    EXPECT_FALSE(has(*result, "Layout-Chains"));
  }
  EXPECT_EQ(routingRequests_, 0);
}

TEST_F(TestStatLayout, DefaultJsonRetainsLayoutWithoutResolvedChainList) {
  auto result = run({"--output", outputPath()});
  ASSERT_OK(result);
  auto lines = jsonLines();
  ASSERT_EQ(lines.size(), 1);
  EXPECT_EQ(lines[0]["layout"]["stripeQuotaChunks"].asInt(), 8);
  EXPECT_EQ(lines[0]["layout"]["stripeGrowthFactor"].asInt(), 4);
  EXPECT_FALSE(lines[0].count("chains"));
  EXPECT_EQ(routingRequests_, 0);
}

TEST_F(TestStatLayout, RecursiveJsonRetainsParametersForFilesAndDirectories) {
  auto result = run({"--recursive", "--threads", "1", "--concurrency", "1", "--output", outputPath()}, "/dir");
  ASSERT_OK(result);
  auto lines = jsonLines();
  ASSERT_EQ(lines.size(), 2);
  for (const auto &line : lines) {
    EXPECT_EQ(line["layout"]["stripeQuotaChunks"].asInt(), 8);
    EXPECT_FALSE(line.count("chains"));
  }
  EXPECT_EQ(routingRequests_, 0);
}

TEST_F(TestStatLayout, HidingLayoutDoesNotChangeExplicitChainListRequest) {
  auto hidden = run({"--no-display-layout", "--output", outputPath()});
  ASSERT_OK(hidden);
  EXPECT_FALSE(has(*hidden, "Layout-StripeQuotaChunks"));
  auto lines = jsonLines();
  ASSERT_EQ(lines.size(), 1);
  EXPECT_FALSE(lines[0].count("layout"));
  EXPECT_EQ(routingRequests_, 0);
  ASSERT_ERROR(run({"--no-display-layout", "--display-chain-list"}), MgmtdClientCode::kRoutingInfoNotReady);
  EXPECT_EQ(routingRequests_, 1);
}

TEST_F(TestStatLayout, ChainListOptInRequiresRoutingForJsonAndTable) {
  ASSERT_ERROR(run({"--display-chain-list"}), MgmtdClientCode::kRoutingInfoNotReady);
  ASSERT_ERROR(run({"--display-chain-list", "--output", outputPath()}), MgmtdClientCode::kRoutingInfoNotReady);
  ASSERT_ERROR(run({"--display-chain-list", "--recursive", "--output", outputPath()}, "/dir"),
               MgmtdClientCode::kRoutingInfoNotReady);
  EXPECT_EQ(routingRequests_, 3);
}
}  // namespace
}  // namespace hf3fs::client::cli::tests
