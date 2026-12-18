#include <folly/experimental/coro/BlockingWait.h>
#include <gtest/gtest.h>

#include "client/blob_kv/BlobKVTypes.h"
#include "client/blob_kv/Metrics.h"
#include "tests/blob_kv_e2e/BlobKvE2EFixture.h"

namespace hf3fs::testing {

using namespace hf3fs::blob_kv;

// GET reads a KeyRecord, then its Blob. Reclamation may remove that Blob in between, once the KeyRecord already
// points elsewhere; GET re-reads the KeyRecord once instead of failing.
class BlobKvGetRereadTest : public BlobKvE2EFixture {
 protected:
  int64_t takeRereads(std::string_view outcome) {
    std::vector<monitor::Sample> samples;
    auto tags = tableMetricTag(table_, "get");
    tags.addTag(monitor::TagKey::kIo, std::string(outcome));
    get_reread.getRecoderWithTag(tags)->collect(samples);
    int64_t total = 0;
    for (const auto &sample : samples) total += sample.number();
    return total;
  }

  static std::vector<uint8_t> value(char fill, size_t size) { return std::vector<uint8_t>(size, fill); }

  // Removes the Blobs a KeyRecord points at, as reclamation would after its reader grace.
  void removeBlobs(const KeyRecord &meta) {
    auto routing = fsClient_->mgmtd_client()->getRoutingInfo();
    ASSERT_TRUE(routing);
    const auto *route = ChunkStore::findHistoricalChainTable(
        routing->raw().get(),
        flat::ChainTableId(static_cast<uint32_t>(meta.chunkChainTableId)),
        flat::ChainTableVersion(static_cast<uint32_t>(meta.chunkChainTableVersion)));
    ASSERT_NE(route, nullptr);
    auto started = startChunkStore();
    ASSERT_OK(started);
    auto &chunks = **started;
    std::vector<ChunkStore::RemoveOp> removes;
    for (const auto &location : meta.locations) {
      auto uuid = uuidFromLocation(location);
      ASSERT_OK(uuid);
      auto blob = makeBlobId(table_, *uuid);
      const auto chain = route->chains[chunks.chainMapper()->mapToIndex(table_, blob, route->chains.size())];
      removes.push_back({.chunkId = std::move(blob), .chainId = chain});
    }
    ASSERT_OK(folly::coro::blockingWait(chunks.batchRemove(table_, removes, {}, Deadline::infinite())));
    for (const auto &op : removes) {
      ASSERT_TRUE(op.result.isOK()) << op.result.describe();
      EXPECT_EQ(op.numRemoved, 1);
    }
  }

