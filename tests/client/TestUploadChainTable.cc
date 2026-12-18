#include <folly/executors/CPUThreadPoolExecutor.h>
#include <folly/experimental/TestUtil.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <fstream>
#include <gtest/gtest.h>
#include <random>

#include "client/cli/admin/AdminEnv.h"
#include "client/cli/admin/ChainTableDiff.h"
#include "client/cli/admin/UploadChainTable.h"
#include "client/cli/common/Dispatcher.h"
#include "client/mgmtd/MgmtdClientForAdmin.h"
#include "tests/GtestHelpers.h"
#include "tests/stubs/DummyMgmtdServiceStub.h"

namespace hf3fs::client::cli::tests {
namespace {

std::vector<flat::ChainId> chainRange(uint32_t first, uint32_t last) {
  std::vector<flat::ChainId> chains;
  for (auto id = first; id <= last; ++id) chains.emplace_back(id);
  return chains;
}

std::vector<std::string> diffLines(const std::vector<flat::ChainId> &from, const std::vector<flat::ChainId> &to) {
  auto ops = diffChainLists(from, to);
  return formatChainListDiff(from, to, ops);
}

size_t lcsLength(const std::vector<flat::ChainId> &a, const std::vector<flat::ChainId> &b) {
  std::vector<std::vector<size_t>> dp(a.size() + 1, std::vector<size_t>(b.size() + 1));
  for (size_t i = 1; i <= a.size(); ++i) {
    for (size_t j = 1; j <= b.size(); ++j) {
      dp[i][j] = a[i - 1] == b[j - 1] ? dp[i - 1][j - 1] + 1 : std::max(dp[i - 1][j], dp[i][j - 1]);
    }
  }
  return dp[a.size()][b.size()];
}

TEST(TestChainTableDiff, IdenticalTablesHaveNoHunks) {
  auto chains = chainRange(1, 100);
  auto ops = diffChainLists(chains, chains);
  EXPECT_EQ(ops, std::vector<ChainDiffOp>(chains.size(), ChainDiffOp::kKeep));
  EXPECT_TRUE(formatChainListDiff(chains, chains, ops).empty());
}

TEST(TestChainTableDiff, LongRunShowsCountAndEdges) {
  auto from = chainRange(1, 10);
  auto to = from;
  auto appended = chainRange(10001, 19000);
  to.insert(to.end(), appended.begin(), appended.end());

  const std::vector<std::string> expected{"@@ -8,3 +8,9003 @@",
                                          " 8",
                                          " 9",
                                          " 10",
                                          "+10001",
                                          "+10002",
                                          "+10003",
                                          "... +9000 lines, 8994 omitted ...",
                                          "+18998",
                                          "+18999",
                                          "+19000"};
  EXPECT_EQ(diffLines(from, to), expected);
}

TEST(TestChainTableDiff, SplitsHunksAndCollapsesOnlyRunsLongerThanSeven) {
  auto from = chainRange(1, 40);
  std::vector<flat::ChainId> to;
  for (auto chain : from) {
    auto id = chain.toUnderType();
    if (id == 5) {
      to.emplace_back(105);
    } else if ((id >= 13 && id <= 19) || (id >= 30 && id <= 37)) {
      continue;
    } else {
      to.push_back(chain);
    }
  }

  const std::vector<std::string> expected{
      // clang-format off
      "@@ -2,7 +2,7 @@", " 2", " 3", " 4", "-5", "+105", " 6", " 7", " 8",
      "@@ -10,13 +10,6 @@", " 10", " 11", " 12", "-13", "-14", "-15", "-16", "-17", "-18", "-19", " 20", " 21", " 22",
      "@@ -27,14 +20,6 @@", " 27", " 28", " 29", "-30", "-31", "-32", "... -8 lines, 2 omitted ...", "-35", "-36",
      "-37", " 38", " 39", " 40",
      // clang-format on
  };
  EXPECT_EQ(diffLines(from, to), expected);
}

TEST(TestChainTableDiff, ChangesSixChainsApartShareAHunk) {
  auto from = chainRange(1, 20);
  auto to = from;
  to.erase(to.begin() + 13);  // chain 14
  to.erase(to.begin() + 6);   // chain 7

  const std::vector<std::string> expected{
      // clang-format off
      "@@ -4,14 +4,12 @@", " 4", " 5", " 6", "-7", " 8", " 9", " 10", " 11", " 12", " 13", "-14", " 15", " 16", " 17",
      // clang-format on
  };
  EXPECT_EQ(diffLines(from, to), expected);
}

// Checks that `ops` turns `from` into `to` and returns the number of removed and added chains.
size_t checkEditScript(const std::vector<flat::ChainId> &from,
                       const std::vector<flat::ChainId> &to,
                       const std::vector<ChainDiffOp> &ops) {
  std::vector<flat::ChainId> rebuilt;
  size_t i = 0, j = 0, changed = 0;
  for (size_t p = 0; p < ops.size(); ++p) {
    switch (ops[p]) {
      case ChainDiffOp::kKeep:
        EXPECT_TRUE(i < from.size() && j < to.size() && from[i] == to[j]) << "keep at op " << p;
        if (i >= from.size() || j >= to.size()) return SIZE_MAX;
        rebuilt.push_back(from[i]);
        ++i, ++j;
        break;
      case ChainDiffOp::kRemove:
        EXPECT_TRUE(p == 0 || ops[p - 1] != ChainDiffOp::kAdd) << "removal after addition at op " << p;
        ++i, ++changed;
        break;
      case ChainDiffOp::kAdd:
        if (j >= to.size()) return SIZE_MAX;
        rebuilt.push_back(to[j]);
        ++j, ++changed;
        break;
    }
  }
  EXPECT_EQ(i, from.size());
  EXPECT_EQ(rebuilt, to);
  return changed;
}

TEST(TestChainTableDiff, EditScriptIsMinimal) {
  std::mt19937 rng(20261211);
  for (int round = 0; round < 2000; ++round) {
    const auto alphabet = std::uniform_int_distribution<uint32_t>(1, 12)(rng);
    auto randomChains = [&] {
      std::vector<flat::ChainId> chains(std::uniform_int_distribution<size_t>(0, 40)(rng));
      for (auto &chain : chains) chain = flat::ChainId(std::uniform_int_distribution<uint32_t>(1, alphabet)(rng));
      return chains;
    };
    auto from = randomChains();
    auto to = randomChains();
    SCOPED_TRACE(fmt::format("round {}", round));
    ASSERT_EQ(checkEditScript(from, to, diffChainLists(from, to)), from.size() + to.size() - 2 * lcsLength(from, to));
    // Running out of search steps gives up minimality, not correctness.
    ASSERT_NO_FATAL_FAILURE(checkEditScript(from, to, diffChainLists(from, to, round % 8)));
  }
}

TEST(TestChainTableDiff, ScatteredEditsInLargeTablesStayMinimal) {
  auto from = chainRange(1, 100000);
  auto to = from;
  for (size_t i = 500; i < to.size(); i += 1000) to[i] = flat::ChainId(1000000 + i);
  auto ops = diffChainLists(from, to);
  EXPECT_EQ(std::ranges::count(ops, ChainDiffOp::kRemove), 100);
  EXPECT_EQ(std::ranges::count(ops, ChainDiffOp::kAdd), 100);
  auto lines = formatChainListDiff(from, to, ops);
  EXPECT_EQ(std::ranges::count_if(lines, [](const auto &l) { return l.starts_with("@@"); }), 100);
}

TEST(TestChainTableDiff, UnrelatedTablesAreOneBlock) {
  auto from = chainRange(1, 2000);
  auto to = chainRange(100001, 102000);
  const std::vector<std::string> expected{"@@ -1,2000 +1,2000 @@",
                                          "-1",
                                          "-2",
                                          "-3",
                                          "... -2000 lines, 1994 omitted ...",
                                          "-1998",
                                          "-1999",
                                          "-2000",
                                          "+100001",
                                          "+100002",
                                          "+100003",
                                          "... +2000 lines, 1994 omitted ...",
                                          "+101998",
                                          "+101999",
                                          "+102000"};
  EXPECT_EQ(diffLines(from, to), expected);
  // Same result when the search gives up on much larger tables.
  auto large = diffChainLists(chainRange(1, 200000), chainRange(1000001, 1200000), 1000);
  EXPECT_EQ(std::ranges::count(large, ChainDiffOp::kRemove), 200000);
  EXPECT_EQ(std::ranges::count(large, ChainDiffOp::kAdd), 200000);
}

const flat::ChainTableId kTableId{1};

class UploadRoutingFactory : public MgmtdClient::MgmtdStubFactory {
 public:
  explicit UploadRoutingFactory(std::vector<mgmtd::SetChainTableReq> *requests)
      : requests_(requests) {}

