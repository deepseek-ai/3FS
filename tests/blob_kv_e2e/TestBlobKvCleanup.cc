#include <fmt/core.h>
#include <thread>

#include "common/utils/Duration.h"
#include "tests/blob_kv_e2e/BlobKvE2EFixture.h"

namespace hf3fs::testing {

using BlobKvE2ETest = BlobKvE2EFixture;

TEST_F(BlobKvE2ETest, CleanupTableIsIsolatedAndDryRunIsNonDestructive) {
  const auto otherTable = Uuid::random();
  const std::string targetKeys[] = {"target-key-0", "target-key-1", "target-key-2"};
  const std::string otherKey = "other-key";
  std::vector<uint8_t> targetData(1024, 0xA1);
  std::vector<uint8_t> otherData(1024, 0xB2);

  for (const auto &key : targetKeys) ASSERT_OK(put(key, targetData));
  blob_kv::PutReq otherPut{.key = otherKey, .data = otherData.data(), .size = otherData.size()};
  auto otherWritten = folly::coro::blockingWait(bkvClient_->batchPut(otherTable, {&otherPut, 1}, true, std::nullopt));
  ASSERT_OK(otherWritten.front());
  auto deleted = del(targetKeys[2]);
  ASSERT_OK(deleted);
  ASSERT_TRUE(deleted->found);
  auto deletedBeforeCleanup = get(targetKeys[2]);
  ASSERT_OK(deletedBeforeCleanup);
  EXPECT_FALSE(deletedBeforeCleanup->has_value());

  blob_kv::Client::CleanupOptions options{
      .pageSize = 1,
      .chainConcurrency = 2,
  };
  auto dryRun = folly::coro::blockingWait(bkvClient_->cleanupTable(table_, options));
  ASSERT_OK(dryRun);
  EXPECT_EQ(dryRun->hddBlobsScanned, std::size(targetKeys));
  EXPECT_EQ(dryRun->hddBlobsRemoved, 0u);
  EXPECT_EQ(dryRun->ssdMetaChunks, std::size(targetKeys));
  // Each PUT left its closed Allocation; the DELETE left a RemoveRef.
  EXPECT_EQ(dryRun->ssdPendingChunks, std::size(targetKeys) + 1);
  EXPECT_EQ(dryRun->ssdChunksRemoved, 0u);

  auto targetBeforeCleanup = get(targetKeys[0]);
  ASSERT_OK(targetBeforeCleanup);
  ASSERT_TRUE(targetBeforeCleanup->has_value());
  EXPECT_EQ((*targetBeforeCleanup)->data, targetData);

  // Reject a foreign-table result before SSD cleanup can issue any removal.
  keys().TEST_setAfterListChunks([&](auto ops) {
    for (auto &op : ops) {
      op.results.resize(1);
      op.results.front().chunkId = blob_kv::makeMetaChunkId(otherTable, otherKey);
    }
  });
  blob_kv::Client::CleanupOptions ssdOnly{.execute = true,
                                          .scope = blob_kv::Client::CleanupOptions::Scope::kSsd,
                                          .confirmHddComplete = true};
  auto rejected = folly::coro::blockingWait(bkvClient_->cleanupTable(table_, ssdOnly));
  keys().TEST_setAfterListChunks({});
  ASSERT_ERROR(rejected, StatusCode::kDataCorruption);

  options.execute = true;
  auto cleanup = folly::coro::blockingWait(bkvClient_->cleanupTable(table_, options));
  ASSERT_OK(cleanup);
  EXPECT_EQ(cleanup->hddBlobsScanned, std::size(targetKeys));
  EXPECT_EQ(cleanup->hddBlobsRemoved, std::size(targetKeys));
  EXPECT_EQ(cleanup->ssdMetaChunks, std::size(targetKeys));
  EXPECT_EQ(cleanup->ssdPendingChunks, std::size(targetKeys) + 1);
  EXPECT_EQ(cleanup->ssdChunksRemoved, 2 * std::size(targetKeys) + 1);

  for (const auto &key : targetKeys) {
    auto targetAfterCleanup = get(key);
    ASSERT_OK(targetAfterCleanup);
    EXPECT_FALSE(targetAfterCleanup->has_value());
  }

  blob_kv::GetReq otherGet{.key = otherKey};
  auto otherAfterCleanup =
      folly::coro::blockingWait(bkvClient_->batchGet(otherTable, {&otherGet, 1}, false, std::nullopt));
  ASSERT_OK(otherAfterCleanup.front());
  ASSERT_TRUE(otherAfterCleanup.front()->has_value());
  EXPECT_EQ((*otherAfterCleanup.front())->data, otherData);
  ASSERT_OK(cleanupTable(otherTable));
}

TEST_F(BlobKvE2ETest, CleanupRemovesPersistedOverwriteHints) {
  const std::vector<uint8_t> data(1, 42);
  for (size_t i = 0; i < 2; ++i) ASSERT_OK(put("overwrite", data));
  blob_kv::Client::CleanupOptions options{.execute = true, .pageSize = 1};
  auto cleanup = folly::coro::blockingWait(bkvClient_->cleanupTable(table_, options));
  ASSERT_OK(cleanup);
  EXPECT_EQ(cleanup->hddBlobsRemoved, 2u);
  EXPECT_EQ(cleanup->ssdMetaChunks, 1u);
  EXPECT_EQ(cleanup->ssdPendingChunks, 3u);  // Two closed Allocations and the overwrite's RemoveRef.
  EXPECT_EQ(cleanup->ssdChunksRemoved, 4u);
  options.execute = false;
  auto after = folly::coro::blockingWait(bkvClient_->cleanupTable(table_, options));
  ASSERT_OK(after);
  EXPECT_EQ(after->hddBlobsScanned, 0u);
  EXPECT_EQ(after->ssdMetaChunks, 0u);
  EXPECT_EQ(after->ssdPendingChunks, 0u);
}

TEST_F(BlobKvE2ETest, HddCountChecksDeadlineBetweenPages) {
  auto store = startChunkStore();
  ASSERT_OK(store);
  auto &chunks = **store;

  // Separate PUTs create more physical blobs than chains, ensuring a multi-page chain.
  const std::vector<uint8_t> data(1, 0xA1);
  for (size_t i = 0; i <= chunks.chains().size(); ++i) ASSERT_OK(put(fmt::format("key-{}", i), data));
  std::optional<flat::ChainId> chain;
  uint64_t chainCount = 0;
  for (auto candidate : chunks.chains()) {
    auto count =
        folly::coro::blockingWait(chunks.countTableBlobs(table_, candidate, 1, {}, blob_kv::Deadline::infinite()));
    ASSERT_OK(count);
    if (*count > 1) {
      chain = candidate;
      chainCount = *count;
      break;
    }
  }
  ASSERT_TRUE(chain.has_value());

  for (bool singlePage : {false, true}) {
    SCOPED_TRACE(singlePage);
    const auto deadline = blob_kv::Deadline::fromTimeout(2'000'000);
    size_t pages = 0;
    chunks.TEST_setAfterCountPage([&] {
      ++pages;
      std::this_thread::sleep_until(deadline.timePoint());
    });
    const auto pageSize = singlePage ? static_cast<uint32_t>(chainCount + 1) : 1u;
    auto count = folly::coro::blockingWait(chunks.countTableBlobs(table_, *chain, pageSize, {}, deadline));
    chunks.TEST_setAfterCountPage({});
    EXPECT_EQ(pages, 1u);
    if (singlePage) {
      ASSERT_OK(count);
      EXPECT_EQ(*count, chainCount);
    } else {
      ASSERT_TRUE(count.hasError());
      EXPECT_EQ(count.error().code(), StorageClientCode::kTimeout);
      EXPECT_EQ(count.error().message(), "Blob KV operation deadline expired before HDD list blobs dispatch");
    }
  }
}

TEST_F(BlobKvE2ETest, SlicedCleanupAdvancesPhasesVerifiesEmptyAndStops) {
  const auto otherTable = Uuid::random();
  const std::vector<uint8_t> targetData(512, 0x3C);
  const std::vector<uint8_t> otherData(512, 0x7E);
  for (int i = 0; i < 4; ++i) ASSERT_OK(put(fmt::format("sliced-{}", i), targetData));
  ASSERT_OK(put("sliced-0", targetData));  // Overwrite leaves a RemoveRef too.
  ASSERT_OK(del("sliced-1"));

  blob_kv::maintenance::CandidatePassOptions collect{
      .mode = blob_kv::maintenance::CandidatePassOptions::Mode::kCollect,
      .scan = {.pageSize = 16, .chainConcurrency = 2},
      .pendingMinAge = 0_s,
      .compactUtilizationThreshold = 1.0,
  };
  blob_kv::TableStatsDelta delta;
  std::atomic<bool> stop{false};
  ASSERT_OK(folly::coro::blockingWait(
      bkvClient_->maintainCandidates(table_, bkvConfig_, collect, stop, {}, delta)));  // Creates Candidate records too.

  blob_kv::PutReq otherPut{.key = "keep", .data = otherData.data(), .size = otherData.size()};
  auto otherWritten = folly::coro::blockingWait(bkvClient_->batchPut(otherTable, {&otherPut, 1}, true, std::nullopt));
  ASSERT_OK(otherWritten.front());

  blob_kv::TableCleanup progress;
  blob_kv::TableCleanup wrongProgress;
  wrongProgress.table = otherTable;
  const blob_kv::TableScanOptions slice{.pageSize = 1, .chainConcurrency = 1, .pagesPerChain = 1};
  ASSERT_ERROR(
      folly::coro::blockingWait(
          bkvClient_->cleanupTable(table_, bkvConfig_, {.pageSize = 1, .chainConcurrency = 1}, stop, progress)),
      StatusCode::kInvalidArg);
  ASSERT_ERROR(folly::coro::blockingWait(bkvClient_->cleanupTable(table_, bkvConfig_, slice, stop, wrongProgress)),
               StatusCode::kInvalidArg);

  stop.store(true);
  progress = {};
  ASSERT_ERROR(folly::coro::blockingWait(bkvClient_->cleanupTable(table_, bkvConfig_, slice, stop, progress)),
               StatusCode::kInterrupted);
  stop.store(false);

  bool sawRemoveSsd = false;
  bool sawVerifyEmpty = false;
  size_t slices = 0;
  while (true) {
    auto done = folly::coro::blockingWait(bkvClient_->cleanupTable(table_, bkvConfig_, slice, stop, progress));
    ASSERT_OK(done);
    ++slices;
    if (progress.phase == blob_kv::TableCleanup::Phase::kRemoveSsd) sawRemoveSsd = true;
    if (progress.phase == blob_kv::TableCleanup::Phase::kVerifyEmpty) sawVerifyEmpty = true;
    if (*done) break;
    ASSERT_LT(slices, 200u);
  }
  EXPECT_GT(slices, 3u);
  EXPECT_TRUE(sawRemoveSsd);
  EXPECT_TRUE(sawVerifyEmpty);
  EXPECT_EQ(progress.phase, blob_kv::TableCleanup::Phase::kDone);
  EXPECT_EQ(progress.hddBlobsRemoved, 5u);
  EXPECT_GT(progress.ssdChunksRemoved, 4u);
  EXPECT_EQ(progress.remainingHddBlobs, 0u);
  EXPECT_EQ(progress.remainingSsdChunks, 0u);

  auto after = cleanupTable(table_);
  ASSERT_OK(after);
  EXPECT_EQ(after->hddBlobsScanned + after->ssdChunksRemoved, 0u);

  blob_kv::GetReq otherGet{.key = "keep"};
  auto kept = folly::coro::blockingWait(bkvClient_->batchGet(otherTable, {&otherGet, 1}, false, std::nullopt));
  ASSERT_OK(kept.front());
  ASSERT_TRUE(kept.front()->has_value());
  EXPECT_EQ((*kept.front())->data, otherData);
  ASSERT_OK(cleanupTable(otherTable));
}

}  // namespace hf3fs::testing
