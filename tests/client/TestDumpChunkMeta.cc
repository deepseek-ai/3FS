#include <folly/experimental/TestUtil.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/json.h>
#include <fstream>
#include <gtest/gtest.h>
#include <parquet/file_reader.h>
#include <parquet/stream_reader.h>
#include <set>

#include "client/cli/admin/AdminEnv.h"
#include "client/cli/admin/DumpChunkMeta.h"
#include "client/cli/common/Dispatcher.h"
#include "client/mgmtd/MgmtdClientForAdmin.h"
#include "client/storage/StorageClientInMem.h"
#include "tests/GtestHelpers.h"
#include "tests/stubs/DummyMgmtdServiceStub.h"

namespace hf3fs::client::cli::tests {
namespace {

using storage::ChunkId;
using storage::client::StorageClientInMem;

const flat::ChainId kChain{1};
const flat::TargetId kFirst{101}, kSecond{102};

class DumpRoutingFactory : public MgmtdClient::MgmtdStubFactory {
 public:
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
      auto &chain = routing->chains[kChain];
      chain.chainId = kChain;
      for (auto id : {kFirst, kSecond}) {
        chain.targets.push_back({.targetId = id, .publicState = flat::PublicTargetState::SERVING});
      }
      return mgmtd::GetRoutingInfoRsp::create(std::move(routing));
    });
    return stub;
  }
};

class DumpStorage : public StorageClientInMem {
 public:
  using StorageClientInMem::StorageClientInMem;

  CoTryTask<storage::ChunkMetaVector> getAllChunkMetadata(const flat::ChainId &chain,
                                                          const flat::TargetId &target,
                                                          ChunkId begin,
                                                          uint32_t batchSize,
                                                          std::optional<ChunkId> *nextBegin) override {
    EXPECT_EQ(batchSize, expectedPageSize);
    pageRequests.emplace_back(target, begin);
    if (pageRequests.size() > 16) co_return makeError(StatusCode::kInvalidArg, "pagination failed to advance");
    if (target == kSecond) {
      if (legacySecondReplica) {
        EXPECT_TRUE(begin.data().empty());
        co_return co_await StorageClientInMem::getAllChunkMetadata(chain, target, {}, 0, nextBegin);
      }
      if (nextBegin) nextBegin->reset();
      co_return storage::ChunkMetaVector{};
    }
    if (target != kFirst) co_return makeError(StatusCode::kInvalidArg, "page requested from the wrong replica");
    if (failAfterFirstPage && pageRequests.size() == 2)
      co_return makeError(StatusCode::kIOError, "injected page failure");
    co_return co_await StorageClientInMem::getAllChunkMetadata(chain, target, std::move(begin), batchSize, nextBegin);
  }

  bool failAfterFirstPage = false;
  bool legacySecondReplica = false;
  uint32_t expectedPageSize = 1;
  std::vector<std::pair<flat::TargetId, ChunkId>> pageRequests;
};

class TestDumpChunkMeta : public ::testing::Test {
 protected:
  void SetUp() override {
    mgmtdConfig_.set_mgmtd_server_addresses({net::Address::from("127.0.0.1:8000").value()});
    mgmtd_ = std::make_shared<MgmtdClientForAdmin>("test", std::make_unique<DumpRoutingFactory>(), mgmtdConfig_);
    storage_ = std::make_shared<DumpStorage>(ClientId::random(), storageConfig_, *mgmtd_);
    env_.mgmtdClientGetter = [this] { return mgmtd_; };
    env_.storageClientGetter = [this] { return storage_; };
    ASSERT_OK(folly::coro::blockingWait(registerDumpChunkMetaHandler(dispatcher_)));
    for (const auto &id : ids_) {
      uint8_t byte = 'x';
      auto io =
          storage_->createWriteIO(kChain, id, 0, 1, 4096, &byte, nullptr, storage::UpdateFlags::InlineChunk, {}, {});
      ASSERT_OK(folly::coro::blockingWait(storage_->write(io, {})));
      ASSERT_OK(io.result.lengthInfo);
    }
  }

  Result<Dispatcher::OutputTable> run(uint32_t batchSize = 1, std::optional<std::string> end = std::nullopt) {
    storage_->expectedPageSize = batchSize;
    Dispatcher::Args args{"dump-chunkmeta",
                          "--all-chains",
                          "--all-targets",
                          "--batch-size",
                          std::to_string(batchSize),
                          "--max-retries",
                          "0",
                          "--output-dir",
                          output_.string()};
    if (end) args.insert(args.end(), {"--end", *end});
    return folly::coro::blockingWait([&]() -> CoTryTask<Dispatcher::OutputTable> {
      co_await mgmtd_->start();
      co_await folly::coro::co_scope_exit([&]() -> CoTask<void> { co_await mgmtd_->stop(); });
      co_return co_await dispatcher_.run(env_, args);
    }());
  }

