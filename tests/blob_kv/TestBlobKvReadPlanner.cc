#include <array>
#include <gtest/gtest.h>

#include "client/blob_kv/ReadPlanner.h"
#include "common/serde/Serde.h"
#include "common/utils/Crc32c.h"

namespace hf3fs::blob_kv {
namespace {

TEST(BlobKvReadPlanner, OneLocationPerKeyPerChunk) {
  const TableConfig config;
  KeyRecord record;
  record.locations = {{.chunkUuid = Uuid::random().asString(), .offset = 0, .size = 16},
                      {.chunkUuid = Uuid::random().asString(), .offset = 0, .size = 32}};
  const auto check = [&] {
    return validateLocations(record, config.chunk_size(), config.max_value_size(), config.chunkDataCapacity());
  };
  ASSERT_TRUE(check());
  record.locations[1].chunkUuid = record.locations[0].chunkUuid;
  record.locations[1].offset = 16;  // Disjoint ranges still violate the one-member invariant.
  auto invalid = check();
  ASSERT_FALSE(invalid);
  EXPECT_EQ(invalid.error().code(), StatusCode::kDataCorruption);
}

TEST(BlobKvReadPlanner, TombstoneIsAbsentButEmptyValueIsPresent) {
  for (ReadPayloadMode mode :
       {ReadPayloadMode::kFullValues, ReadPayloadMode::kMetadataOnly, ReadPayloadMode::kInlineOnly}) {
    SCOPED_TRACE(static_cast<int>(mode));
    ClientConfig config;
    TableConfig table;
    std::array<GetReq, 3> reqs{{{.key = "deleted"}, {.key = "empty"}, {.key = "invalid"}}};
    GetResults results(reqs.size(), std::optional<GetRsp>{});
    auto batch = MetaReadBatch::build(Uuid::from(1, 0), reqs, kMaxKeyLen, results);
    std::array<KeyRecord, 3> records;
    records[0].tombstone = true;
    records[0].createTimestampUs = 200;
    records[1].tags["kind"] = "empty";
    records[2].tombstone = true;
    records[2].tags["invalid"] = "tombstone";
    std::array<KeyStore::ReadResult, 3> raw;
    for (size_t i = 0; i < records.size(); ++i) {
      auto serialized = serde::serialize(records[i]);
      raw[i].found = true;
      raw[i].data.assign(serialized.begin(), serialized.end());
    }
    auto prepared = prepareReadBatch(batch, raw, Uuid::from(1, 0), mode, table, config.max_batch_get_bytes(), results);
    ASSERT_TRUE(prepared.hasValue()) << prepared.error().describe();
    EXPECT_EQ(prepared->numNotFound, 1u);
    EXPECT_TRUE(prepared->parts.empty());
    ASSERT_TRUE(results[0].hasValue());
    EXPECT_FALSE(results[0]->has_value());
    ASSERT_TRUE(results[1].hasValue());
    ASSERT_TRUE(results[1]->has_value());
    EXPECT_EQ((*results[1])->meta.tags, records[1].tags);
    ASSERT_TRUE(results[2].hasError());
    EXPECT_EQ(results[2].error().code(), StatusCode::kDataCorruption);
  }
}

TEST(BlobKvReadPlanner, OnlyMissingBlobsOfPlannedValuesAreReread) {
  ReadBatchRuntime batch;
  batch.requests.resize(4);
  for (auto i : {0, 1, 2}) batch.requests[i].meta.locations.resize(1);  // Request 3 had no value to read.
  GetResults results;
  results.push_back(std::optional<GetRsp>(GetRsp{.logicalSize = 7}));
  results.push_back(makeError(StorageClientCode::kChunkNotFound));
  results.push_back(makeError(StatusCode::kDataCorruption));
  results.push_back(makeError(StorageClientCode::kChunkNotFound));
  EXPECT_EQ(requestsToReread(batch, results), std::vector<size_t>{1});
  EXPECT_EQ(returnedValueBytes(results), 7u);
}

TEST(BlobKvReadPlanner, InlineValuePreparesZeroCopyAndMaterializesWithCrcAndBudget) {
  const std::string payload = "inline-value-payload-12345";
  KeyRecord record;
  record.tags = {{"kind", "inline"}};
  record.createTimestampUs = 100;
  record.inlineSize = Varint32(static_cast<uint32_t>(payload.size()));
  record.crc32 = crc32c::checksum(reinterpret_cast<const uint8_t *>(payload.data()), payload.size());
  const std::string encoded =
      encodeMetaChunk(record,
                      std::span<const uint8_t>(reinterpret_cast<const uint8_t *>(payload.data()), payload.size()),
                      /*computeCrc32c=*/true);

  const TableConfig table;
  std::array<GetReq, 1> reqs{{{.key = "k-inline"}}};
  GetResults results(1, std::optional<GetRsp>{});
  auto batch = MetaReadBatch::build(Uuid::from(1, 0), reqs, kMaxKeyLen, results);

  // 1. Data read into caller-attached output buffer (1-copy path).
  std::array<KeyStore::ReadResult, 1> raw;
  raw[0].found = true;
  raw[0].etag = "etag-1";
  raw[0].data.assign(encoded.begin(), encoded.end());
  auto prepared = prepareReadBatch(batch,
                                   raw,
                                   Uuid::from(1, 0),
                                   ReadPayloadMode::kFullValues,
                                   table,
                                   /*maxLogicalBytes=*/1024,
                                   results);
  ASSERT_TRUE(prepared.hasValue()) << prepared.error().describe();
  EXPECT_TRUE(prepared->parts.empty());
  EXPECT_TRUE(prepared->hasInlineReads);
  ASSERT_TRUE(prepared->requests[0].hasInlineValue());
  EXPECT_EQ(prepared->requests[0].logicalSize, payload.size());

  std::vector<uint8_t> callerBuf(payload.size());
  prepared->requests[0].attachOutput(callerBuf);
  ASSERT_TRUE(prepared->requests[0].materializeInlineValue(/*verifyCrc=*/true));
  EXPECT_EQ(std::string(callerBuf.begin(), callerBuf.end()), payload);
  EXPECT_TRUE(prepared->requests[0].inlineMetaChunk.empty());

  // 2. Corrupt inline payload fails CRC32C before touching caller-attached output buffer.
  raw[0].data.assign(encoded.begin(), encoded.end());
  raw[0].data.back() ^= 0xFF;
  GetResults corruptResults(1, std::optional<GetRsp>{});
  auto corruptPrepared = prepareReadBatch(batch,
                                          raw,
                                          Uuid::from(1, 0),
                                          ReadPayloadMode::kFullValues,
                                          table,
                                          /*maxLogicalBytes=*/1024,
                                          corruptResults);
  ASSERT_TRUE(corruptPrepared.hasValue()) << corruptPrepared.error().describe();
  std::vector<uint8_t> untouchedBuf(payload.size(), 0xAA);
  corruptPrepared->requests[0].attachOutput(untouchedBuf);
  auto corruptRes = corruptPrepared->requests[0].materializeInlineValue(/*verifyCrc=*/true);
  ASSERT_TRUE(corruptRes.hasError());
  EXPECT_EQ(corruptRes.error().code(), StatusCode::kDataCorruption);
  EXPECT_EQ(untouchedBuf, std::vector<uint8_t>(payload.size(), 0xAA));
  EXPECT_TRUE(corruptPrepared->requests[0].inlineMetaChunk.empty());

  // 3. maxLogicalBytes is enforced on inline values too.
  raw[0].data.assign(encoded.begin(), encoded.end());
  GetResults budgetResults(1, std::optional<GetRsp>{});
  auto overBudget = prepareReadBatch(batch,
                                     raw,
                                     Uuid::from(1, 0),
                                     ReadPayloadMode::kFullValues,
                                     table,
                                     /*maxLogicalBytes=*/payload.size() - 1,
                                     budgetResults);
  ASSERT_TRUE(overBudget.hasError());
  EXPECT_EQ(overBudget.error().code(), StatusCode::kInvalidArg);

  // 4. kInlineOnly skips maxLogicalBytes and still retains inlineMetaChunk.
  raw[0].data.assign(encoded.begin(), encoded.end());
  GetResults openResults(1, std::optional<GetRsp>{});
  auto openPrepared = prepareReadBatch(batch,
                                       raw,
                                       Uuid::from(1, 0),
                                       ReadPayloadMode::kInlineOnly,
                                       table,
                                       /*maxLogicalBytes=*/0,
                                       openResults);
  ASSERT_TRUE(openPrepared.hasValue()) << openPrepared.error().describe();
  EXPECT_TRUE(openPrepared->hasInlineReads);
  EXPECT_TRUE(openPrepared->parts.empty());

  // 5. kMetadataOnly returns logicalSize without scheduling inline materialization.
  raw[0].data.assign(encoded.begin(), encoded.end());
  GetResults metaResults(1, std::optional<GetRsp>{});
  auto metaPrepared = prepareReadBatch(batch,
                                       raw,
                                       Uuid::from(1, 0),
                                       ReadPayloadMode::kMetadataOnly,
                                       table,
                                       /*maxLogicalBytes=*/0,
                                       metaResults);
  ASSERT_TRUE(metaPrepared.hasValue()) << metaPrepared.error().describe();
  EXPECT_FALSE(metaPrepared->hasInlineReads);
  ASSERT_TRUE(metaResults[0].hasValue() && metaResults[0]->has_value());
  EXPECT_EQ((*metaResults[0])->logicalSize, payload.size());
  EXPECT_TRUE((*metaResults[0])->data.empty());
}

}  // namespace
}  // namespace hf3fs::blob_kv
