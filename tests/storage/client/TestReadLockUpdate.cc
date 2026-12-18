#include <algorithm>
#include <array>
#include <folly/experimental/coro/BlockingWait.h>
#include <span>
#include <string_view>
#include <vector>

#include "client/storage/StorageClientImpl.h"
#include "client/storage/StorageClientTxn.h"
#include "tests/GtestHelpers.h"
#include "tests/common/net/ib/SetupIB.h"
#include "tests/lib/UnitTestFabric.h"

namespace hf3fs::storage::client {
namespace {

using namespace hf3fs::test;

TEST(TestReadLockUpdateFactory, TransactionClientOwnsConditionAndCountsInlineBytes) {
  StorageClient::Config config;
  FakeMgmtdClient mgmtd(std::make_shared<flat::RoutingInfo>());
  txn::StorageClientTxn client(ClientId::random(), config, *mgmtd.asCommon());
  int context = 0;
  std::vector<UpdateOp> ops;
  const std::vector<uint8_t> expected{0, 0x80, 0xff, 0, 0x42};
  {
    auto source = expected;
    ETag tag = "expected-tag";
    ops.push_back(
        client.createReadLockUpdate(ChainId(1), ChunkId(1, 1), tag, source, UpdateFlags::FromBlobClient, &context));
    std::fill(source.begin(), source.end(), 0x17);
    tag = "changed-tag";
  }
  // Reallocation moves the operation after its caller-owned source has been destroyed.
  ops.reserve(ops.capacity() + 1);
  ops.push_back(client.createReadLockUpdate(ChainId(1), ChunkId(1, 2)));
  const auto &op = ops.front();
  EXPECT_EQ(op.expectedTag, "expected-tag");
  EXPECT_TRUE(std::ranges::equal(op.expectedInlineData(), expected));
  EXPECT_EQ(op.userCtx, &context);
  EXPECT_EQ(op.length, 0);
  EXPECT_EQ(op.dataLen(), expected.size());
  EXPECT_TRUE(ops.back().expectedInlineData().empty());
  EXPECT_EQ(ops.back().dataLen(), 0);
  auto multi = client.createMultiUpdateIO(ops);
  EXPECT_EQ(multi.dataLen(), expected.size());
}

TEST(TestReadLockUpdateFactory, InlineConditionHonorsMaximumBatchBytes) {
  StorageClient::Config config;
  config.traffic_control().write().set_max_batch_bytes(3);
  FakeMgmtdClient mgmtd(std::make_shared<flat::RoutingInfo>());
  StorageClientImpl client(ClientId::random(), config, *mgmtd.asCommon());
  const std::array<uint8_t, 4> expected{0, 1, 2, 3};
  auto op = client.createReadLockUpdate(ChainId(1), ChunkId(1, 1), "", expected);
  auto multi = client.createMultiUpdateIO({&op, 1});
  std::vector<MultiUpdateIO *> failed;
  // Validation must reject the copied inline bytes locally, before consulting routing or sending RPCs.
  ASSERT_OK(folly::coro::blockingWait(client.batchMultiUpdate({&multi, 1}, {}, {}, &failed)));
  EXPECT_EQ(op.statusCode(), StorageClientCode::kInvalidArg);
  EXPECT_EQ(multi.statusCode(), StorageClientCode::kInvalidArg);
  ASSERT_EQ(failed.size(), 1);
  EXPECT_EQ(failed.front(), &multi);
}

class TestReadLockUpdate : public UnitTestFabric, public ::testing::TestWithParam<uint32_t> {
 protected:
  TestReadLockUpdate()
      : UnitTestFabric(SystemSetupConfig{4_KB, 1, GetParam(), GetParam(), {folly::fs::temp_directory_path()}}) {}

  void SetUp() override {
    net::test::SetupIB::SetUpTestSuite();
    ASSERT_TRUE(setUpStorageSystem());
    clientConfig_.retry().set_init_wait_time(10_ms);
    clientConfig_.retry().set_max_wait_time(50_ms);
    clientConfig_.retry().set_max_retry_time(5_s);
  }

  void TearDown() override { tearDownStorageSystem(); }

  StorageClientImpl &client() { return dynamic_cast<StorageClientImpl &>(*storageClient_); }

  void execute(std::span<UpdateOp> ops, status_code_t expectedCode = StatusCode::kOK) {
    auto multi = client().createMultiUpdateIO(ops);
    std::vector<MultiUpdateIO *> failed;
    WriteOptions options;
    options.set_enableChecksum(true);
    ASSERT_OK(folly::coro::blockingWait(client().batchMultiUpdate({&multi, 1}, {}, options, &failed)));
    ASSERT_EQ(multi.statusCode(), expectedCode) << multi.status().describe();
    ASSERT_EQ(failed.size(), expectedCode == StatusCode::kOK ? 0 : 1);
    if (!failed.empty()) EXPECT_EQ(failed.front(), &multi);
    for (const auto &op : ops) {
      EXPECT_EQ(op.statusCode(), expectedCode) << op.status().describe();
    }
  }

