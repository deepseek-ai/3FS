#include <algorithm>
#include <array>
#include <fmt/core.h>

#include "client/blob_kv/LWW.h"
#include "client/blob_kv/Metrics.h"
#include "tests/blob_kv_e2e/BlobKvE2EFixture.h"

namespace hf3fs::testing {
using namespace hf3fs::blob_kv;

class BlobKvLWWTest : public BlobKvE2EFixture {
 protected:
  static KeyRecord record(uint64_t timestamp, bool tombstone = false) {
    KeyRecord value;
    value.tombstone = tombstone;
    value.createTimestampUs = timestamp;
    if (!tombstone) value.tags["version"] = std::to_string(timestamp);
    return value;
  }

  void writeRaw(const std::string &key, std::string_view serialized) {
    ASSERT_OK(writeRecord(makeMetaChunkId(table_, key), serialized));
  }

  Result<KeyStore::ReadResult> readRaw(const std::string &key) { return readRecord(makeMetaChunkId(table_, key)); }

  Result<LWWOutcome> publish(const std::string &key,
                             const KeyRecord &value,
                             LWWWritePolicy policy,
                             Deadline deadline,
                             RemoveRefHints &hints) {
    auto serialized = serde::serialize(value);
    LWWWriteEntry entry{
        .chunkId = makeMetaChunkId(table_, key),
        .data = bytes(serialized),
        .timestampUs = value.createTimestampUs,
    };
    auto results = folly::coro::blockingWait(
        executeLWWProtocol(keys(), table_, bkvConfig_, {&entry, 1}, policy, {}, deadline, hints));
    return std::move(results[0]);
  }

  static KeyRecord locatedRecord(uint64_t timestamp) {
    auto value = record(timestamp);
    value.locations.push_back({.chunkUuid = Uuid::random().asString(), .offset = 0, .size = 32});
    value.chunkChainTableId = 19;
    value.chunkChainTableVersion = 7;
    return value;
  }

  std::vector<PendingRecord> pendingForKey(const std::string &key) {
    std::vector<PendingRecord> records;
    auto scan = scanPending();
    EXPECT_TRUE(scan.hasValue());
    if (scan.hasError()) return {};
    EXPECT_EQ(scan->numReadFailed, 0u);
    EXPECT_EQ(scan->numInvalid, 0u);
    for (auto &item : scan->items) {
      if (std::find(item.record.keys.begin(), item.record.keys.end(), key) != item.record.keys.end()) {
        records.push_back(std::move(item.record));
      }
    }
    return records;
  }

  // Report the first committed write to `key` as the conflict a storage retry re-executing it returns.
  // The retry finds the write's own revision, or the replacement's when `replace` (may be empty)
  // overwrote the write first. `replace` does nested blocking IO on this KeyStore from the hook: safe
  // because the outer batch has finished, and the nested write is skipped since lostResponses_ is set.
  void loseCommitResponse(const std::string &key, std::function<void()> replace) {
    const auto id = makeMetaChunkId(table_, key);
    keys().TEST_setAfterStorageWrite([this, key, id, replace](std::span<storage::client::UpdateOp> writes) {
      for (auto &write : writes) {
        if (lostResponses_ || write.chunkId != id || !write.success()) continue;
        ++lostResponses_;
        ETag current = write.desiredTag;
        if (replace) {
          replace();
          auto raw = readRaw(key);
          ASSERT_OK(raw);
          current = raw->etag;
        }
        reportAsReplayed(
            write,
            write.expectedTag.empty() ? StorageClientCode::kChunkAlreadyExists : StorageClientCode::kChunkETagMismatch,
            current);
      }
    });
  }

