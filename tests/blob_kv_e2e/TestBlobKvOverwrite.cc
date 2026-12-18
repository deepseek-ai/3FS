#include <array>

#include "client/blob_kv/Metrics.h"
#include "tests/blob_kv_e2e/BlobKvE2EFixture.h"

namespace hf3fs::testing {

using BlobKvE2ETest = BlobKvE2EFixture;

TEST_F(BlobKvE2ETest, PutOverwrite_SequentialWritesReplaceValue) {
  std::vector<uint8_t> data1(256, 0x11);
  std::vector<uint8_t> data2(512, 0x22);

  ASSERT_OK(put("overwrite_key", data1));
  auto original = getMeta("overwrite_key");
  ASSERT_OK(original);
  ASSERT_TRUE(original->has_value());
  ASSERT_EQ((*original)->meta.locations.size(), 1u);

  ASSERT_OK(put("overwrite_key", data2));

  auto getResult = get("overwrite_key");
  ASSERT_OK(getResult);
  ASSERT_TRUE(getResult->has_value());
  EXPECT_EQ((*getResult)->data, data2);
  ASSERT_EQ((*getResult)->meta.locations.size(), 1u);
  EXPECT_NE((*getResult)->meta.locations[0].chunkUuid, (*original)->meta.locations[0].chunkUuid);
  EXPECT_EQ(static_cast<uint64_t>((*getResult)->meta.locations[0].size), data2.size());
  EXPECT_GE((*getResult)->meta.createTimestampUs, (*original)->meta.createTimestampUs);
}

TEST_F(BlobKvE2ETest, PutIfAbsent_RejectsExistingValuesOfEveryShape) {
  const std::array<size_t, 3> sizes{0, 128, bkvConfig_.chunkDataCapacity() + 1};
  for (size_t i = 0; i < sizes.size(); ++i) {
    SCOPED_TRACE(i);
    const auto key = "put-if-absent-shape-" + std::to_string(i);
    std::vector<uint8_t> original(sizes[i], 0x31);
    ASSERT_OK(putIfAbsent(key, original));
    for (auto size : sizes) {
      std::vector<uint8_t> replacement(size, 0x42);
      auto rejected = putIfAbsent(key, replacement);
      ASSERT_TRUE(rejected.hasError());
      EXPECT_EQ(rejected.error().code(), StorageClientCode::kChunkAlreadyExists);
      auto read = get(key);
      ASSERT_OK(read);
      ASSERT_TRUE(read->has_value());
      EXPECT_EQ((*read)->data, original);
    }
    ASSERT_OK(del(key));
    ASSERT_OK(putIfAbsent(key, original));
  }
}

TEST_F(BlobKvE2ETest, PutIfAbsent_DuplicateKeysUseLastOccurrence) {
  const std::array<size_t, 3> sizes{0, 128, bkvConfig_.chunkDataCapacity() + 1};
  for (size_t i = 0; i < sizes.size(); ++i) {
    SCOPED_TRACE(i);
    const auto key = "put-if-absent-duplicate-" + std::to_string(i);
    std::array<std::vector<uint8_t>, 2> values;
    std::array<blob_kv::PutReq, 2> reqs;
    for (size_t j = 0; j < reqs.size(); ++j) {
      values[j].assign(sizes[i], static_cast<uint8_t>(0x50 + j));
      reqs[j] = {.key = key,
                 .data = values[j].data(),
                 .size = values[j].size(),
                 .tags = {{"writer", std::to_string(j)}}};
    }
    auto results = folly::coro::blockingWait(bkvClient_->batchPut(table_, reqs, false, std::nullopt));
    ASSERT_EQ(results.size(), reqs.size());
    ASSERT_OK(results[0]);
    ASSERT_OK(results[1]);
    const size_t winner = 1;
    auto read = get(key);
    ASSERT_OK(read);
    ASSERT_TRUE(read->has_value());
    EXPECT_EQ((*read)->data, values[winner]);
    EXPECT_EQ((*read)->meta.tags, reqs[winner].tags);
    results = folly::coro::blockingWait(bkvClient_->batchPut(table_, reqs, false, std::nullopt));
    for (const auto &result : results) {
      ASSERT_FALSE(result);
      EXPECT_EQ(result.error().code(), StorageClientCode::kChunkAlreadyExists);
    }
  }
}

TEST_F(BlobKvE2ETest, PutOverwrite_SameValueReplacesTags) {
  const std::string key = "overwrite-same-value-tags";
  std::vector<uint8_t> data(128, 0xBB);
  blob_kv::PutReq req{.key = key,
                      .data = data.data(),
                      .size = data.size(),
                      .tags = {{"old", "removed"}, {"version", "one"}}};
  auto first = putAll({&req, 1});
  ASSERT_EQ(first.size(), 1u);
  ASSERT_OK(first[0]);

  req.tags = {{"version", "two"}};
  auto second = putAll({&req, 1});
  ASSERT_EQ(second.size(), 1u);
  ASSERT_OK(second[0]);
  auto read = get(key);
  ASSERT_OK(read);
  ASSERT_TRUE(read->has_value());
  EXPECT_EQ((*read)->data, data);
  EXPECT_EQ((*read)->meta.tags, req.tags);

  ASSERT_OK(put(key, data));
  auto withoutTags = get(key);
  ASSERT_OK(withoutTags);
  ASSERT_TRUE(withoutTags->has_value());
  EXPECT_EQ((*withoutTags)->data, data);
  EXPECT_TRUE((*withoutTags)->meta.tags.empty());
}

TEST_F(BlobKvE2ETest, PutOverwrite_EmptyValueTransitions) {
  const std::string key = "overwrite-empty-transitions";
  const std::array<size_t, 5> sizes{0, 0, 256, 0, 128};
  for (size_t i = 0; i < sizes.size(); ++i) {
    SCOPED_TRACE(i);
    std::vector<uint8_t> data(sizes[i], static_cast<uint8_t>(0xC0 + i));
    blob_kv::PutReq req{.key = key, .data = data.data(), .size = data.size(), .tags = {{"version", std::to_string(i)}}};
    auto results = putAll({&req, 1});
    ASSERT_EQ(results.size(), 1u);
    ASSERT_OK(results[0]);

    auto read = get(key);
    ASSERT_OK(read);
    ASSERT_TRUE(read->has_value()) << "a zero-length value is still present";
    EXPECT_EQ((*read)->data, data);
    EXPECT_EQ((*read)->meta.tags, req.tags);
    EXPECT_EQ((*read)->meta.locations.size(), data.empty() ? 0u : 1u);
    if (data.empty()) EXPECT_EQ((*read)->meta.crc32, 0u);
  }
}

TEST_F(BlobKvE2ETest, PutOverwrite_MultipartTransitions) {
  const std::string key = "overwrite-multipart-transitions";
  const size_t capacity = bkvConfig_.chunkDataCapacity();
  const std::array<size_t, 6> sizes{128, capacity + 4096, capacity + 8192, 64, 0, capacity + 1024};
  for (size_t i = 0; i < sizes.size(); ++i) {
    SCOPED_TRACE(i);
    std::vector<uint8_t> data(sizes[i]);
    for (size_t j = 0; j < data.size(); ++j) data[j] = static_cast<uint8_t>(j * 31 + i);
    blob_kv::PutReq req{.key = key, .data = data.data(), .size = data.size(), .tags = {{"version", std::to_string(i)}}};
    auto results = putAll({&req, 1});
    ASSERT_EQ(results.size(), 1u);
    ASSERT_OK(results[0]);

    auto read = get(key);
    ASSERT_OK(read);
    ASSERT_TRUE(read->has_value());
    EXPECT_EQ((*read)->data, data);
    EXPECT_EQ((*read)->meta.tags, req.tags);
    EXPECT_EQ((*read)->meta.locations.size(), (data.size() + capacity - 1) / capacity);
    uint64_t totalSize = 0;
    for (const auto &location : (*read)->meta.locations) totalSize += static_cast<uint64_t>(location.size);
    EXPECT_EQ(totalSize, data.size()) << "replacement must not retain locations from the previous value";
  }
}

TEST_F(BlobKvE2ETest, PutOverwrite_DuplicateKeysInBatchPublishCompleteValue) {
  const size_t capacity = bkvConfig_.chunkDataCapacity();
  struct Case {
    std::string key;
    std::array<size_t, 3> sizes;
  };
  const std::array<Case, 4> cases{{
      {"duplicate-packed-batch", {128, 256, 64}},
      {"duplicate-multipart-batch", {capacity + 1, capacity + 1024, capacity + 4096}},
      {"duplicate-mixed-batch", {0, 128, capacity + 1}},
      {"duplicate-empty-last", {capacity + 1, 128, 0}},
  }};
  for (const auto &testCase : cases) {
    SCOPED_TRACE(testCase.key);
    std::array<std::vector<uint8_t>, 3> values;
    std::array<blob_kv::PutReq, 4> reqs;
    for (size_t i = 0; i < values.size(); ++i) {
      values[i].assign(testCase.sizes[i], static_cast<uint8_t>(0xD0 + i));
      reqs[i] = blob_kv::PutReq{.key = testCase.key,
                                .data = values[i].data(),
                                .size = values[i].size(),
                                .tags = {{"writer", std::to_string(i)}}};
    }
    std::vector<uint8_t> sibling(96, 0xE1);
    reqs.back() = blob_kv::PutReq{.key = testCase.key + "-sibling", .data = sibling.data(), .size = sibling.size()};
    const auto metricTags = blob_kv::tableMetricTag(table_, "put");
    std::vector<monitor::Sample> samples;
    blob_kv::data_bytes.getRecoderWithTag(metricTags)->collect(samples);
    samples.clear();
    auto results = putAll(reqs);
    ASSERT_EQ(results.size(), reqs.size());
    for (const auto &result : results) ASSERT_OK(result);

    auto read = get(testCase.key);
    ASSERT_OK(read);
    ASSERT_TRUE(read->has_value());
    const size_t winner = values.size() - 1;
    blob_kv::data_bytes.getRecoderWithTag(metricTags)->collect(samples);
    ASSERT_EQ(samples.size(), 1);
    EXPECT_EQ(samples.front().number(), values[winner].size() + sibling.size());
    EXPECT_EQ((*read)->data, values[winner]);
    EXPECT_EQ((*read)->meta.tags, reqs[winner].tags);
    EXPECT_EQ((*read)->meta.locations.size(), (values[winner].size() + capacity - 1) / capacity);
    EXPECT_GT((*read)->meta.createTimestampUs, 0u);

    auto siblingRead = get(reqs.back().key);
    ASSERT_OK(siblingRead);
    ASSERT_TRUE(siblingRead->has_value());
    EXPECT_EQ((*siblingRead)->data, sibling);
  }
}

}  // namespace hf3fs::testing