  void put(ChunkId id, std::vector<uint8_t> &data, UpdateFlags flags = UpdateFlags::InlineChunk) {
    auto op = client().createWriteUpdate(firstChainId_,
                                         id,
                                         0,
                                         data.size(),
                                         setupConfig_.chunk_size(),
                                         data.data(),
                                         nullptr,
                                         flags,
                                         "",
                                         "guard-tag");
    ASSERT_NO_FATAL_FAILURE(execute({&op, 1}));
  }

  void expectData(ChunkId id, const std::vector<uint8_t> &expected) {
    for (uint32_t target = 0; target < GetParam(); ++target) {
      SCOPED_TRACE(target);
      ReadOptions options;
      options.targetSelection().set_mode(TargetSelectionMode::ManualMode);
      options.targetSelection().set_targetIndex(target);
      std::vector<uint8_t> actual(expected.size());
      auto result = readFromChunk(firstChainId_, id, actual, 0, actual.size(), options);
      ASSERT_OK(result.lengthInfo);
      EXPECT_EQ(*result.lengthInfo, expected.size());
      EXPECT_EQ(actual, expected);
    }
  }
};

TEST_P(TestReadLockUpdate, OwnedConditionsSurviveMovesAndMixedUpdates) {
  const ChunkId guard(11, 1);
  const ChunkId destination(11, 2);
  const ChunkId missing(11, 3);
  std::vector<uint8_t> guardedData{0, 0x80, 0xff, 0, 0x42};
  ASSERT_NO_FATAL_FAILURE(put(guard, guardedData));
  std::vector<uint8_t> writtenData(64, 0x35);
  int context = 0;
  for (bool withTag : {false, true}) {
    for (bool withData : {false, true}) {
      SCOPED_TRACE(fmt::format("withTag={} withData={}", withTag, withData));
      std::vector<UpdateOp> ops;
      ops.push_back(client().createWriteUpdate(firstChainId_,
                                               destination,
                                               0,
                                               writtenData.size(),
                                               setupConfig_.chunk_size(),
                                               writtenData.data(),
                                               nullptr,
                                               UpdateFlags::InlineChunk));
      {
        auto source = withData ? guardedData : std::vector<uint8_t>{};
        auto op = client().createReadLockUpdate(firstChainId_,
                                                guard,
                                                withTag ? "guard-tag" : "",
                                                source,
                                                UpdateFlags::FromBlobClient,
                                                &context);
        std::fill(source.begin(), source.end(), 0x23);
        ops.push_back(std::move(op));
      }
      ops.reserve(ops.capacity() + 1);
      ASSERT_NO_FATAL_FAILURE(execute(ops));
      EXPECT_EQ(ops[0].resultLen(), writtenData.size());
      EXPECT_EQ(ops[1].resultLen(), 0);
      EXPECT_EQ(ops[1].result.updateVer, ChunkVer{});
      EXPECT_EQ(ops[1].result.commitVer, ChunkVer{});
      EXPECT_EQ(ops[1].checksum, ChecksumInfo{});
      EXPECT_EQ(ops[1].userCtx, &context);
      EXPECT_EQ(ops[1].dataLen(), withData ? guardedData.size() : 0);
      ASSERT_NO_FATAL_FAILURE(expectData(guard, guardedData));
      ASSERT_NO_FATAL_FAILURE(expectData(destination, writtenData));
      ++writtenData.front();
    }
  }
  auto op = client().createReadLockUpdate(firstChainId_, missing);
  ASSERT_NO_FATAL_FAILURE(execute({&op, 1}));
  EXPECT_EQ(op.resultLen(), 0);
  std::vector<uint8_t> actual(1);
  ASSERT_ERROR(readFromChunk(firstChainId_, missing, actual).lengthInfo, StorageClientCode::kChunkNotFound);
}

TEST_P(TestReadLockUpdate, FailedConditionsRejectWritesAndPreserveClientErrors) {
  const ChunkId inlineGuard(12, 1);
  const ChunkId diskGuard(12, 2);
  const ChunkId missing(12, 3);
  const ChunkId destination(12, 4);
  std::vector<uint8_t> guardedData{0, 0x80, 0xff, 0, 0x42};
  std::vector<uint8_t> originalData(64, 0x35);
  std::vector<uint8_t> replacement(64, 0x71);
  ASSERT_NO_FATAL_FAILURE(put(inlineGuard, guardedData));
  ASSERT_NO_FATAL_FAILURE(put(diskGuard, guardedData, {}));
  ASSERT_NO_FATAL_FAILURE(put(destination, originalData));
  auto different = guardedData;
  different.back() ^= 0xff;
  auto shorter = guardedData;
  shorter.pop_back();
  struct Condition {
    const char *name;
    ChunkId chunk;
    ETag tag;
    std::vector<uint8_t> data;
    UpdateFlags flags;
    status_code_t expectedCode;
  };
  const std::vector<Condition> conditions{
      {"bytes", inlineGuard, "guard-tag", different, {}, StorageClientCode::kChunkDataMismatch},
      {"length", inlineGuard, "guard-tag", shorter, {}, StorageClientCode::kChunkDataMismatch},
      {"etag", inlineGuard, "wrong-tag", guardedData, {}, StorageClientCode::kChunkETagMismatch},
      {"not-inline", diskGuard, "guard-tag", guardedData, {}, StorageClientCode::kInvalidArg},
      {"missing-data", missing, "", guardedData, {}, StorageClientCode::kChunkNotFound},
      {"missing-etag", missing, "guard-tag", {}, {}, StorageClientCode::kChunkNotFound},
      {"write-flags", inlineGuard, "", {}, UpdateFlags::InlineChunk, StorageClientCode::kInvalidArg},
  };
  for (const auto &condition : conditions) {
    SCOPED_TRACE(condition.name);
    std::array<UpdateOp, 2> ops{
        client().createWriteUpdate(firstChainId_,
                                   destination,
                                   0,
                                   replacement.size(),
                                   setupConfig_.chunk_size(),
                                   replacement.data(),
                                   nullptr,
                                   UpdateFlags::InlineChunk),
        client().createReadLockUpdate(firstChainId_, condition.chunk, condition.tag, condition.data, condition.flags),
    };
    ASSERT_NO_FATAL_FAILURE(execute(ops, condition.expectedCode));
    if (condition.flags == UpdateFlags::InlineChunk) {
      EXPECT_NE(ops[1].status().message().find("READ_LOCK"), std::string_view::npos);
      EXPECT_NE(ops[1].status().message().find("flags"), std::string_view::npos);
    }
    ASSERT_NO_FATAL_FAILURE(expectData(destination, originalData));
  }
  ASSERT_NO_FATAL_FAILURE(expectData(inlineGuard, guardedData));
  ASSERT_NO_FATAL_FAILURE(expectData(diskGuard, guardedData));
}

TEST_P(TestReadLockUpdate, InlineConditionWorksBesideRdmaWriteWithChecksums) {
  const ChunkId guard(13, 1);
  const ChunkId destination(13, 2);
  std::vector<uint8_t> guardedData{0, 0x80, 0xff, 0, 0x42};
  ASSERT_NO_FATAL_FAILURE(put(guard, guardedData));
  clientConfig_.set_max_inline_write_bytes(0);
  clientConfig_.set_offload_checksum_computation(true);
  ASSERT_EQ(clientConfig_.chunk_checksum_type(), ChecksumType::CRC32C);
  std::vector<uint8_t> writtenData(setupConfig_.chunk_size(), 0x63);
  auto registration = client().registerIOBuffer(writtenData.data(), writtenData.size());
  ASSERT_OK(registration);
  auto buffer = std::move(*registration);
  std::array<UpdateOp, 2> ops{
      client().createWriteUpdate(firstChainId_,
                                 destination,
                                 0,
                                 writtenData.size(),
                                 setupConfig_.chunk_size(),
                                 writtenData.data(),
                                 &buffer),
      client().createReadLockUpdate(firstChainId_, guard, "guard-tag", guardedData),
  };
  ASSERT_NO_FATAL_FAILURE(execute(ops));
  EXPECT_FALSE(ops[0].inlineXmit);
  EXPECT_TRUE(ops[1].inlineXmit);
  EXPECT_EQ(ops[0].checksum.type, ChecksumType::CRC32C);
  EXPECT_EQ(ops[1].checksum, ChecksumInfo{});
  EXPECT_EQ(ops[1].resultLen(), 0);
  ASSERT_NO_FATAL_FAILURE(expectData(destination, writtenData));
  ASSERT_NO_FATAL_FAILURE(expectData(guard, guardedData));
}

INSTANTIATE_TEST_SUITE_P(StorageSubsystem, TestReadLockUpdate, ::testing::Values(1U, 3U));

}  // namespace
}  // namespace hf3fs::storage::client