  std::unique_ptr<mgmtd::IMgmtdServiceStub> create(net::AddressList addrs) override {
    auto stub = std::make_unique<mgmtd::DummyMgmtdServiceStub>();
    stub->set_getPrimaryMgmtdFunc([addr = addrs.front()](const mgmtd::GetPrimaryMgmtdReq &) {
      flat::PersistentNodeInfo primary;
      primary.nodeId = flat::NodeId(1);
      primary.serviceGroups.push_back(flat::ServiceGroupInfo{{"Mgmtd"}, {addr}});
      return mgmtd::GetPrimaryMgmtdRsp::create(std::move(primary));
    });
    stub->set_getRoutingInfoFunc([](const mgmtd::GetRoutingInfoReq &) {
      auto routing = std::make_shared<flat::RoutingInfo>();
      ++routing->routingInfoVersion;
      auto &versions = routing->chainTables[kTableId];
      versions[flat::ChainTableVersion(1)] =
          flat::ChainTable::create(kTableId, flat::ChainTableVersion(1), chainRange(1, 5), String("v1"));
      versions[flat::ChainTableVersion(2)] =
          flat::ChainTable::create(kTableId, flat::ChainTableVersion(2), chainRange(1, 10), String("current"));
      return mgmtd::GetRoutingInfoRsp::create(std::move(routing));
    });
    stub->set_setChainTableFunc([requests = requests_](const mgmtd::SetChainTableReq &req) {
      requests->push_back(req);
      return mgmtd::SetChainTableRsp::create(flat::ChainTableVersion(3));
    });
    return stub;
  }

