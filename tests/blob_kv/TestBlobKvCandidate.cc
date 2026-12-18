#include <folly/String.h>
#include <folly/experimental/Bits.h>
#include <gtest/gtest.h>

#include "client/blob_kv/CandidateMaintenance.h"

namespace hf3fs::blob_kv::maintenance {

TEST(BlobKvCandidate, RetirementBitsDoNotReplaceReferenceCheck) {
  // One ten-byte member, retired, but without a complete reference check.
  const std::string hex =
      "33"
      "01000000"            // chain
      "0001"                // table/version varints
      "6400000000000000"    // capacity
      "02000a"              // offsets
      "010100000000000000"  // retired
      "0000000000000000"    // checkedAtUs
      "0000000000000000"    // liveBytes
      "00"                  // observationComplete
      "0000000000000000";   // unreferencedSinceUs
  std::string bytes;
  ASSERT_TRUE(folly::unhexlify(hex, bytes));
  auto record = deserializeCandidateRecord(bytes);
  ASSERT_TRUE(record) << record.error().describe();
  EXPECT_EQ(record->estimatedLiveBytes(), 0);
  EXPECT_FALSE(record->observationComplete);
  EXPECT_EQ(record->unreferencedSinceUs, 0);
  EXPECT_EQ(record->blobLength, 0);
  EXPECT_EQ(record->footerLength, 0);
  const auto layout = record->footerLayout(16 * 1024 * 1024);
  EXPECT_EQ(layout.blobLength, 16 * 1024 * 1024);
  EXPECT_EQ(layout.footerLength, 0);
  // Rewriting an old record appends the layout fields.
  EXPECT_EQ(serde::serialize(*record).size(), bytes.size() + 2 * sizeof(uint32_t));
  record->blobLength = 64 * 1024;
  record->footerLength = 113;
  auto current = deserializeCandidateRecord(serde::serialize(*record));
  ASSERT_TRUE(current);
  EXPECT_EQ(current->blobLength, record->blobLength);
  EXPECT_EQ(current->footerLength, record->footerLength);
  EXPECT_EQ(serde::serialize(*current).size(), bytes.size() + 2 * sizeof(uint32_t));
}

TEST(BlobKvCandidate, ReclaimOptionsValidation) {
  TableConfig config;
  CandidatePassOptions options;
  EXPECT_EQ(options.pendingMinAge, 10_min);
  EXPECT_EQ(options.pendingMinAge, 1_s * ClientConfig{}.pending_timeout_s());
  const auto validate = [&] { return options.validate(config, 0, 1); };
  EXPECT_TRUE(validate());
  options.pendingMinAge = Duration{-std::chrono::seconds(1)};
  EXPECT_FALSE(validate());
  options.pendingMinAge = CandidatePassOptions{}.pendingMinAge;
  options.compactUtilizationThreshold = 0;
  EXPECT_FALSE(validate());  // Only Pending collection uses the threshold.
  options.mode = CandidatePassOptions::Mode::kCheck;
  EXPECT_TRUE(validate());
  options.mode = CandidatePassOptions::Mode::kCollect;
  options.compactUtilizationThreshold = 1;
  EXPECT_TRUE(validate());
  options.mode = CandidatePassOptions::Mode::kReclaim;
  EXPECT_TRUE(validate());
  options.reclaimGrace = kCandidateReclaimGrace - 1_us;
  EXPECT_FALSE(validate());
  options.reclaimGrace = kCandidateReclaimGrace;
  options.mode = static_cast<CandidatePassOptions::Mode>(99);
  EXPECT_FALSE(validate());
}

TEST(BlobKvCandidate, FixedBitmapReplayAndValidation) {
  ChunkCandidateRecord record;
  record.chainId = flat::ChainId(1);
  record.chunkChainTableVersion = 1;
  record.capacityBytes = 1000;
  for (uint64_t i = 0; i <= 65; ++i) record.offsets.emplace_back(i * 10);
  record.retired.resize(folly::Bits<uint64_t>::blockCount(65), 0);
  const auto bytes = serde::serialize(record).size();
  for (auto index : {0, 63, 64}) {
    ASSERT_TRUE(record.retire(index * 10, 10));
    ASSERT_TRUE(record.retire(index * 10, 10));
  }
  EXPECT_EQ(record.estimatedLiveBytes(), 620);
  EXPECT_FALSE(record.retire(5, 10));
  EXPECT_FALSE(record.retire(10, 20));
  EXPECT_FALSE(record.retire(650, 10));
  record.checkedAtUs = 1;
  record.liveBytes = 50;
  record.observationComplete = true;
  EXPECT_EQ(serde::serialize(record).size(), bytes);
  EXPECT_EQ(record.estimatedLiveBytes(), 620);  // Full-check observations do not alter bitmap accounting.
  for (size_t i = 1; i < 60; ++i) ASSERT_TRUE(record.retire(i * 10, 10));
  EXPECT_EQ(record.estimatedLiveBytes(), 30);
  ASSERT_TRUE(deserializeCandidateRecord(serde::serialize(record)));
  record.offsets[1] = 0;
  EXPECT_FALSE(deserializeCandidateRecord(serde::serialize(record)));
  record.offsets[1] = 10;
  record.retired.back() |= uint64_t{1} << 1;  // Padding is not an entry.
  EXPECT_FALSE(deserializeCandidateRecord(serde::serialize(record)));
  record.retired.pop_back();
  EXPECT_FALSE(deserializeCandidateRecord(serde::serialize(record)));
}

TEST(BlobKvCandidate, LiveFooterEstimateScalesSavedLength) {
  ChunkCandidateRecord record;
  for (uint64_t i = 0; i <= 4; ++i) record.offsets.emplace_back(i * 10);
  record.retired.resize(folly::Bits<uint64_t>::blockCount(4), 0);
  EXPECT_FALSE(record.estimatedLiveFooterBytes());  // Old records have no Footer length.

  const uint64_t fixedBytes = ChunkFooter::bodyFixedWireSize(kTableIdSize) + ChunkFooter::TRAILER_SIZE;
  // Lengths that cannot belong to the Blob are unknown, never a reason to skip the source.
  record.footerLength = fixedBytes + 400;
  EXPECT_FALSE(record.estimatedLiveFooterBytes());  // No Blob length.
  record.blobLength = record.footerLength;
  EXPECT_FALSE(record.estimatedLiveFooterBytes());  // The Footer cannot fill the whole Blob.
  record.blobLength = 64 * 1024;
  record.footerLength = fixedBytes - 1;
  EXPECT_FALSE(record.estimatedLiveFooterBytes());  // Smaller than the fixed part.

  record.footerLength = fixedBytes + 400;
  EXPECT_EQ(record.estimatedLiveFooterBytes(), record.footerLength);
  ASSERT_TRUE(record.retire(0, 10));
  EXPECT_EQ(record.estimatedLiveFooterBytes(), fixedBytes + 300);
  for (uint64_t i = 1; i < 4; ++i) ASSERT_TRUE(record.retire(i * 10, 10));
  EXPECT_EQ(record.estimatedLiveFooterBytes(), fixedBytes);  // Like the full check, the fixed part remains.
}

TEST(BlobKvCandidate, SplitSelectionRespectsObservationsAndGrace) {
  using Mode = CandidatePassOptions::Mode;
  using Selection = CandidatePassOptions::Selection;
  TableConfig config;
  const uint64_t now = (2_h).asUs().count();
  for (auto selection : {Selection::kAll, Selection::kNeedsObservation, Selection::kReadyToReclaim}) {
    const Mode mode = selection == Selection::kNeedsObservation ? Mode::kCheck : Mode::kReclaim;
    CandidatePassOptions options{.mode = mode, .selection = selection};
    EXPECT_TRUE(options.validate(config, 0, 1));
    ChunkCandidateRecord record;
    EXPECT_EQ(options.needsInspection(record, now), selection != Selection::kReadyToReclaim);
    record.observationComplete = true;
    record.checkedAtUs = now;
    record.liveBytes = 1;
    EXPECT_FALSE(options.needsInspection(record, now));
    record.checkedAtUs = now - options.checkInterval.asUs().count();
    EXPECT_EQ(options.needsInspection(record, now), selection != Selection::kReadyToReclaim);
    record.liveBytes = 0;
    record.checkedAtUs = now;
    EXPECT_EQ(options.needsInspection(record, now), selection != Selection::kReadyToReclaim);
    record.unreferencedSinceUs = now;
    EXPECT_FALSE(options.needsInspection(record, now));
    record.unreferencedSinceUs = now - options.reclaimGrace.asUs().count();
    EXPECT_EQ(options.needsInspection(record, now), selection != Selection::kNeedsObservation);
    EXPECT_FALSE(options.needsInspection(record, record.unreferencedSinceUs - 1));  // Clock rollback.
    options.mode = Mode::kCollect;
    EXPECT_EQ(bool(options.validate(config, 0, 1)), selection == Selection::kAll);
  }
}

// `inspectionDueUs(record)` is the exact threshold at which `needsInspection(record, t)` turns true, across every pass
// configuration and record state: false before `*due`, true from `*due` onward, and always false when `nullopt`.
TEST(BlobKvCandidate, InspectionDueMatchesNeedsInspection) {
  using Mode = CandidatePassOptions::Mode;
  using Selection = CandidatePassOptions::Selection;
  const uint64_t now = (100_h).asUs().count();
  const std::vector<CandidatePassOptions> passes = {
      {.mode = Mode::kCheck},
      {.mode = Mode::kCheck, .selection = Selection::kNeedsObservation},
      {.mode = Mode::kReclaim},
      {.mode = Mode::kReclaim, .selection = Selection::kReadyToReclaim},
      {.mode = Mode::kReclaim, .selection = Selection::kFullyRetired},
  };
  const std::vector<uint64_t> times = {0, 1, now - (8_h).asUs().count(), now - (10_min).asUs().count(), now - 1, now};
  std::vector<ChunkCandidateRecord> records;
  for (const bool full : {false, true}) {
    for (const bool complete : {false, true}) {
      for (const uint64_t liveBytes : {uint64_t(0), uint64_t(1)}) {
        for (const uint64_t checkedAt : times) {
          for (const uint64_t unreferencedSince : times) {
            ChunkCandidateRecord record;
            record.offsets = {Varint64(0), Varint64(10)};
            record.retired = {0};
            if (full) ASSERT_TRUE(record.retire(0, 10));
            record.observationComplete = complete;
            record.liveBytes = liveBytes;
            record.checkedAtUs = checkedAt;
            record.unreferencedSinceUs = unreferencedSince;
            records.push_back(std::move(record));
          }
        }
      }
    }
  }
  const uint64_t later = (1000_h).asUs().count();
  for (const auto &options : passes) {
    for (const auto &record : records) {
      const std::optional<uint64_t> due = options.inspectionDueUs(record);
      if (!due) {
        for (const uint64_t t : {uint64_t(0), uint64_t(1), now, later}) {
          EXPECT_FALSE(options.needsInspection(record, t));
        }
        continue;
      }
      EXPECT_TRUE(options.needsInspection(record, *due));
      EXPECT_TRUE(options.needsInspection(record, std::max(*due, later)));
      if (*due > 0) {
        EXPECT_FALSE(options.needsInspection(record, 0));
        EXPECT_FALSE(options.needsInspection(record, *due - 1));
      }
    }
  }

  CandidatePassResult acc;
  acc += CandidatePassResult{.deferred = 2};
  EXPECT_EQ(acc.deferred, 2u);
  EXPECT_FALSE(acc.nextDueUs.has_value());
  acc += CandidatePassResult{.deferred = 1, .nextDueUs = 300};
  acc += CandidatePassResult{.deferred = 1, .nextDueUs = 100};
  acc += CandidatePassResult{.deferred = 1, .nextDueUs = 200};
  EXPECT_EQ(acc.deferred, 5u);
  EXPECT_EQ(acc.nextDueUs, std::optional<uint64_t>(100));
}

TEST(BlobKvCandidate, FullBitmapSelectionSkipsInspection) {
  using Mode = CandidatePassOptions::Mode;
  using Selection = CandidatePassOptions::Selection;
  const uint64_t now = (2_h).asUs().count();
  ChunkCandidateRecord record;
  record.offsets = {Varint64(0), Varint64(10), Varint64(20)};
  record.retired = {0};
  EXPECT_FALSE(record.fullyRetired());
  ASSERT_TRUE(record.retire(0, 10));
  EXPECT_FALSE(record.fullyRetired());
  ASSERT_TRUE(record.retire(10, 10));
  EXPECT_TRUE(record.fullyRetired());
  EXPECT_FALSE(ChunkCandidateRecord{}.fullyRetired());
  EXPECT_FALSE(record.zeroObserved());

  const CandidatePassOptions check{.mode = Mode::kCheck};
  const CandidatePassOptions observation{.mode = Mode::kCheck, .selection = Selection::kNeedsObservation};
  const CandidatePassOptions combined{.mode = Mode::kReclaim};
  const CandidatePassOptions due{.mode = Mode::kReclaim, .selection = Selection::kReadyToReclaim};
  // Without its zero observation: only an observing pass picks it up, to record one.
  EXPECT_TRUE(check.needsInspection(record, now));
  EXPECT_TRUE(observation.needsInspection(record, now));
  EXPECT_TRUE(combined.needsInspection(record, now));
  EXPECT_FALSE(due.needsInspection(record, now));
  // Observed but young: deferred everywhere, never rechecked on the check interval.
  record.observationComplete = true;
  record.checkedAtUs = now - check.checkInterval.asUs().count();
  record.unreferencedSinceUs = now - 1;
  EXPECT_TRUE(record.zeroObserved());
  for (const auto *options : {&check, &observation, &combined, &due}) {
    EXPECT_FALSE(options->needsInspection(record, now));
  }
  // Past the grace: only reclaim passes.
  record.unreferencedSinceUs = now - due.reclaimGrace.asUs().count();
  EXPECT_FALSE(check.needsInspection(record, now));
  EXPECT_FALSE(observation.needsInspection(record, now));
  EXPECT_TRUE(combined.needsInspection(record, now));
  EXPECT_TRUE(due.needsInspection(record, now));
  EXPECT_FALSE(due.needsInspection(record, record.unreferencedSinceUs - 1));  // Clock rollback.
}

TEST(BlobKvCandidate, FooterBoundariesExcludeGaps) {
  ReadFooterResult read{.exists = true, .blobLength = 4096};
  const auto table = Uuid::random();
  read.footer.tablePrefix = table.asString();
  read.footer.entries = {{.key = "b", .offset = 100, .size = 50, .crc32 = 0},
                         {.key = "a", .offset = 0, .size = 100, .crc32 = 0}};
  auto directory = footerDirectory(read, table);
  ASSERT_TRUE(directory);
  EXPECT_EQ(directory->offsets, (std::vector<Varint64>{0, 100, 150}));
  read.footer.entries[0].key = "a";
  directory = footerDirectory(read, table);
  ASSERT_FALSE(directory);
  EXPECT_NE(directory.error().describe().find("key_hex=61"), std::string::npos);
  read.footer.entries[0].key = "b";
  read.footer.entries[0].offset = 101;
  directory = footerDirectory(read, table);
  ASSERT_TRUE(directory);
  EXPECT_TRUE(directory->offsets.empty());
  EXPECT_EQ(directory->keys.size(), 2);  // Legacy inspection still checks non-contiguous owners.

  // The actual Blob tail, not the table maximum, bounds every payload range.
  read.blobLength = read.footer.wireSize() + 151;
  EXPECT_TRUE(footerDirectory(read, table));
  --read.blobLength;
  EXPECT_FALSE(footerDirectory(read, table));
  read.blobLength = read.footer.wireSize() - 1;
  EXPECT_FALSE(footerDirectory(read, table));

  // Persisted footer parser accepts keys up to kMaxConfigurableKeyLen (1024B) and rejects beyond.
  read.footer.entries = {{.key = std::string(kMaxConfigurableKeyLen, 'k'), .offset = 0, .size = 100, .crc32 = 0}};
  read.blobLength = read.footer.wireSize() + 100;
  EXPECT_TRUE(footerDirectory(read, table));
  read.footer.entries[0].key.push_back('x');
  read.blobLength = read.footer.wireSize() + 100;
  EXPECT_FALSE(footerDirectory(read, table));
}

TEST(BlobKvCandidate, FooterReadErrorDoesNotMeanMissing) {
  ReadFooterResult read;
  EXPECT_TRUE(read.isMissing());
  read.status = Status(StorageClientCode::kTimeout);
  EXPECT_FALSE(read.isMissing());
  read.exists = true;
  read.status = Status(StatusCode::kDataCorruption);
  EXPECT_FALSE(read.isMissing());
  read.status = Status::OK;
  EXPECT_FALSE(read.isMissing());
}

TEST(BlobKvCandidate, ObservationKeepsGraceStartAtOrBeforeCheckTime) {
  const uint64_t checkUs = (2_h).asUs().count();
  ChunkCandidateRecord record;
  for (uint64_t i = 0; i <= 1; ++i) record.offsets.emplace_back(i * 10);
  record.retired.resize(folly::Bits<uint64_t>::blockCount(1), 0);
  record.capacityBytes = 16;
  record.chainId = flat::ChainId(1);
  record.chunkChainTableId = 1;
  record.chunkChainTableVersion = 1;
  record.checkedAtUs = checkUs;
  record.observationComplete = true;
  record.unreferencedSinceUs = checkUs;
  ASSERT_TRUE(deserializeCandidateRecord(serde::serialize(record)));

  // A backward clock step restarts the wait instead of writing a grace start after the check time, which the
  // decoder rejects.
  record.recordObservation(checkUs - 1000, 0);
  EXPECT_EQ(record.checkedAtUs, checkUs - 1000);
  EXPECT_EQ(record.unreferencedSinceUs, checkUs - 1000);
  EXPECT_TRUE(deserializeCandidateRecord(serde::serialize(record)));

  // A forward zero-reference observation keeps the existing start; live bytes clear it.
  record.recordObservation(checkUs + 5000, 0);
  EXPECT_EQ(record.unreferencedSinceUs, checkUs - 1000);
  record.recordObservation(checkUs + 6000, 10);
  EXPECT_EQ(record.unreferencedSinceUs, 0);
  EXPECT_EQ(record.liveBytes, 10);
  EXPECT_TRUE(deserializeCandidateRecord(serde::serialize(record)));

  // An incomplete check, or an observation the decoder would reject, records no grace and no live bytes.
  record.recordObservation(checkUs + 7000, std::nullopt);
  EXPECT_FALSE(record.observationComplete);
  EXPECT_EQ(record.liveBytes, 0);
  EXPECT_EQ(record.unreferencedSinceUs, 0);
  EXPECT_TRUE(deserializeCandidateRecord(serde::serialize(record)));

  record.recordObservation(checkUs + 8000, record.capacityBytes + 1);
  EXPECT_FALSE(record.observationComplete);
  EXPECT_EQ(record.liveBytes, 0);
  EXPECT_EQ(record.unreferencedSinceUs, 0);
  EXPECT_TRUE(deserializeCandidateRecord(serde::serialize(record)));

  record.recordObservation(0, 0);
  EXPECT_FALSE(record.observationComplete);
  EXPECT_EQ(record.unreferencedSinceUs, 0);
  EXPECT_TRUE(deserializeCandidateRecord(serde::serialize(record)));

  // A full bitmap keeps its zero observation and grace start even when an incomplete or positive observation arrives.
  ASSERT_TRUE(record.retire(0, 10));
  ASSERT_TRUE(record.fullyRetired());
  record.recordObservation(checkUs + 9000, 0);
  EXPECT_TRUE(record.zeroObserved());
  EXPECT_EQ(record.unreferencedSinceUs, checkUs + 9000);
  record.recordObservation(checkUs + 10000, 10);
  EXPECT_TRUE(record.zeroObserved());
  EXPECT_EQ(record.liveBytes, 0);
  EXPECT_EQ(record.unreferencedSinceUs, checkUs + 9000);
  record.recordObservation(checkUs + 11000, std::nullopt);
  EXPECT_TRUE(record.zeroObserved());
  EXPECT_EQ(record.unreferencedSinceUs, checkUs + 9000);
  EXPECT_TRUE(deserializeCandidateRecord(serde::serialize(record)));
}

}  // namespace hf3fs::blob_kv::maintenance
