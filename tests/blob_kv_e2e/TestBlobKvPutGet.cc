#include "tests/blob_kv_e2e/BlobKvE2EFixture.h"

namespace hf3fs::testing {

using BlobKvE2ETest = BlobKvE2EFixture;

TEST_F(BlobKvE2ETest, PutThenGet_OwnsTableUuid) {
  std::vector<uint8_t> data(4096, 0xBC);
  blob_kv::PutReq putReq{.key = "uuid-table-key", .data = data.data(), .size = data.size()};
  auto write = [&] {
    auto local = table_;
    return bkvClient_->batchPut(local, {&putReq, 1}, true, std::nullopt);
  }();
  // The caller's UUID has gone out of scope before this lazy task starts.
  auto putResults = folly::coro::blockingWait(std::move(write));
  ASSERT_EQ(putResults.size(), 1u);
  ASSERT_OK(putResults[0]);

  auto getResult = get(putReq.key);
  ASSERT_OK(getResult);
  ASSERT_TRUE(getResult->has_value());
  EXPECT_EQ((*getResult)->data, data);
}

TEST_F(BlobKvE2ETest, PutThenGet_BatchSpansChunks) {
  // 200 keys × 100KiB = 20MiB total → at least 2 chunks (chunkDataCapacity ≈ 16MiB - 128KiB)
  constexpr size_t kNumKeys = 200;
  constexpr size_t kValueSize = 100_KB;
  std::vector<blob_kv::PutReq> putReqs;
  std::vector<blob_kv::GetReq> getReqs;
  std::vector<std::vector<uint8_t>> datas;
  datas.reserve(kNumKeys);
  for (size_t i = 0; i < kNumKeys; i++) {
    datas.emplace_back(kValueSize, static_cast<uint8_t>(i & 0xFF));
    const auto key = "multi_chunk_" + std::to_string(i);
    putReqs.push_back({.key = key, .data = datas.back().data(), .size = datas.back().size()});
    getReqs.push_back({.key = key});
  }

  auto putResults = putAll(putReqs);
  ASSERT_EQ(putResults.size(), kNumKeys);
  for (size_t i = 0; i < kNumKeys; i++) ASSERT_OK(putResults[i]);

  auto getResults = getAll(getReqs);
  ASSERT_EQ(getResults.size(), kNumKeys);
  for (size_t i = 0; i < kNumKeys; i++) {
    ASSERT_OK(getResults[i]);
    ASSERT_TRUE(getResults[i]->has_value()) << "key multi_chunk_" << i << " should exist";
    EXPECT_EQ((*getResults[i])->data, datas[i]) << "data mismatch at key " << i;
  }
}

TEST_F(BlobKvE2ETest, PutThenGet_LargeValue) {
  std::vector<uint8_t> data(16_MB - 256_KB, 0xCD);
  ASSERT_OK(put("large_key", data));

  auto getResult = get("large_key");
  ASSERT_OK(getResult);
  ASSERT_TRUE(getResult->has_value()) << "large key should exist";
  EXPECT_EQ((*getResult)->data, data);
}

TEST_F(BlobKvE2ETest, PutThenGet_MixedPackedAndMultipartBatch) {
  std::vector<uint8_t> smallA(1024, 0xA1);
  std::vector<uint8_t> largeA(static_cast<size_t>(bkvConfig_.chunkDataCapacity()) + 4096, 0xB2);
  std::vector<uint8_t> smallB(2048, 0xC3);
  std::vector<uint8_t> largeB(static_cast<size_t>(bkvConfig_.chunkDataCapacity()) + 1024, 0xD4);

  // Interleave the large requests with the small ones: planPack must route each
  // to dedicated part chunks without poisoning or sealing the normal packed
  // chunk under construction.
  const blob_kv::PutReq putReqs[] = {
      {.key = "mixed-packed-a", .data = smallA.data(), .size = smallA.size()},
      {.key = "mixed-multipart-a", .data = largeA.data(), .size = largeA.size()},
      {.key = "mixed-packed-b", .data = smallB.data(), .size = smallB.size()},
      {.key = "mixed-multipart-b", .data = largeB.data(), .size = largeB.size()},
  };
  auto putResults = putAll(putReqs);
  ASSERT_EQ(putResults.size(), std::size(putReqs));
  for (size_t i = 0; i < putResults.size(); ++i) ASSERT_OK(putResults[i]);

  const blob_kv::GetReq getReqs[] = {
      {.key = "mixed-packed-a"},
      {.key = "mixed-multipart-a"},
      {.key = "mixed-packed-b"},
      {.key = "mixed-multipart-b"},
  };
  auto getResults = getAll(getReqs);
  ASSERT_EQ(getResults.size(), std::size(getReqs));
  for (size_t i = 0; i < getResults.size(); ++i) {
    ASSERT_OK(getResults[i]);
    ASSERT_TRUE(getResults[i]->has_value()) << "get[" << i << "] should exist";
  }

  EXPECT_EQ((*getResults[0])->data, smallA);
  EXPECT_EQ((*getResults[1])->data, largeA);
  EXPECT_EQ((*getResults[2])->data, smallB);
  EXPECT_EQ((*getResults[3])->data, largeB);
  ASSERT_EQ((*getResults[0])->meta.locations.size(), 1u);
  ASSERT_EQ((*getResults[1])->meta.locations.size(), 2u);
  ASSERT_EQ((*getResults[2])->meta.locations.size(), 1u);
  ASSERT_EQ((*getResults[3])->meta.locations.size(), 2u);
  EXPECT_EQ((*getResults[0])->meta.locations[0].chunkUuid, (*getResults[2])->meta.locations[0].chunkUuid)
      << "small requests around large requests should still share one packed chunk";
}

TEST_F(BlobKvE2ETest, PutThenGet_MixedPackedAndMultipartAcrossBufferRounds) {
  auto config = bkvClientConfig_.clone();
  config.set_chunk_buf_total(bkvConfig_.chunk_size());  // exactly one physical chunk buffer
  auto limited = startClient(bkvConfig_, config);
  ASSERT_OK(limited);

  std::vector<uint8_t> small(1024, 0xD4);
  std::vector<uint8_t> large(static_cast<size_t>(bkvConfig_.chunkDataCapacity()) + 4096, 0xE5);
  blob_kv::PutReq putReqs[2] = {
      {.key = "mixed-rounds-packed", .data = small.data(), .size = small.size()},
      {.key = "mixed-rounds-multipart", .data = large.data(), .size = large.size()},
  };
  auto putResults = folly::coro::blockingWait((*limited)->batchPut(table_, putReqs, true, std::nullopt));
  ASSERT_EQ(putResults.size(), 2u);
  ASSERT_OK(putResults[0]);
  ASSERT_OK(putResults[1]);

  blob_kv::GetReq getReqs[2] = {{.key = "mixed-rounds-packed"}, {.key = "mixed-rounds-multipart"}};
  auto getResults = folly::coro::blockingWait((*limited)->batchGet(table_, getReqs, false, std::nullopt));
  ASSERT_EQ(getResults.size(), 2u);
  ASSERT_TRUE(getResults[0].hasValue() && getResults[0]->has_value());
  ASSERT_TRUE(getResults[1].hasValue() && getResults[1]->has_value());
  EXPECT_EQ((*getResults[0])->data, small);
  EXPECT_EQ((*getResults[1])->data, large);
  EXPECT_EQ((*getResults[0])->meta.locations.size(), 1u);
  EXPECT_EQ((*getResults[1])->meta.locations.size(), 2u);
}

TEST_F(BlobKvE2ETest, PutThenGet_MetaOnly) {
  std::vector<uint8_t> data(2048, 0x77);
  ASSERT_OK(put("meta_key", data));

  auto getResult = getMeta("meta_key");
  ASSERT_OK(getResult);
  ASSERT_TRUE(getResult->has_value()) << "key should exist";
  EXPECT_TRUE((*getResult)->data.empty()) << "metaOnly read should not return data";
}

TEST_F(BlobKvE2ETest, GetNotFound) {
  auto getResult = get("nonexistent_key");
  ASSERT_OK(getResult);
  EXPECT_FALSE(getResult->has_value()) << "key should not exist";
}

}  // namespace hf3fs::testing