 private:
  std::vector<mgmtd::SetChainTableReq> *requests_;
};

class TestUploadChainTable : public ::testing::Test {
 protected:
  void SetUp() override {
    mgmtdConfig_.set_mgmtd_server_addresses({net::Address::from("127.0.0.1:8000").value()});
    mgmtd_ =
        std::make_shared<MgmtdClientForAdmin>("test", std::make_unique<UploadRoutingFactory>(&requests_), mgmtdConfig_);
    env_.mgmtdClientGetter = [this] { return mgmtd_; };
    ASSERT_OK(folly::coro::blockingWait(registerUploadChainTableHandler(dispatcher_)));
    // A dedicated executor lets start() return; on the blockingWait executor its actor would keep the wait open.
    folly::coro::blockingWait(mgmtd_->start(&executor_, /*startBackground=*/false));
  }

  void TearDown() override { folly::coro::blockingWait(mgmtd_->stop()); }

  // Uploads `chains` to `tableId` and returns what the command printed before its result table.
  std::string upload(uint32_t tableId,
                     const std::vector<flat::ChainId> &chains,
                     std::vector<std::string> options = {}) {
    {
      std::ofstream of(csv_);
      of << "ChainId\n";
      for (auto chain : chains) of << chain.toUnderType() << "\n";
    }
    Dispatcher::Args args{"upload-chain-table", std::to_string(tableId), csv_.string()};
    args.insert(args.end(), options.begin(), options.end());
    ::testing::internal::CaptureStdout();
    auto result = folly::coro::blockingWait(dispatcher_.run(env_, args));
    auto output = ::testing::internal::GetCapturedStdout();
    EXPECT_TRUE(result) << (result ? "" : result.error().describe());
    return output;
  }

  folly::CPUThreadPoolExecutor executor_{1};
  folly::test::TemporaryDirectory temp_;
  const Path csv_ = temp_.path() / "chains.csv";
  std::vector<mgmtd::SetChainTableReq> requests_;
  MgmtdClientForAdmin::Config mgmtdConfig_;
  std::shared_ptr<MgmtdClientForAdmin> mgmtd_;
  AdminEnv env_;
  Dispatcher dispatcher_;
};

TEST_F(TestUploadChainTable, PrintsDiffAgainstLatestVersionBeforeUpload) {
  auto chains = chainRange(1, 10);
  chains.insert(chains.begin() + 5, flat::ChainId(50));

  auto output = upload(kTableId.toUnderType(), chains);
  EXPECT_EQ(output,
            fmt::format("ChainTable 1 exists, changes against its latest version 2: +1 -0 chains\n"
                        "--- ChainTable 1 version 2 (10 chains)\n"
                        "+++ {} (11 chains)\n"
                        "@@ -3,6 +3,7 @@\n"
                        " 3\n 4\n 5\n+50\n 6\n 7\n 8\n",
                        csv_.string()));
  ASSERT_EQ(requests_.size(), 1u);
  EXPECT_EQ(requests_[0].chainTableId, kTableId);
  EXPECT_EQ(requests_[0].chains, chains);
}

TEST_F(TestUploadChainTable, ReportsDescChangeAndUnchangedTable) {
  EXPECT_EQ(upload(kTableId.toUnderType(), chainRange(1, 10), {"--desc", "next"}),
            "ChainTable 1 exists, changes against its latest version 2: +0 -0 chains\n"
            "desc: \"current\" -> \"next\"\n");
  EXPECT_EQ(upload(kTableId.toUnderType(), chainRange(1, 10)),
            "ChainTable 1 version 2 has the same chains and desc, no new version will be created\n");
  EXPECT_EQ(requests_.size(), 2u);
}

TEST_F(TestUploadChainTable, NewTablePrintsNothing) {
  EXPECT_EQ(upload(2, chainRange(1, 10)), "");
  ASSERT_EQ(requests_.size(), 1u);
  EXPECT_EQ(requests_[0].chainTableId, flat::ChainTableId(2));
}

}  // namespace
}  // namespace hf3fs::client::cli::tests