  size_t lostResponses_ = 0;
};

TEST_F(BlobKvLWWTest, IdenticalRecordRewriteInvalidatesOldETag) {
  for (bool tombstone : {false, true}) {
    const std::string key = tombstone ? "etag-tombstone" : "etag-value";
    const auto serialized = serde::serialize(record(100, tombstone));
    writeRaw(key, serialized);
    auto before = readRaw(key);
    ASSERT_OK(before);
    ASSERT_TRUE(before->found);
    EXPECT_EQ(before->etag.size(), sizeof(Uuid::data));

    // Identical bytes (and timestamp) still constitute a new physical revision.
    writeRaw(key, serialized);
    auto after = readRaw(key);
    ASSERT_OK(after);
    ASSERT_TRUE(after->found);
    EXPECT_EQ(after->data, before->data);
    EXPECT_EQ(after->etag.size(), sizeof(Uuid::data));
    EXPECT_NE(after->etag, before->etag);

    KeyStore::WriteOp op{
        .chunkId = makeMetaChunkId(table_, key),
        .data = bytes(serialized),
        .expectedTag = before->etag,
    };
    ASSERT_OK(folly::coro::blockingWait(keys().batchWrite(table_, {&op, 1}, {}, Deadline::infinite())));
    EXPECT_EQ(op.result.code(), StorageClientCode::kChunkETagMismatch);
    EXPECT_EQ(op.resultEtag, after->etag);

    KeyStore::RemoveOp remove{.chunkId = op.chunkId, .expectedTag = before->etag, .result = Status::OK};
    ASSERT_OK(folly::coro::blockingWait(keys().batchRemove(table_, {&remove, 1}, {}, Deadline::infinite())));
    EXPECT_EQ(remove.result.code(), StorageClientCode::kChunkETagMismatch);
    EXPECT_EQ(remove.numRemoved, 0u);

    op.expectedTag = after->etag;
    ASSERT_OK(folly::coro::blockingWait(keys().batchWrite(table_, {&op, 1}, {}, Deadline::infinite())));
    ASSERT_TRUE(op.result.isOK()) << op.result.describe();
    EXPECT_NE(op.resultEtag, after->etag);
    auto committed = readRaw(key);
    ASSERT_OK(committed);
    ASSERT_TRUE(committed->found);
    EXPECT_EQ(committed->etag, op.resultEtag);
    EXPECT_EQ(committed->data, before->data);
  }
}

// Every policy against every existing state, before, at and after its timestamp. Only a confirmed
// replacement of a value with locations emits a RemoveRef hint.
TEST_F(BlobKvLWWTest, PolicyTimestampAndExistingStateMatrix) {
  enum class Existing { kAbsent, kValue, kTombstone, kLocatedValue };
  size_t caseId = 0;
  for (auto policy : {LWWWritePolicy::kUpsert, LWWWritePolicy::kPutIfAbsent, LWWWritePolicy::kDelete}) {
    for (auto state : {Existing::kAbsent, Existing::kValue, Existing::kTombstone, Existing::kLocatedValue}) {
      for (uint64_t timestamp : {100, 200, 300}) {
        const auto key = "lww-matrix-" + std::to_string(caseId++);
        SCOPED_TRACE(key);
        const bool value = state == Existing::kValue || state == Existing::kLocatedValue;
        const auto existing =
            state == Existing::kLocatedValue ? locatedRecord(200) : record(200, state == Existing::kTombstone);
        if (state != Existing::kAbsent) writeRaw(key, serde::serialize(existing));
        auto before = readRaw(key);
        ASSERT_OK(before);
        const auto incoming = record(timestamp, policy == LWWWritePolicy::kDelete);
        RemoveRefHints hints;
        auto result = publish(key, incoming, policy, Deadline::infinite(), hints);

        bool shouldWrite = false;
        if (state == Existing::kAbsent) {
          ASSERT_OK(result);
          EXPECT_EQ(*result, LWWOutcome::kFreshWrite);
          shouldWrite = true;
        } else if (value && policy == LWWWritePolicy::kPutIfAbsent) {
          ASSERT_OK(result);
          EXPECT_EQ(*result, LWWOutcome::kRejectedExists);
        } else if (timestamp > 200) {
          ASSERT_OK(result);
          EXPECT_EQ(*result, value ? LWWOutcome::kOverwrittenValue : LWWOutcome::kOverwrittenTombstone);
          shouldWrite = true;
        } else if ((value && policy == LWWWritePolicy::kDelete) ||
                   (state == Existing::kTombstone && policy != LWWWritePolicy::kDelete)) {
          ASSERT_OK(result);
          EXPECT_EQ(*result, value ? LWWOutcome::kRejectedByValue : LWWOutcome::kRejectedByTombstone);
          EXPECT_EQ(lwwStatus(*result).code(), StorageClientCode::kStaleVersion);
        } else {
          ASSERT_OK(result);
          EXPECT_EQ(*result, value ? LWWOutcome::kSkippedValue : LWWOutcome::kSkippedTombstone);
        }

        auto after = readRaw(key);
        ASSERT_OK(after);
        ASSERT_TRUE(after->found);
        const auto expected = serde::serialize(shouldWrite ? incoming : existing);
        EXPECT_EQ(after->data, std::vector<uint8_t>(expected.begin(), expected.end()));
        if (!shouldWrite) EXPECT_EQ(after->etag, before->etag);

        const bool hinted = shouldWrite && state == Existing::kLocatedValue;
        ASSERT_EQ(hints.records.size(), hinted ? 1 : 0);
        if (hinted) {
          EXPECT_EQ(hints.records[0].kind, PendingKind::kRemoveRef);
          EXPECT_EQ(hints.records[0].checkMode, PendingCheckMode::kHintKeysFirst);
          EXPECT_EQ(hints.records[0].keys, std::vector<std::string>{key});
          EXPECT_EQ(hints.records[0].chunkUuids, std::vector<std::string>{existing.locations[0].chunkUuid});
          EXPECT_EQ(hints.records[0].chunkChainTableId, existing.chunkChainTableId);
          EXPECT_EQ(hints.records[0].chunkChainTableVersion, existing.chunkChainTableVersion);
          EXPECT_EQ(hints.records[0].createTimestampUs, timestamp);
        }
      }
    }
  }
}

TEST_F(BlobKvLWWTest, ConflictingCASBatchConvergesToGreatestTimestamp) {
  RemoveRefHints hints;
  const std::string key = "lww-cas-batch";
  writeRaw(key, serde::serialize(record(50)));
  const std::array<uint64_t, 4> timestamps{300, 100, 400, 200};
  std::array<std::string, 4> serialized;
  std::array<LWWWriteEntry, 4> entries;
  for (size_t i = 0; i < entries.size(); ++i) {
    serialized[i] = serde::serialize(record(timestamps[i]));
    entries[i] = {.chunkId = makeMetaChunkId(table_, key), .data = bytes(serialized[i]), .timestampUs = timestamps[i]};
  }
  auto results = folly::coro::blockingWait(executeLWWProtocol(keys(),
                                                              table_,
                                                              bkvConfig_,
                                                              entries,
                                                              LWWWritePolicy::kUpsert,
                                                              {},
                                                              Deadline::fromTimeout(2'000'000),
                                                              hints));
  ASSERT_EQ(results.size(), entries.size());
  for (const auto &result : results) ASSERT_OK(result);
  auto after = readRaw(key);
  ASSERT_OK(after);
  const auto expected = serde::serialize(record(400));
  EXPECT_EQ(after->data, std::vector<uint8_t>(expected.begin(), expected.end()));
}

TEST_F(BlobKvLWWTest, ConflictsDoNotBlockUnrelatedKeysInBatch) {
  RemoveRefHints hints;
  constexpr size_t count = 16;
  std::array<std::string, count> names;
  std::array<std::string, count> serialized;
  std::array<LWWWriteEntry, count> entries;
  for (size_t i = 0; i < count; ++i) {
    names[i] = "lww-mixed-batch-" + std::to_string(i);
    if (i % 2 == 0) writeRaw(names[i], serde::serialize(record(100)));
    serialized[i] = serde::serialize(record(200));
    entries[i] = {.chunkId = makeMetaChunkId(table_, names[i]), .data = bytes(serialized[i]), .timestampUs = 200};
  }
  auto results = folly::coro::blockingWait(executeLWWProtocol(keys(),
                                                              table_,
                                                              bkvConfig_,
                                                              entries,
                                                              LWWWritePolicy::kPutIfAbsent,
                                                              {},
                                                              Deadline::fromTimeout(2'000'000),
                                                              hints));
  ASSERT_EQ(results.size(), count);
  for (size_t i = 0; i < count; ++i) {
    SCOPED_TRACE(i);
    ASSERT_OK(results[i]);
    EXPECT_EQ(*results[i], i % 2 == 0 ? LWWOutcome::kRejectedExists : LWWOutcome::kFreshWrite);
    auto raw = readRaw(names[i]);
    ASSERT_OK(raw);
    ASSERT_TRUE(raw->found);
    const auto expected = serde::serialize(record(i % 2 == 0 ? 100 : 200));
    EXPECT_EQ(raw->data, std::vector<uint8_t>(expected.begin(), expected.end()));
  }
}

TEST_F(BlobKvLWWTest, EqualTimestampDoesNotReplaceDifferentValue) {
  RemoveRefHints hints;
  const std::string key = "lww-equal-timestamp";
  const auto first = record(200);
  ASSERT_OK(publish(key, first, LWWWritePolicy::kUpsert, Deadline::infinite(), hints));
  auto before = readRaw(key);
  ASSERT_OK(before);
  auto different = first;
  different.tags["different"] = "payload";
  auto result = publish(key, different, LWWWritePolicy::kUpsert, Deadline::infinite(), hints);
  ASSERT_OK(result);
  EXPECT_EQ(*result, LWWOutcome::kSkippedValue);
  auto after = readRaw(key);
  ASSERT_OK(after);
  EXPECT_EQ(after->data, before->data);
  EXPECT_EQ(after->etag, before->etag);
}

TEST_F(BlobKvLWWTest, LatePutAndDeleteCannotUndoDeleteRecreateSequence) {
  RemoveRefHints hints;
  const std::string key = "lww-delete-recreate";
  ASSERT_OK(publish(key, record(100), LWWWritePolicy::kUpsert, Deadline::infinite(), hints));
  ASSERT_OK(publish(key, record(300, true), LWWWritePolicy::kDelete, Deadline::infinite(), hints));
  auto lostPut = publish(key, record(200), LWWWritePolicy::kUpsert, Deadline::infinite(), hints);
  ASSERT_OK(lostPut);
  EXPECT_EQ(*lostPut, LWWOutcome::kRejectedByTombstone);
  ASSERT_OK(publish(key, record(400), LWWWritePolicy::kPutIfAbsent, Deadline::infinite(), hints));
  auto before = readRaw(key);
  ASSERT_OK(before);
  auto lostDelete = publish(key, record(300, true), LWWWritePolicy::kDelete, Deadline::infinite(), hints);
  ASSERT_OK(lostDelete);
  EXPECT_EQ(*lostDelete, LWWOutcome::kRejectedByValue);
  auto stalePut = publish(key, record(200), LWWWritePolicy::kUpsert, Deadline::infinite(), hints);
  ASSERT_OK(stalePut);
  EXPECT_EQ(*stalePut, LWWOutcome::kSkippedValue);
  auto after = readRaw(key);
  ASSERT_OK(after);
  EXPECT_EQ(after->data, before->data);
  EXPECT_EQ(after->etag, before->etag);
}

TEST_F(BlobKvLWWTest, CorruptExistingRecordIsNeverOverwritten) {
  RemoveRefHints hints;
  for (bool malformedTombstone : {false, true}) {
    const auto key = "lww-corrupt-" + std::to_string(malformedTombstone);
    auto invalid = record(100, true);
    invalid.tags["invalid"] = "tombstone";
    writeRaw(key, malformedTombstone ? serde::serialize(invalid) : "invalid-record");
    auto before = readRaw(key);
    ASSERT_OK(before);
    for (auto policy : {LWWWritePolicy::kUpsert, LWWWritePolicy::kPutIfAbsent, LWWWritePolicy::kDelete}) {
      auto result = publish(key, record(200, policy == LWWWritePolicy::kDelete), policy, Deadline::infinite(), hints);
      ASSERT_TRUE(result.hasError());
    }
    auto after = readRaw(key);
    ASSERT_OK(after);
    EXPECT_EQ(after->data, before->data);
    EXPECT_EQ(after->etag, before->etag);
  }
}

// Neither a failed read nor an expired deadline is treated as absence: nothing is published or hinted.
TEST_F(BlobKvLWWTest, ReadFailureAndExpiredDeadlinePublishNothing) {
  RemoveRefHints hints;
  const std::string key = "lww-read-failure";
  writeRaw(key, serde::serialize(locatedRecord(100)));
  auto before = readRaw(key);
  ASSERT_OK(before);
  keys().TEST_setBatchReadError(Status(StorageClientCode::kTimeout));
  auto result = publish(key, record(200), LWWWritePolicy::kUpsert, Deadline::infinite(), hints);
  keys().TEST_setBatchReadError(std::nullopt);
  ASSERT_ERROR(result, StorageClientCode::kTimeout);
  ASSERT_ERROR(publish(key, record(200, true), LWWWritePolicy::kDelete, Deadline::fromTimeout(0), hints),
               StorageClientCode::kTimeout);
  auto after = readRaw(key);
  ASSERT_OK(after);
  EXPECT_EQ(after->data, before->data);
  EXPECT_EQ(after->etag, before->etag);

  for (auto policy : {LWWWritePolicy::kUpsert, LWWWritePolicy::kPutIfAbsent, LWWWritePolicy::kDelete}) {
    const auto absent = "lww-expired-" + std::to_string(static_cast<int>(policy));
    ASSERT_ERROR(
        publish(absent, record(200, policy == LWWWritePolicy::kDelete), policy, Deadline::fromTimeout(0), hints),
        StorageClientCode::kTimeout);
    auto raw = readRaw(absent);
    ASSERT_OK(raw);
    EXPECT_FALSE(raw->found);
  }
  EXPECT_TRUE(hints.records.empty());
}

// A newer existing value or tombstone wins over foreground writes of every value shape.
TEST_F(BlobKvLWWTest, ForegroundWritesRespectNewerRecord) {
  const std::array<size_t, 3> sizes{0, 128, bkvConfig_.chunkDataCapacity() + 1};
  const uint64_t future = UtcTime::now().toMicroseconds() + 3'600'000'000ULL;
  for (bool tombstone : {false, true}) {
    for (size_t i = 0; i < sizes.size(); ++i) {
      const auto key = fmt::format("lww-foreground-{}-{}", tombstone, i);
      SCOPED_TRACE(key);
      std::vector<uint8_t> original(32, 0x41);
      if (tombstone) {
        writeRaw(key, serde::serialize(record(future, true)));
      } else {
        ASSERT_OK(put(key, original));
        auto current = getMeta(key);
        ASSERT_OK(current);
        ASSERT_TRUE(current->has_value());
        auto newer = (*current)->meta;
        newer.createTimestampUs = future;
        writeRaw(key, serde::serialize(newer));
      }
      auto before = readRaw(key);
      ASSERT_OK(before);
      std::vector<uint8_t> replacement(sizes[i], 0x42);
      if (tombstone) {
        ASSERT_ERROR(put(key, replacement), StorageClientCode::kStaleVersion);
        ASSERT_ERROR(putIfAbsent(key, replacement), StorageClientCode::kStaleVersion);
        auto deleted = del(key);
        ASSERT_OK(deleted);
        EXPECT_FALSE(deleted->found);
        for (auto value : {get(key), getMeta(key)}) {
          ASSERT_OK(value);
          EXPECT_FALSE(value->has_value());
        }
      } else {
        const auto metricTags = tableMetricTag(table_, "put");
        std::vector<monitor::Sample> samples;
        data_bytes.getRecoderWithTag(metricTags)->collect(samples);
        samples.clear();
        ASSERT_OK(put(key, replacement));
        data_bytes.getRecoderWithTag(metricTags)->collect(samples);
        EXPECT_TRUE(samples.empty());  // Successful LWW skips publish no logical bytes.
        ASSERT_ERROR(putIfAbsent(key, replacement), StorageClientCode::kChunkAlreadyExists);
        ASSERT_ERROR(del(key), StorageClientCode::kStaleVersion);
        auto value = get(key);
        ASSERT_OK(value);
        ASSERT_TRUE(value->has_value());
        EXPECT_EQ((*value)->data, original);
      }
      auto after = readRaw(key);
      ASSERT_OK(after);
      EXPECT_EQ(after->data, before->data);
      EXPECT_EQ(after->etag, before->etag);
    }
  }
}

TEST_F(BlobKvLWWTest, RemoveRefUsesTheSuccessfulRetryBeforeImage) {
  const std::string key = "hint-successful-retry";
  const auto original = locatedRecord(100);
  const auto intervening = locatedRecord(200);
  writeRaw(key, serde::serialize(original));
  std::array<KeyRecord, 2> desired{locatedRecord(300), locatedRecord(400)};
  std::array<std::string, 2> serialized;
  std::array<LWWWriteEntry, 2> entries;
  for (size_t i = 0; i < entries.size(); ++i) {
    serialized[i] = serde::serialize(desired[i]);
    entries[i] = {.chunkId = makeMetaChunkId(table_, key),
                  .data = bytes(serialized[i]),
                  .timestampUs = desired[i].createTimestampUs};
  }
  RemoveRefHints hints;
  size_t reads = 0;
  keys().TEST_setBeforeBatchRead([&](std::span<const ChunkId>) {
    // Both initial attempts read original; replace it before the loser's retry.
    if (++reads == 2) writeRaw(key, serde::serialize(intervening));
  });
  auto results = folly::coro::blockingWait(executeLWWProtocol(keys(),
                                                              table_,
                                                              bkvConfig_,
                                                              entries,
                                                              LWWWritePolicy::kUpsert,
                                                              {},
                                                              Deadline::fromTimeout(2'000'000),
                                                              hints));
  EXPECT_EQ(reads, 2u);
  ASSERT_EQ(results.size(), 2);
  for (const auto &result : results) {
    ASSERT_OK(result);
    EXPECT_EQ(*result, LWWOutcome::kOverwrittenValue);
  }
  ASSERT_EQ(hints.records.size(), 2);
  EXPECT_EQ(hints.records[0].chunkUuids, std::vector<std::string>{original.locations[0].chunkUuid});
  EXPECT_EQ(hints.records[1].chunkUuids, std::vector<std::string>{intervening.locations[0].chunkUuid});
  std::array<uint64_t, 2> timestamps{hints.records[0].createTimestampUs, hints.records[1].createTimestampUs};
  std::sort(timestamps.begin(), timestamps.end());
  EXPECT_EQ(timestamps, (std::array{desired[0].createTimestampUs, desired[1].createTimestampUs}));
}

TEST_F(BlobKvLWWTest, RemoveRefOwnsEmptyKeyAndUniqueOldUuids) {
  auto old = locatedRecord(100);
  old.locations.push_back(old.locations[0]);
  old.locations.push_back({.chunkUuid = Uuid::random().asString(), .offset = 0, .size = 16});
  writeRaw("", serde::serialize(old));
  RemoveRefHints hints;
  ASSERT_OK(publish("", record(200), LWWWritePolicy::kUpsert, Deadline::infinite(), hints));
  ASSERT_EQ(hints.records.size(), 1);
  ASSERT_OK(validatePendingRecord(hints.records[0]));
  EXPECT_EQ(hints.records[0].keys, std::vector<std::string>{""});
  auto expected = std::vector<std::string>{old.locations[0].chunkUuid, old.locations[2].chunkUuid};
  std::sort(expected.begin(), expected.end());
  EXPECT_EQ(hints.records[0].chunkUuids, expected);
}

TEST_F(BlobKvLWWTest, RemoveRefAppendsAcrossPublications) {
  const std::string key = "hint-append";
  const auto first = locatedRecord(100);
  const auto second = locatedRecord(200);
  writeRaw(key, serde::serialize(first));
  RemoveRefHints hints;
  ASSERT_OK(publish(key, second, LWWWritePolicy::kUpsert, Deadline::infinite(), hints));
  ASSERT_OK(publish(key, record(300, true), LWWWritePolicy::kDelete, Deadline::infinite(), hints));
  ASSERT_EQ(hints.records.size(), 2u);
  EXPECT_EQ(hints.records[0].chunkUuids, std::vector<std::string>{first.locations[0].chunkUuid});
  EXPECT_EQ(hints.records[0].createTimestampUs, 200u);
  EXPECT_EQ(hints.records[1].chunkUuids, std::vector<std::string>{second.locations[0].chunkUuid});
  EXPECT_EQ(hints.records[1].createTimestampUs, 300u);
}

TEST_F(BlobKvLWWTest, RemoveRefWriteFailureOrExpiryLeavesCommittedWritesIntact) {
  for (bool expired : {false, true}) {
    const auto key = "hint-write-failed-" + std::to_string(expired);
    writeRaw(key, serde::serialize(locatedRecord(100)));
    const auto desired = record(200, true);
    RemoveRefHints hints;
    auto result = publish(key, desired, LWWWritePolicy::kDelete, Deadline::infinite(), hints);
    ASSERT_OK(result);
    EXPECT_EQ(*result, LWWOutcome::kOverwrittenValue);
    ASSERT_EQ(hints.records.size(), 1u);
    const auto maxBytes = bkvConfig_.key_max_meta_chunk_size();
    if (!expired) bkvConfig_.set_key_max_meta_chunk_size(1);
    folly::coro::blockingWait(writeRemoveRefHints(keys(),
                                                  table_,
                                                  hints.records,
                                                  {},
                                                  expired ? Deadline::fromTimeout(0) : Deadline::infinite()));
    bkvConfig_.set_key_max_meta_chunk_size(maxBytes);
    EXPECT_TRUE(pendingForKey(key).empty());
    auto raw = readRaw(key);
    ASSERT_OK(raw);
    const auto expected = serde::serialize(desired);
    EXPECT_EQ(raw->data, std::vector<uint8_t>(expected.begin(), expected.end()));
  }
}

TEST_F(BlobKvLWWTest, ForegroundSuccessSurvivesOversizedHint) {
  const auto old = serde::serialize(locatedRecord(100));
  auto config = bkvConfig_.clone();
  auto started = startClient(config, bkvClientConfig_);
  ASSERT_OK(started);
  auto &client = **started;
  // The Client borrows its config; shrinking it below the minimum after start makes the RemoveRef hint oversized.
  config.set_key_max_meta_chunk_size(old.size());
  for (bool deleting : {false, true}) {
    const std::string key(kMaxKeyLen, deleting ? 'd' : 'p');
    writeRaw(key, old);
    if (deleting) {
      const DeleteReq request{.key = key};
      auto result = folly::coro::blockingWait(client.batchDelete(table_, {&request, 1}, std::nullopt));
      ASSERT_EQ(result.size(), 1u);
      ASSERT_OK(result[0]);
      EXPECT_TRUE(result[0]->found);
    } else {
      const PutReq request{.key = key, .data = nullptr, .size = 0};
      auto result = folly::coro::blockingWait(client.batchPut(table_, {&request, 1}, true, std::nullopt));
      ASSERT_EQ(result.size(), 1u);
      ASSERT_OK(result[0]);
    }
    EXPECT_TRUE(pendingForKey(key).empty());
    auto raw = readRaw(key);
    ASSERT_OK(raw);
    ASSERT_TRUE(raw->found);
    auto current =
        KeyRecord::unpackFrom(std::string_view(reinterpret_cast<const char *>(raw->data.data()), raw->data.size()));
    ASSERT_OK(current);
    EXPECT_EQ(current->tombstone, deleting);
    EXPECT_TRUE(current->locations.empty());
  }
}

TEST_F(BlobKvLWWTest, ForegroundPutZeroPutAndDeleteRecordAllOldParts) {
  for (int mode = 0; mode < 3; ++mode) {
    const auto key = "hint-foreground-" + std::to_string(mode);
    SCOPED_TRACE(key);
    std::vector<uint8_t> original(bkvConfig_.chunkDataCapacity() + 1, 0x41);
    ASSERT_OK(put(key, original));
    auto before = getMeta(key);
    ASSERT_OK(before);
    ASSERT_TRUE(before->has_value());
    const auto old = (*before)->meta;
    ASSERT_EQ(old.locations.size(), 2);
    if (mode == 2) {
      auto removed = del(key);
      ASSERT_OK(removed);
      EXPECT_TRUE(removed->found);
    } else {
      ASSERT_OK(put(key, std::vector<uint8_t>(mode == 0 ? 128 : 0, 0x42)));
    }
    auto pending = pendingForKey(key);
    // Successful foreground allocation cleanup must not remove the separate hint.
    ASSERT_EQ(pending.size(), 1);
    EXPECT_EQ(pending[0].kind, PendingKind::kRemoveRef);
    EXPECT_EQ(pending[0].checkMode, PendingCheckMode::kHintKeysFirst);
    EXPECT_EQ(pending[0].keys, std::vector<std::string>{key});
    EXPECT_EQ(pending[0].chunkChainTableId, old.chunkChainTableId);
    EXPECT_EQ(pending[0].chunkChainTableVersion, old.chunkChainTableVersion);
    std::vector<std::string> expected;
    for (const auto &location : old.locations) expected.push_back(location.chunkUuid);
    std::sort(expected.begin(), expected.end());
    EXPECT_EQ(pending[0].chunkUuids, expected);
  }
}

TEST_F(BlobKvLWWTest, MixedPutRecordsHintsFromBothPublicationPhases) {
  const std::array<std::string, 2> keys{"hint-mixed-value", "hint-mixed-zero"};
  std::array<KeyRecord, 2> old;
  for (size_t i = 0; i < keys.size(); ++i) {
    ASSERT_OK(put(keys[i], std::vector<uint8_t>(128, 0x41)));
    auto before = getMeta(keys[i]);
    ASSERT_OK(before);
    ASSERT_TRUE(before->has_value());
    old[i] = (*before)->meta;
  }
  const uint8_t data = 0x42;
  const std::array<PutReq, 2> requests{
      PutReq{.key = keys[0], .data = &data, .size = 1},
      PutReq{.key = keys[1], .data = nullptr, .size = 0},
  };
  auto results = putAll(requests);
  ASSERT_EQ(results.size(), keys.size());
  for (size_t i = 0; i < keys.size(); ++i) {
    ASSERT_OK(results[i]);
    // Both phases' hints share one record; each key's ref names its own old location.
    auto pending = pendingForKey(keys[i]);
    ASSERT_EQ(pending.size(), 1u);
    EXPECT_EQ(pending[0].kind, PendingKind::kRemoveRef);
    EXPECT_EQ(pending[0].keys.size(), keys.size());
    size_t refs = 0;
    for (const auto &ref : pending[0].refs) {
      if (pending[0].keys[ref.keyIndex] != keys[i]) continue;
      ++refs;
      EXPECT_EQ(pending[0].chunkUuids[ref.chunkIndex], old[i].locations[0].chunkUuid);
      EXPECT_EQ(uint64_t(ref.offset), old[i].locations[0].offset);
    }
    EXPECT_EQ(refs, 1u);
    auto after = getMeta(keys[i]);
    ASSERT_OK(after);
    ASSERT_TRUE(after->has_value());
    EXPECT_EQ(pending[0].createTimestampUs, (*after)->meta.createTimestampUs);
  }
}

// KeyStore reports a replayed own commit as committed, so LWW publishes it instead of reading its own
// record back as an equal-timestamp skip or, for put-if-absent, an existing key.
TEST_F(BlobKvLWWTest, OwnCommittedWriteIsPublished) {
  enum class Existing { kAbsent, kValue };
  struct Case {
    std::string key;
    LWWWritePolicy policy;
    Existing existing;
    LWWOutcome outcome;
  };
  const std::array<Case, 5> cases{
      Case{"own-create", LWWWritePolicy::kUpsert, Existing::kAbsent, LWWOutcome::kFreshWrite},
      Case{"own-create-if-absent", LWWWritePolicy::kPutIfAbsent, Existing::kAbsent, LWWOutcome::kFreshWrite},
      Case{"own-cas", LWWWritePolicy::kUpsert, Existing::kValue, LWWOutcome::kOverwrittenValue},
      Case{"own-tombstone-create", LWWWritePolicy::kDelete, Existing::kAbsent, LWWOutcome::kFreshWrite},
      Case{"own-tombstone-cas", LWWWritePolicy::kDelete, Existing::kValue, LWWOutcome::kOverwrittenValue},
  };
  for (const auto &c : cases) {
    SCOPED_TRACE(c.key);
    const auto old = locatedRecord(100);
    if (c.existing == Existing::kValue) writeRaw(c.key, serde::serialize(old));
    lostResponses_ = 0;
    takeReplayedCommits("meta");
    loseCommitResponse(c.key, {});

    const auto desired = record(200, c.policy == LWWWritePolicy::kDelete);
    RemoveRefHints hints;
    auto result = publish(c.key, desired, c.policy, Deadline::fromTimeout(2'000'000), hints);
    EXPECT_EQ(lostResponses_, 1u);
    EXPECT_EQ(takeReplayedCommits("meta"), 1);
    ASSERT_OK(result);
    EXPECT_EQ(*result, c.outcome);

    auto raw = readRaw(c.key);
    ASSERT_OK(raw);
    const auto expected = serde::serialize(desired);
    EXPECT_EQ(raw->data, std::vector<uint8_t>(expected.begin(), expected.end()));
    // The committed CAS keeps its RemoveRef, exactly once.
    if (c.existing == Existing::kValue) {
      ASSERT_EQ(hints.records.size(), 1u);
      EXPECT_EQ(hints.records[0].chunkUuids, std::vector<std::string>{old.locations[0].chunkUuid});
      EXPECT_EQ(hints.records[0].createTimestampUs, desired.createTimestampUs);
    } else {
      EXPECT_TRUE(hints.records.empty());
    }
  }
}

// Only the reported current revision proves a commit: once another writer replaced it before the
// conflict was reported, LWW arbitrates as usual.
TEST_F(BlobKvLWWTest, OwnWriteReplacedBeforeConflictIsArbitrated) {
  const std::string key = "own-replaced";
  const auto newer = record(300);
  lostResponses_ = 0;
  takeReplayedCommits("meta");
  loseCommitResponse(key, [&] { writeRaw(key, serde::serialize(newer)); });
  RemoveRefHints hints;
  auto result = publish(key, record(200), LWWWritePolicy::kUpsert, Deadline::fromTimeout(2'000'000), hints);
  EXPECT_EQ(lostResponses_, 1u);
  EXPECT_EQ(takeReplayedCommits("meta"), 0);
  ASSERT_OK(result);
  EXPECT_EQ(*result, LWWOutcome::kSkippedValue);
  auto raw = readRaw(key);
  ASSERT_OK(raw);
  const auto expected = serde::serialize(newer);
  EXPECT_EQ(raw->data, std::vector<uint8_t>(expected.begin(), expected.end()));
}

}  // namespace hf3fs::testing
