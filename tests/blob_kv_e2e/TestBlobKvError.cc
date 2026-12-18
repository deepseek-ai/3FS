#include <folly/executors/GlobalExecutor.h>
#include <folly/experimental/coro/Collect.h>

#include "tests/blob_kv_e2e/BlobKvE2EFixture.h"

namespace hf3fs::testing {

using BlobKvE2ETest = BlobKvE2EFixture;

TEST_F(BlobKvE2ETest, ValueTooLarge) {
  uint8_t byte = 0;
  blob_kv::PutReq req{.key = "huge", .data = &byte, .size = bkvConfig_.max_value_size() + 1};
  auto results = putAll({&req, 1});
  ASSERT_EQ(results.size(), 1u);
  EXPECT_TRUE(results[0].hasError()) << "should reject value exceeding max_value_size";
}

TEST_F(BlobKvE2ETest, ConcurrentPutSameKey) {
  std::vector<uint8_t> dataA(512, 0xAA);
  std::vector<uint8_t> dataB(768, 0xBB);

  auto write = [&](const std::vector<uint8_t> &data, std::string writer) -> folly::coro::Task<Result<blob_kv::PutRsp>> {
    blob_kv::PutReq req{.key = "race_key", .data = data.data(), .size = data.size(), .tags = {{"writer", writer}}};
    auto results = co_await bkvClient_->batchPut(table_, {&req, 1}, true, std::nullopt);
    co_return std::move(results[0]);
  };

  auto [resA, resB] = folly::coro::blockingWait(folly::coro::collectAll(write(dataA, "a"), write(dataB, "b")));
  ASSERT_OK(resA);
  ASSERT_OK(resB);

  auto getResult = get("race_key");
  ASSERT_OK(getResult);
  ASSERT_TRUE(getResult->has_value());
  ASSERT_TRUE((*getResult)->data == dataA || (*getResult)->data == dataB)
      << "concurrent writes must publish one complete value";
  ASSERT_EQ((*getResult)->meta.tags.count("writer"), 1u);
  EXPECT_EQ((*getResult)->meta.tags.at("writer"), (*getResult)->data == dataA ? "a" : "b");

  const auto &replacement = (*getResult)->data == dataA ? dataB : dataA;
  ASSERT_OK(put("race_key", replacement));
  auto replaced = get("race_key");
  ASSERT_OK(replaced);
  ASSERT_TRUE(replaced->has_value());
  EXPECT_EQ((*replaced)->data, replacement);
  EXPECT_TRUE((*replaced)->meta.tags.empty());
}

TEST_F(BlobKvE2ETest, BatchCountLimitsAreEnforced) {
  auto config = bkvClientConfig_.clone();
  config.set_max_batch_put_count(1);
  config.set_max_batch_get_count(1);
  config.set_max_batch_get_meta_count(2);
  auto limited = startClient(bkvConfig_, config);
  ASSERT_OK(limited);

  uint8_t byte = 0;
  blob_kv::PutReq putReqs[2] = {
      {.key = "batch-count-put-a", .data = &byte, .size = 1},
      {.key = "batch-count-put-b", .data = &byte, .size = 1},
  };
  auto putResults = folly::coro::blockingWait((*limited)->batchPut(table_, putReqs, true, std::nullopt));
  ASSERT_EQ(putResults.size(), 2u);
  ASSERT_ERROR(putResults[0], StatusCode::kInvalidArg);
  ASSERT_ERROR(putResults[1], StatusCode::kInvalidArg);

  blob_kv::GetReq getReqs[2] = {{.key = "batch-count-get-a"}, {.key = "batch-count-get-b"}};
  auto getResults = folly::coro::blockingWait((*limited)->batchGet(table_, getReqs, false, std::nullopt));
  ASSERT_EQ(getResults.size(), 2u);
  ASSERT_ERROR(getResults[0], StatusCode::kInvalidArg);
  ASSERT_ERROR(getResults[1], StatusCode::kInvalidArg);

  // Meta-only gets have their own, larger limit.
  auto metaResults = folly::coro::blockingWait((*limited)->batchGet(table_, getReqs, true, std::nullopt));
  ASSERT_EQ(metaResults.size(), 2u);
  for (const auto &result : metaResults) {
    ASSERT_OK(result);
    EXPECT_FALSE(result->has_value());
  }
  blob_kv::GetReq tooMany[3] = {{.key = "a"}, {.key = "b"}, {.key = "c"}};
  auto rejected = folly::coro::blockingWait((*limited)->batchGet(table_, tooMany, true, std::nullopt));
  ASSERT_EQ(rejected.size(), 3u);
  for (const auto &result : rejected) ASSERT_ERROR(result, StatusCode::kInvalidArg);
}

TEST_F(BlobKvE2ETest, RejectsSharedStoreClientId) {
  auto &mgmtdClient = *fsClient_->mgmtd_client();
  auto clientId = ClientId::random();
  blob_kv::Client
      invalid(clientId, clientId, bkvConfig_, bkvClientConfig_, keyStoreCfg_, mgmtdClient, chunkStoreCfg_, mgmtdClient);
  ASSERT_ERROR(invalid.start(folly::getGlobalCPUExecutor()), StatusCode::kInvalidArg);
}

TEST_F(BlobKvE2ETest, BatchByteLimitsAreEnforced) {
  const uint64_t limit = bkvConfig_.chunkDataCapacity();
  auto table = bkvConfig_.clone();
  table.set_max_value_size(limit);
  auto config = bkvClientConfig_.clone();
  config.set_max_batch_put_bytes(limit);
  config.set_max_batch_get_bytes(limit);
  auto limited = startClient(table, config);
  ASSERT_OK(limited);

  const size_t valueSize = limit / 2 + 1;
  std::vector<uint8_t> dataA(valueSize, 0xD1);
  std::vector<uint8_t> dataB(valueSize, 0xD2);
  blob_kv::PutReq putReqs[2] = {
      {.key = "batch-bytes-put-a", .data = dataA.data(), .size = dataA.size()},
      {.key = "batch-bytes-put-b", .data = dataB.data(), .size = dataB.size()},
  };
  auto putResults = folly::coro::blockingWait((*limited)->batchPut(table_, putReqs, true, std::nullopt));
  ASSERT_EQ(putResults.size(), 2u);
  ASSERT_ERROR(putResults[0], StatusCode::kInvalidArg);
  ASSERT_ERROR(putResults[1], StatusCode::kInvalidArg);

  ASSERT_OK(put("batch-bytes-get-a", dataA));
  ASSERT_OK(put("batch-bytes-get-b", dataB));
  blob_kv::GetReq getReqs[2] = {{.key = "batch-bytes-get-a"}, {.key = "batch-bytes-get-b"}};
  auto getResults = folly::coro::blockingWait((*limited)->batchGet(table_, getReqs, false, std::nullopt));
  ASSERT_EQ(getResults.size(), 2u);
  ASSERT_ERROR(getResults[0], StatusCode::kInvalidArg);
  ASSERT_ERROR(getResults[1], StatusCode::kInvalidArg);
}

}  // namespace hf3fs::testing