  const std::vector<ChunkId> ids_{ChunkId(std::string("a")),
                                  ChunkId(std::string("a\0", 2)),
                                  ChunkId(std::string("\x80", 1)),
                                  ChunkId(std::string("\x80\0", 2)),
                                  ChunkId(std::string(257, '\xff'))};
  folly::test::TemporaryDirectory temp_;
  const Path output_ = temp_.path() / "dump";
  MgmtdClientForAdmin::Config mgmtdConfig_;
  storage::client::StorageClient::Config storageConfig_;
  std::shared_ptr<MgmtdClientForAdmin> mgmtd_;
  std::shared_ptr<DumpStorage> storage_;
  AdminEnv env_;
  Dispatcher dispatcher_;
};

TEST_F(TestDumpChunkMeta, PagesBothEncodingRegionsAndPinsEachReplica) {
  ASSERT_OK(run());
  auto file = parquet::ParquetFileReader::OpenFile((output_ / "1-101.parquet").string());
  const auto *schema = file->metadata()->schema();
  const int idColumn = schema->ColumnIndex("chunkmeta_chunkId");
  const int inlineColumn = schema->ColumnIndex("chunkmeta_inlineData");
  ASSERT_GE(idColumn, 0);
  ASSERT_GT(inlineColumn, idColumn);
  parquet::StreamReader reader(std::move(file));
  ASSERT_EQ(reader.num_rows(), ids_.size());
  std::multiset<std::string> seen;
  while (!reader.eof()) {
    std::string id, inlineData;
    reader.SkipColumns(idColumn);
    reader >> id;
    reader.SkipColumns(inlineColumn - reader.current_column());
    reader >> inlineData;
    EXPECT_TRUE(inlineData.empty());
    seen.insert(std::move(id));
    reader.SkipColumns(reader.num_columns() - reader.current_column());
    reader >> parquet::EndRow;
  }
  std::multiset<std::string> expected;
  for (const auto &id : ids_) expected.insert(id.describe());
  EXPECT_EQ(seen, expected);

  auto empty = parquet::ParquetFileReader::OpenFile((output_ / "1-102.parquet").string());
  EXPECT_EQ(empty->metadata()->num_rows(), 0);
  std::ifstream statusFile(output_ / "dump-status-0-of-1.json");
  const auto status = folly::parseJson(std::string(std::istreambuf_iterator<char>(statusFile), {}));
  ASSERT_EQ(status["succeeded"].size(), 2u);
  EXPECT_EQ(status["succeeded"][0]["numChunks"].asInt(), ids_.size());
  EXPECT_EQ(status["succeeded"][1]["numChunks"].asInt(), 0);
}

TEST_F(TestDumpChunkMeta, PageFailureDoesNotPublishPartialTarget) {
  storage_->failAfterFirstPage = true;
  ASSERT_ERROR(run(), StatusCode::kIOError);
  EXPECT_FALSE(boost::filesystem::exists(output_ / "1-101.parquet"));
}

TEST_F(TestDumpChunkMeta, EndSetsInclusiveFirstCursorForEachTarget) {
  ASSERT_OK(run(1, "0x80-00"));
  const std::vector<std::pair<flat::TargetId, ChunkId>> expectedRequests{{kFirst, ids_[3]},
                                                                         {kFirst, ids_[4]},
                                                                         {kSecond, ids_[3]}};
  EXPECT_EQ(storage_->pageRequests, expectedRequests);
  auto file = parquet::ParquetFileReader::OpenFile((output_ / "1-101.parquet").string());
  EXPECT_EQ(file->metadata()->num_rows(), 2);
  std::ifstream statusFile(output_ / "dump-status-0-of-1.json");
  const auto status = folly::parseJson(std::string(std::istreambuf_iterator<char>(statusFile), {}));
  EXPECT_EQ(status["end"].asString(), "8000");
}

TEST_F(TestDumpChunkMeta, EndRequiresPagination) {
  ASSERT_ERROR(run(0, "0F"), CliCode::kWrongUsage);
  EXPECT_TRUE(storage_->pageRequests.empty());
}

TEST_F(TestDumpChunkMeta, InvalidEndDoesNotStartScan) {
  ASSERT_ERROR(run(1, "ABC"), CliCode::kWrongUsage);
  EXPECT_TRUE(storage_->pageRequests.empty());
}

TEST_F(TestDumpChunkMeta, MixedVersionReplicasWriteAllRows) {
  storage_->legacySecondReplica = true;
  ASSERT_OK(run());
  EXPECT_EQ(storage_->pageRequests.size(), ids_.size() + 1);
  for (const auto &name : {"1-101.parquet", "1-102.parquet"}) {
    auto file = parquet::ParquetFileReader::OpenFile((output_ / name).string());
    EXPECT_EQ(file->metadata()->num_rows(), ids_.size());
  }
}

TEST_F(TestDumpChunkMeta, ZeroBatchSizeReadsEachReplicaInOneRequest) {
  ASSERT_OK(run(0));
  EXPECT_EQ(storage_->pageRequests.size(), 2u);
  auto file = parquet::ParquetFileReader::OpenFile((output_ / "1-101.parquet").string());
  EXPECT_EQ(file->metadata()->num_rows(), ids_.size());
}

}  // namespace
}  // namespace hf3fs::client::cli::tests
