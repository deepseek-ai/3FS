#include <atomic>
#include <folly/ScopeGuard.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <gtest/gtest.h>
#include <map>
#include <vector>

#include "client/blob_kv/BlobKVTypes.h"
#include "client/blob_kv/BlobReader.h"
#include "tests/blob_kv_e2e/BlobKvE2EFixture.h"

namespace hf3fs::testing {

using namespace hf3fs::blob_kv;

class BlobKvInlineValuesTest : public BlobKvE2EFixture {
 protected:
  static std::vector<uint8_t> makeBytes(uint8_t seed, size_t size) {
    std::vector<uint8_t> buf(size);
    for (size_t i = 0; i < size; ++i) {
      buf[i] = static_cast<uint8_t>((seed + i * 31) & 0xFF);
    }
    return buf;
  }

  TableConfig inlineTableConfig(uint32_t maxInlineMetaChunkSize = 4096) const {
    TableConfig cfg = bkvConfig_;
    cfg.set_max_inline_meta_chunk_size(maxInlineMetaChunkSize);
    return cfg;
  }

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
};

TEST_F(BlobKvInlineValuesTest, PutGetTwoPhaseSyncAndBlobReader) {
  const auto cfg = inlineTableConfig(4096);
  const auto inlineVal = makeBytes(0x11, 1024);
  const auto hddVal = makeBytes(0x22, 8192);
  const std::map<std::string, std::string> tags{{"tier", "inline"}};

  const PutReq puts[] = {
      {.key = "k-inline", .data = inlineVal.data(), .size = inlineVal.size(), .tags = tags},
      {.key = "k-empty", .data = nullptr, .size = 0, .tags = {}},
      {.key = "k-hdd", .data = hddVal.data(), .size = hddVal.size(), .tags = {}},
  };
  auto putRes = folly::coro::blockingWait(
      bkvClient_->batchPut(table_, puts, /*overwrite=*/true, /*timeout_us=*/std::nullopt, cfg));
  ASSERT_EQ(putRes.size(), 3u);
  for (const auto &r : putRes) {
    ASSERT_OK(r);
  }

  // Verify metaOnly reports inlineSize and empty locations for inline key, non-empty locations for HDD key.
  const GetReq allGets[] = {{.key = "k-inline"}, {.key = "k-empty"}, {.key = "k-hdd"}};
  auto metaRes = folly::coro::blockingWait(
      bkvClient_->batchGet(table_, allGets, /*metaOnly=*/true, /*timeout_us=*/std::nullopt, cfg));
  ASSERT_EQ(metaRes.size(), 3u);
  ASSERT_OK(metaRes[0]);
  ASSERT_TRUE(metaRes[0]->has_value());
  EXPECT_TRUE((**metaRes[0]).meta.isInlineValue());
  EXPECT_TRUE((**metaRes[0]).meta.locations.empty());
  EXPECT_EQ((**metaRes[0]).logicalSize, inlineVal.size());
  EXPECT_EQ((**metaRes[0]).meta.tags, tags);

  ASSERT_OK(metaRes[1]);
  ASSERT_TRUE(metaRes[1]->has_value());
  EXPECT_FALSE((**metaRes[1]).meta.isInlineValue());
  EXPECT_EQ((**metaRes[1]).logicalSize, 0u);

  ASSERT_OK(metaRes[2]);
  ASSERT_TRUE(metaRes[2]->has_value());
  EXPECT_FALSE((**metaRes[2]).meta.isInlineValue());
  EXPECT_FALSE((**metaRes[2]).meta.locations.empty());
  EXPECT_EQ((**metaRes[2]).logicalSize, hddVal.size());

  // Pure inline+empty batch completes locally without an executor hop via 1-copy caller buffer attachment.
  const GetReq inlineGets[] = {{.key = "k-inline"}, {.key = "k-empty"}};
  auto prepared = folly::coro::blockingWait(
      bkvClient_->prepareBatchGet(table_, inlineGets, /*metaOnly=*/false, /*timeout_us=*/std::nullopt, cfg));
  EXPECT_FALSE(prepared.hasHddReads());
  EXPECT_EQ(prepared.valueSize(0), inlineVal.size());
  EXPECT_EQ(prepared.valueSize(1), 0u);
  std::vector<uint8_t> callerBuf(inlineVal.size());
  prepared.setOutputBuffer(0, callerBuf);
  auto localRes = bkvClient_->tryCompleteBatchGetLocally(&prepared);
  ASSERT_TRUE(localRes.has_value());
  auto &syncRes = *localRes;
  ASSERT_EQ(syncRes.size(), 2u);
  ASSERT_OK(syncRes[0]);
  ASSERT_TRUE(syncRes[0]->has_value());
  EXPECT_TRUE((**syncRes[0]).readIntoOutputBuffer);
  EXPECT_TRUE((**syncRes[0]).data.empty());
  EXPECT_EQ(callerBuf, inlineVal);
  ASSERT_OK(syncRes[1]);
  ASSERT_TRUE(syncRes[1]->has_value());
  EXPECT_EQ((**syncRes[1]).logicalSize, 0u);

  // Mixed Inline + HDD batchGet returns both values.
  auto mixedRes = folly::coro::blockingWait(
      bkvClient_->batchGet(table_, allGets, /*metaOnly=*/false, /*timeout_us=*/std::nullopt, cfg));
  ASSERT_EQ(mixedRes.size(), 3u);
  ASSERT_OK(mixedRes[0]);
  EXPECT_EQ((**mixedRes[0]).data, inlineVal);
  ASSERT_OK(mixedRes[2]);
  EXPECT_EQ((**mixedRes[2]).data, hddVal);

  // BlobReader reads an inline value in multiple slices without HDD I/O,
  // and readRanges slices inline memory without disturbing sequential cursor or issuing HDD/SSD RPCs.
  auto readerRes =
      folly::coro::blockingWait(bkvClient_->openBlob(table_, "k-inline", /*timeout_us=*/std::nullopt, cfg));
  ASSERT_OK(readerRes);
  ASSERT_TRUE(readerRes->has_value());
  auto &reader = **readerRes;
  EXPECT_EQ(reader.size(), inlineVal.size());
  EXPECT_EQ(reader.tags(), tags);
  std::vector<uint8_t> streamed;
  std::vector<uint8_t> chunk(300);
  bool checkedRanges = false;
  while (true) {
    auto n = folly::coro::blockingWait(reader.readNext(chunk, /*timeoutUs=*/std::nullopt));
    ASSERT_OK(n);
    if (*n == 0) {
      break;
    }
    streamed.insert(streamed.end(), chunk.begin(), chunk.begin() + *n);
    if (!checkedRanges) {
      checkedRanges = true;
      const uint64_t expectedRemaining = inlineVal.size() - streamed.size();
      EXPECT_EQ(reader.remaining(), expectedRemaining);

      std::atomic<int> ssdReads{0}, hddReads{0};
      keys().TEST_setBeforeBatchRead([&](std::span<const ChunkId>) { ++ssdReads; });
      bkvClient_->TEST_setBeforeGetHddRead([&] { ++hddReads; });
      SCOPE_EXIT {
        keys().TEST_setBeforeBatchRead({});
        bkvClient_->TEST_setBeforeGetHddRead({});
      };

      std::vector<uint8_t> r0(300), r1(300), r2(64);
      const BlobReadRange ranges[] = {
          {.offset = 400, .dst = r0.data(), .size = r0.size()},
          {.offset = 100, .dst = r1.data(), .size = r1.size()},
          {.offset = inlineVal.size() - 64, .dst = r2.data(), .size = r2.size()},
          {.offset = 100, .dst = nullptr, .size = 0},
      };
      ASSERT_OK(folly::coro::blockingWait(reader.readRanges(ranges, /*timeoutUs=*/std::nullopt)));
      EXPECT_EQ(r0, std::vector<uint8_t>(inlineVal.begin() + 400, inlineVal.begin() + 700));
      EXPECT_EQ(r1, std::vector<uint8_t>(inlineVal.begin() + 100, inlineVal.begin() + 400));
      EXPECT_EQ(r2, std::vector<uint8_t>(inlineVal.end() - 64, inlineVal.end()));
      EXPECT_EQ(reader.remaining(), expectedRemaining);

      std::vector<uint8_t> oobBuf(20);
      const BlobReadRange oobRange{.offset = inlineVal.size() - 10, .dst = oobBuf.data(), .size = oobBuf.size()};
      auto oobRes = folly::coro::blockingWait(reader.readRanges({&oobRange, 1}, /*timeoutUs=*/std::nullopt));
      ASSERT_TRUE(oobRes.hasError());
      EXPECT_EQ(oobRes.error().code(), StatusCode::kInvalidArg);

      const BlobReadRange overlapOrdered[] = {
          {.offset = 0, .dst = r0.data(), .size = 100},
          {.offset = 50, .dst = r1.data(), .size = 100},
      };
      auto overlapOrderedRes = folly::coro::blockingWait(reader.readRanges(overlapOrdered, /*timeoutUs=*/std::nullopt));
      ASSERT_TRUE(overlapOrderedRes.hasError());
      EXPECT_EQ(overlapOrderedRes.error().code(), StatusCode::kInvalidArg);

      const BlobReadRange overlapUnordered[] = {
          {.offset = 200, .dst = r0.data(), .size = 100},
          {.offset = 150, .dst = r1.data(), .size = 100},
      };
      auto overlapUnorderedRes =
          folly::coro::blockingWait(reader.readRanges(overlapUnordered, /*timeoutUs=*/std::nullopt));
      ASSERT_TRUE(overlapUnorderedRes.hasError());
      EXPECT_EQ(overlapUnorderedRes.error().code(), StatusCode::kInvalidArg);

      EXPECT_EQ(ssdReads.load(), 0);
      EXPECT_EQ(hddReads.load(), 0);
    }
  }
  EXPECT_TRUE(checkedRanges);
  EXPECT_EQ(streamed, inlineVal);
}

TEST_F(BlobKvInlineValuesTest, CrossTierOverwriteAndHddToInlineReread) {
  const auto cfg = inlineTableConfig(4096);
  const auto hddVal = makeBytes(0x33, 8192);
  const auto inlineVal = makeBytes(0x44, 512);
  const auto hddVal2 = makeBytes(0x55, 10000);

  // 1. Write HDD value, capture its metadata.
  const PutReq putHdd{.key = "k-cross", .data = hddVal.data(), .size = hddVal.size()};
  auto r1 = folly::coro::blockingWait(
      bkvClient_->batchPut(table_, {&putHdd, 1}, /*overwrite=*/true, /*timeout_us=*/std::nullopt, cfg));
  ASSERT_OK(r1.front());

  const GetReq getReq{.key = "k-cross"};
  auto meta1 = folly::coro::blockingWait(
      bkvClient_->batchGet(table_, {&getReq, 1}, /*metaOnly=*/true, /*timeout_us=*/std::nullopt, cfg));
  ASSERT_OK(meta1.front());
  ASSERT_TRUE(meta1.front()->has_value());
  const KeyRecord oldHddMeta = (**meta1.front()).meta;
  ASSERT_FALSE(oldHddMeta.locations.empty());

  // 2. Prepare a two-phase GET with an old-size caller buffer; before HDD read, overwrite with an inline value and
  // remove the old HDD blob. finishBatchGet must reread and return the new inline value in GetRsp::data.
  auto prepared = folly::coro::blockingWait(
      bkvClient_->prepareBatchGet(table_, {&getReq, 1}, /*metaOnly=*/false, /*timeout_us=*/std::nullopt, cfg));
  ASSERT_TRUE(prepared.hasHddReads());
  ASSERT_EQ(prepared.valueSize(0), hddVal.size());
  std::vector<uint8_t> oldCallerBuf(hddVal.size(), 0xEE);
  prepared.setOutputBuffer(0, oldCallerBuf);

  bool injected = false;
  bkvClient_->TEST_setBeforeGetHddRead([&] {
    if (std::exchange(injected, true)) {
      return;
    }
    const PutReq putInline{.key = "k-cross", .data = inlineVal.data(), .size = inlineVal.size()};
    auto r2 = folly::coro::blockingWait(
        bkvClient_->batchPut(table_, {&putInline, 1}, /*overwrite=*/true, /*timeout_us=*/std::nullopt, cfg));
    ASSERT_OK(r2.front());
    removeBlobs(oldHddMeta);
  });
  auto rereadRes = folly::coro::blockingWait(bkvClient_->finishBatchGet(std::move(prepared)));
  bkvClient_->TEST_setBeforeGetHddRead({});
  ASSERT_TRUE(injected);
  ASSERT_OK(rereadRes.front());
  ASSERT_TRUE(rereadRes.front()->has_value());
  EXPECT_FALSE((**rereadRes.front()).readIntoOutputBuffer);
  EXPECT_TRUE((**rereadRes.front()).meta.isInlineValue());
  EXPECT_EQ((**rereadRes.front()).data, inlineVal);

  // 3. Overwrite Inline -> HDD and read back.
  const PutReq putHdd2{.key = "k-cross", .data = hddVal2.data(), .size = hddVal2.size()};
  auto r3 = folly::coro::blockingWait(
      bkvClient_->batchPut(table_, {&putHdd2, 1}, /*overwrite=*/true, /*timeout_us=*/std::nullopt, cfg));
  ASSERT_OK(r3.front());
  auto get3 = folly::coro::blockingWait(
      bkvClient_->batchGet(table_, {&getReq, 1}, /*metaOnly=*/false, /*timeout_us=*/std::nullopt, cfg));
  ASSERT_OK(get3.front());
  ASSERT_TRUE(get3.front()->has_value());
  EXPECT_FALSE((**get3.front()).meta.isInlineValue());
  EXPECT_EQ((**get3.front()).data, hddVal2);
}

}  // namespace hf3fs::testing