  KeyRecord currentMeta(const std::string &key) {
    auto current = getMeta(key);
    if (!current || !current->has_value()) {
      ADD_FAILURE() << "missing KeyRecord for " << key;
      return {};
    }
    return (**current).meta;
  }
};

TEST_F(BlobKvGetRereadTest, ReplacedValueIsReadAfterItsOldBlobIsRemoved) {
  // A packed value and a multipart one, both replaced and their old Blobs removed after the first KeyRecord read.
  const std::string packed = "reread-packed", multipart = "reread-multipart", stable = "reread-stable";
  const auto large = bkvConfig_.chunkDataCapacity() + 1;
  ASSERT_OK(put(packed, value('a', 1024)));
  ASSERT_OK(put(multipart, value('b', large)));
  ASSERT_OK(put(stable, value('s', 512)));
  const auto oldPacked = currentMeta(packed), oldMultipart = currentMeta(multipart);
  bool injected = false;
  std::vector<std::vector<ChunkId>> rereadBatches;
  bkvClient_->TEST_setBeforeGetHddRead([&] {
    if (std::exchange(injected, true)) return;
    ASSERT_OK(put(packed, value('A', 2048)));
    ASSERT_OK(put(multipart, value('B', large)));
    removeBlobs(oldPacked);
    removeBlobs(oldMultipart);
    // From here on, every KeyRecord read belongs to GET's re-read.
    keys().TEST_setBeforeBatchRead(
        [&](std::span<const ChunkId> ids) { rereadBatches.emplace_back(ids.begin(), ids.end()); });
  });
  const GetReq gets[] = {{.key = packed}, {.key = multipart}, {.key = stable}};
  auto results = folly::coro::blockingWait(bkvClient_->batchGet(table_, gets, false, std::nullopt));
  keys().TEST_setBeforeBatchRead({});
  ASSERT_TRUE(injected);
  // Both missing values share one KeyRecord read; the intact value is not re-read.
  ASSERT_EQ(rereadBatches.size(), 1);
  EXPECT_EQ(rereadBatches.front(),
            (std::vector<ChunkId>{makeMetaChunkId(table_, packed), makeMetaChunkId(table_, multipart)}));
  ASSERT_EQ(results.size(), 3);
  for (const auto &result : results) {
    ASSERT_OK(result);
    ASSERT_TRUE(result->has_value());
  }
  EXPECT_EQ((*results[0])->data, value('A', 2048));
  EXPECT_EQ((*results[1])->data, value('B', large));
  EXPECT_EQ((*results[2])->data, value('s', 512));
  EXPECT_EQ(takeRereads("changed"), 2);
  EXPECT_EQ(takeRereads("tombstone"), 0);
  EXPECT_EQ(takeRereads("unchanged"), 0);
}

TEST_F(BlobKvGetRereadTest, TwoPhaseGetRereadFallsBackToResultData) {
  const std::string stable = "alloc-stable", replaced = "alloc-replaced", emptied = "alloc-emptied";
  const auto stableVal = value('s', 512);
  ASSERT_OK(put(stable, stableVal));
  ASSERT_OK(put(replaced, value('a', 1024)));
  ASSERT_OK(put(emptied, value('e', 2048)));

  const auto replacedMeta = currentMeta(replaced);
  const auto emptiedMeta = currentMeta(emptied);
  bool injected = false;
  bkvClient_->TEST_setBeforeGetHddRead([&] {
    if (std::exchange(injected, true)) {
      return;
    }
    ASSERT_OK(put(replaced, value('B', 4096)));
    ASSERT_OK(put(emptied, value('E', 0)));
    removeBlobs(replacedMeta);
    removeBlobs(emptiedMeta);
  });

  const GetReq gets[] = {{.key = stable}, {.key = replaced}, {.key = emptied}};
  auto prepared = folly::coro::blockingWait(
      bkvClient_->prepareBatchGet(table_, gets, /*metaOnly=*/false, std::nullopt, bkvConfig_));
  ASSERT_EQ(prepared.size(), 3u);
  ASSERT_TRUE(prepared.hasHddReads());
  ASSERT_EQ(prepared.valueSize(0), 512u);
  ASSERT_EQ(prepared.valueSize(1), 1024u);
  ASSERT_EQ(prepared.valueSize(2), 2048u);

  std::vector<std::vector<uint8_t>> buffers;
  buffers.reserve(prepared.size());
  for (size_t i = 0; i < prepared.size(); ++i) {
    buffers.emplace_back(prepared.valueSize(i), 0);
    prepared.setOutputBuffer(i, buffers.back());
  }

  auto results = folly::coro::blockingWait(bkvClient_->finishBatchGet(std::move(prepared)));
  bkvClient_->TEST_setBeforeGetHddRead({});
  ASSERT_TRUE(injected);
  ASSERT_EQ(results.size(), 3u);
  for (const auto &result : results) {
    ASSERT_OK(result);
    ASSERT_TRUE(result->has_value());
  }
  const auto &stableRsp = **results[0];
  EXPECT_TRUE(stableRsp.readIntoOutputBuffer);
  EXPECT_TRUE(stableRsp.data.empty());
  EXPECT_EQ(buffers[0], stableVal);

  // Re-read values ignore their attached buffers, including one replaced by an empty value.
  const auto &replacedRsp = **results[1];
  EXPECT_FALSE(replacedRsp.readIntoOutputBuffer);
  EXPECT_EQ(replacedRsp.data, value('B', 4096));
  EXPECT_EQ(replacedRsp.logicalSize, 4096u);
  const auto &emptiedRsp = **results[2];
  EXPECT_FALSE(emptiedRsp.readIntoOutputBuffer);
  EXPECT_TRUE(emptiedRsp.data.empty());
  EXPECT_EQ(emptiedRsp.logicalSize, 0u);
  EXPECT_EQ(takeRereads("changed"), 2);
}

TEST_F(BlobKvGetRereadTest, DeletedValueReadsAsMissing) {
  const std::string key = "reread-deleted";
  ASSERT_OK(put(key, value('d', 1024)));
  const auto old = currentMeta(key);
  bool injected = false;
  bkvClient_->TEST_setBeforeGetHddRead([&] {
    if (std::exchange(injected, true)) return;
    ASSERT_OK(del(key));
    removeBlobs(old);
  });
  auto result = get(key);
  ASSERT_OK(result);
  EXPECT_FALSE(result->has_value());
  EXPECT_EQ(takeRereads("tombstone"), 1);
  EXPECT_EQ(takeRereads("changed"), 0);
}

TEST_F(BlobKvGetRereadTest, UnchangedRecordWithMissingBlobIsCorruption) {
  const std::string key = "reread-unchanged";
  ASSERT_OK(put(key, value('u', 1024)));
  const auto meta = currentMeta(key);
  bool injected = false;
  bkvClient_->TEST_setBeforeGetHddRead([&] {
    if (!std::exchange(injected, true)) removeBlobs(meta);
  });
  auto result = get(key);
  ASSERT_TRUE(result.hasError());
  EXPECT_EQ(result.error().code(), StatusCode::kDataCorruption);
  EXPECT_EQ(takeRereads("unchanged"), 1);  // Exactly one re-read.
  EXPECT_EQ(takeRereads("changed"), 0);
}

TEST_F(BlobKvGetRereadTest, RereadKeepsTheMissingBlobErrorBeyondTheByteLimit) {
  // The byte limit covers every value a GET returns, so a re-read only gets what the first read left over. A
  // client requires max_batch_get_bytes >= max_value_size, so one new value always fits on its own.
  const uint64_t limit = bkvConfig_.chunkDataCapacity();
  auto table = bkvConfig_.clone();
  table.set_max_value_size(limit);
  auto config = bkvClientConfig_.clone();
  config.set_max_batch_get_bytes(limit);
  auto started = startClient(table, config);
  ASSERT_OK(started);
  auto &limited = **started;

  // The new value fits the limit alone, but not beside the value already read.
  const size_t half = limit / 2 + 1;
  ASSERT_OK(put("reread-kept", value('k', half)));
  ASSERT_OK(put("reread-grown", value('o', 1024)));
  const auto old = currentMeta("reread-grown");
  bool injected = false;
  limited.TEST_setBeforeGetHddRead([&] {
    if (std::exchange(injected, true)) return;
    ASSERT_OK(put("reread-grown", value('n', half)));
    removeBlobs(old);
  });
  const GetReq gets[] = {{.key = "reread-kept"}, {.key = "reread-grown"}};
  auto results = folly::coro::blockingWait(limited.batchGet(table_, gets, false, std::nullopt));
  limited.TEST_setBeforeGetHddRead({});
  ASSERT_TRUE(injected);
  ASSERT_OK(results[0]);
  ASSERT_TRUE(results[0]->has_value());
  EXPECT_EQ((*results[0])->data, value('k', half));
  // The re-read decided nothing it could return: the missing-Blob error stays.
  ASSERT_TRUE(results[1].hasError());
  EXPECT_EQ(results[1].error().code(), StorageClientCode::kChunkNotFound);
  EXPECT_EQ(takeRereads("changed"), 0);
}

TEST_F(BlobKvGetRereadTest, NonMissingReadErrorsAreNotReread) {
  const std::string key = "reread-other-error";
  ASSERT_OK(put(key, value('e', 1024)));
  // A KeyRecord whose range lies in the zero-filled tail of an existing Blob: the value fails its CRC check rather
  // than with kChunkNotFound, so GET reports it without a re-read.
  auto meta = currentMeta(key);
  const uint64_t size = meta.locations.front().size;
  meta.locations.front().offset = Varint64(bkvConfig_.chunkDataCapacity() - size);
  ASSERT_OK(writeRecord(makeMetaChunkId(table_, key), serde::serialize(meta)));
  auto result = get(key);
  ASSERT_TRUE(result.hasError());
  EXPECT_NE(result.error().code(), StorageClientCode::kChunkNotFound);
  EXPECT_EQ(takeRereads("changed") + takeRereads("tombstone") + takeRereads("unchanged"), 0);
}

}  // namespace hf3fs::testing
