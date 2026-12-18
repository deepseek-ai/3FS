#include "client/blob_kv/LWW.h"

#include <algorithm>
#include <folly/container/F14Map.h>
#include <folly/container/F14Set.h>
#include <folly/experimental/coro/Sleep.h>
#include <iterator>
#include <numeric>

#include "client/blob_kv/KeyStore.h"
#include "client/blob_kv/Metrics.h"

namespace hf3fs::blob_kv {

// Consume this key's decoded old UUIDs and route for inspection, not permission to delete
// those chunks. This only builds an in-memory hint; it performs no IO.
std::optional<PendingRecord> captureRemoveRef(const ChunkId &id, KeyRecord &&previous, const TableConfig &config) {
  if (previous.tombstone || previous.locations.empty()) return std::nullopt;
  PendingRecord record;
  record.kind = PendingKind::kRemoveRef;
  record.checkMode = PendingCheckMode::kHintKeysFirst;
  record.keys.emplace_back(parseMetaChunkId(id).second);
  record.chunkChainTableId = previous.chunkChainTableId;
  record.chunkChainTableVersion = previous.chunkChainTableVersion;
  record.chunkUuids.reserve(previous.locations.size());
  const auto valid =
      validateLocations(previous, config.chunk_size(), config.max_value_size(), config.chunkDataCapacity());
  // The old revision is no longer needed: sort locations together so refs keep their UUID association.
  std::sort(previous.locations.begin(), previous.locations.end(), [](const auto &a, const auto &b) {
    return a.chunkUuid < b.chunkUuid;
  });
  if (valid) record.refs.reserve(previous.locations.size());
  for (auto &loc : previous.locations) {
    if (record.chunkUuids.empty() || record.chunkUuids.back() != loc.chunkUuid) {
      record.chunkUuids.push_back(std::move(loc.chunkUuid));
    }
    if (valid)
      record.refs.push_back({.chunkIndex = Varint32(record.chunkUuids.size() - 1),
                             .keyIndex = Varint32(0),
                             .offset = loc.offset,
                             .size = loc.size});
  }
  if (validatePendingRecord(record).hasError()) {
    record.refs.clear();
  }
  return record;
}

namespace {

// The HDD chain table version a Pending's chunks were written under. Maintenance finds every chunk of a record on its
// chain through this one version, so only hints written under the same version can share a record.
struct ChunkChainTable {
  uint32_t id;
  uint32_t version;

  auto operator<=>(const ChunkChainTable &) const = default;
};

ChunkChainTable chunkChainTableOf(const PendingRecord &hint) {
  return {.id = static_cast<uint32_t>(hint.chunkChainTableId),
          .version = static_cast<uint32_t>(hint.chunkChainTableVersion)};
}

// Upper bounds of a RemoveRef's serde encoding, part by part: a record filled by them encodes within their sum.
constexpr size_t kRecordEncodingBound = 64;  // Kind, check mode, time, chain table and the array counts.
constexpr size_t kChunkEncodingBound = sizeof(Uuid) + 5;
constexpr size_t kRefEncodingBound = 32;  // Two Varint32, two Varint64 and the element's own framing.
constexpr size_t keyEncodingBound(std::string_view key) { return key.size() + 5; }

// Builds one RemoveRef from consecutive hints written under one chunk chain table. Members stay where they are, viewed
// in place, until build() moves each of their keys, chunk UUIDs and refs into the record exactly once.
class RemoveRefBuilder {
 public:
  explicit RemoveRefBuilder(ChunkChainTable chunkChainTable)
      : chunkChainTable_(chunkChainTable) {}

  // The bound of the record's encoding with `hint` added, or nullopt when `hint` cannot join: another chunk chain
  // table, a key already here, or past kInlineValueMaxSize. A builder without members takes any hint.
  std::optional<size_t> encodingBoundWith(const PendingRecord &hint) const {
    const bool empty = members_.empty();
    if (!empty && chunkChainTableOf(hint) != chunkChainTable_) return std::nullopt;
    size_t bound = encodingBound_ + hint.refs.size() * kRefEncodingBound;
    for (const std::string &key : hint.keys) {
      // A key replaced twice is two hints: a record lists each key once (validatePendingRecord), and consuming it
      // counts one live key gone per key listed.
      if (keys_.contains(key)) return std::nullopt;
      bound += keyEncodingBound(key);
    }
    for (const std::string &chunk : hint.chunkUuids) {
      if (!chunkIndices_.contains(chunk)) bound += kChunkEncodingBound;
    }
    if (!empty && bound > kInlineValueMaxSize) return std::nullopt;
    return bound;
  }

  // Adds `hint`, with the bound encodingBoundWith gave. It must stay in place, unchanged, until build().
  void add(PendingRecord &hint, size_t encodingBound) {
    members_.push_back(&hint);
    keys_.insert(hint.keys.begin(), hint.keys.end());
    for (std::string &chunk : hint.chunkUuids) {
      const auto [it, inserted] = chunkIndices_.try_emplace(chunk, static_cast<uint32_t>(firstChunkUuids_.size()));
      if (inserted) firstChunkUuids_.push_back(&chunk);
    }
    refCount_ += hint.refs.size();
    createTimestampUs_ = std::max(createTimestampUs_, hint.createTimestampUs);
    encodingBound_ = encodingBound;
  }

  // Moves the members into one record: keys in member order, chunks in first-seen order, refs renumbered to both.
  PendingRecord build() && {
    PendingRecord record;
    record.kind = PendingKind::kRemoveRef;
    record.checkMode = PendingCheckMode::kHintKeysFirst;
    record.createTimestampUs = createTimestampUs_;
    record.chunkChainTableId = chunkChainTable_.id;
    record.chunkChainTableVersion = chunkChainTable_.version;
    record.keys.reserve(keys_.size());
    record.refs.reserve(refCount_);
    for (PendingRecord *hint : members_) {
      const uint32_t firstKey = static_cast<uint32_t>(record.keys.size());
      // Chunk UUIDs move last: the index lookups view them.
      for (const PendingRef &ref : hint->refs) {
        record.refs.push_back({.chunkIndex = Varint32(chunkIndices_.at(hint->chunkUuids[ref.chunkIndex])),
                               .keyIndex = Varint32(firstKey + ref.keyIndex),
                               .offset = ref.offset,
                               .size = ref.size});
      }
      std::move(hint->keys.begin(), hint->keys.end(), std::back_inserter(record.keys));
    }
    record.chunkUuids.reserve(firstChunkUuids_.size());
    for (std::string *chunk : firstChunkUuids_) record.chunkUuids.push_back(std::move(*chunk));
    return record;
  }

 private:
  ChunkChainTable chunkChainTable_;
  std::vector<PendingRecord *> members_;
  size_t encodingBound_ = kRecordEncodingBound;
  size_t refCount_ = 0;
  uint64_t createTimestampUs_ = 0;
  // Views into the members' strings, valid until build() moves them.
  folly::F14FastSet<std::string_view> keys_;
  folly::F14FastMap<std::string_view, uint32_t> chunkIndices_;  // Index in the record, in first-seen order.
  std::vector<std::string *> firstChunkUuids_;                  // The first member string of each chunk, by index.
};

}  // namespace

std::vector<PendingRecord> mergeRemoveRefHints(std::vector<PendingRecord> hints) {
  // Hints without refs keep their own records. The rest go by chunk chain table, then first chunk, so a chunk's refs
  // land together.
  const auto withRefs =
      std::partition(hints.begin(), hints.end(), [](const PendingRecord &hint) { return hint.refs.empty(); });
  std::sort(withRefs, hints.end(), [](const PendingRecord &a, const PendingRecord &b) {
    if (const auto order = chunkChainTableOf(a) <=> chunkChainTableOf(b); order != 0) return order < 0;
    return a.chunkUuids.front() < b.chunkUuids.front();
  });
  // `hints` is not resized below: builders view its records in place.
  std::vector<PendingRecord> records(std::make_move_iterator(hints.begin()), std::make_move_iterator(withRefs));
  std::optional<RemoveRefBuilder> builder;
  for (auto hint = withRefs; hint != hints.end(); ++hint) {
    std::optional<size_t> encodingBound = builder ? builder->encodingBoundWith(*hint) : std::nullopt;
    if (!encodingBound) {
      if (builder) records.push_back(std::move(*builder).build());
      builder.emplace(chunkChainTableOf(*hint));
      encodingBound = builder->encodingBoundWith(*hint);
    }
    builder->add(*hint, *encodingBound);
  }
  if (builder) records.push_back(std::move(*builder).build());
  return records;
}

CoTask<void> writeRemoveRefHints(KeyStore &keyStore,
                                 Uuid table,
                                 std::vector<PendingRecord> hints,
                                 const flat::UserInfo &userInfo,
                                 Deadline deadline) {
  if (hints.empty()) co_return;
  if (deadline.expired()) {
    remove_ref_dropped.addSample(hints.size());
    co_return;
  }
  const size_t invalidHints =
      std::erase_if(hints, [](const PendingRecord &hint) { return validatePendingRecord(hint).hasError(); });
  if (invalidHints) remove_ref_dropped.addSample(invalidHints);
  const std::vector<PendingRecord> records = mergeRemoveRefHints(std::move(hints));
  // Encoded in full first: the write ops' data spans point into `encoded`, which must not grow after that.
  std::vector<std::string> encoded;
  encoded.reserve(records.size());
  for (const PendingRecord &record : records) encoded.push_back(serde::serialize(record));
  std::vector<KeyStore::WriteOp> ops;
  ops.reserve(encoded.size());
  for (const std::string &bytes : encoded) {
    ops.push_back({.chunkId = makePendingChunkId(table, Uuid::random()),
                   .data = {reinterpret_cast<const uint8_t *>(bytes.data()), bytes.size()},
                   .failIfExists = true});
  }
  Result<Void> written = co_await keyStore.batchWrite(table, ops, userInfo, deadline);
  // A hint names one key, so a record's keys count its hints.
  uint64_t hintsTotal = 0;
  uint64_t hintsWritten = 0;
  for (size_t i = 0; i < ops.size(); ++i) {
    hintsTotal += records[i].keys.size();
    if (!written.hasError() && ops[i].result.isOK()) hintsWritten += records[i].keys.size();
  }
  remove_ref_written.addSample(hintsWritten);
  remove_ref_failed.addSample(hintsTotal - hintsWritten);
}

Status lwwStatus(LWWOutcome outcome) {
  switch (outcome) {
    case LWWOutcome::kRejectedExists:
      return Status(StorageClientCode::kChunkAlreadyExists, "key already exists");
    case LWWOutcome::kRejectedByTombstone:
      return Status(StorageClientCode::kStaleVersion, "put lost LWW arbitration to delete tombstone");
    case LWWOutcome::kRejectedByValue:
      return Status(StorageClientCode::kStaleVersion, "delete lost LWW arbitration to newer value");
    case LWWOutcome::kFreshWrite:
    case LWWOutcome::kOverwrittenValue:
    case LWWOutcome::kOverwrittenTombstone:
    case LWWOutcome::kSkippedValue:
    case LWWOutcome::kSkippedTombstone:
      return Status::OK;
  }
  __builtin_unreachable();
}

CoTask<std::vector<Result<LWWOutcome>>> executeLWWProtocol(KeyStore &keyStore,
                                                           Uuid table,
                                                           const TableConfig &tableConfig,
                                                           std::span<const LWWWriteEntry> entries,
                                                           LWWWritePolicy policy,
                                                           const flat::UserInfo &userInfo,
                                                           Deadline deadline,
                                                           RemoveRefHints &hints) {
  std::vector<Result<LWWOutcome>> results(entries.size(), LWWOutcome::kFreshWrite);
  if (entries.empty()) co_return results;

  const bool incomingTombstone = policy == LWWWritePolicy::kDelete;
  std::vector<size_t> pending;
  if (!incomingTombstone) {
    std::vector<KeyStore::WriteOp> ops;
    ops.reserve(entries.size());
    for (const auto &entry : entries) {
      ops.push_back(KeyStore::WriteOp{.chunkId = entry.chunkId, .data = entry.data, .failIfExists = true});
    }
    auto written = co_await keyStore.batchWrite(table, ops, userInfo, deadline);
    if (written.hasError()) {
      std::fill(results.begin(), results.end(), makeError(written.error()));
      co_return results;
    }
    for (size_t i = 0; i < ops.size(); ++i) {
      if (ops[i].result.isOK()) {
        results[i] = LWWOutcome::kFreshWrite;
      } else if (ops[i].result.code() == StorageClientCode::kChunkAlreadyExists) {
        pending.push_back(i);
      } else {
        results[i] = makeError(std::move(ops[i].result));
      }
    }
  } else {
    pending.resize(entries.size());
    std::iota(pending.begin(), pending.end(), 0);
  }

  uint32_t iteration = 0;
  while (!pending.empty()) {
    if (iteration > 0) {
      auto backoffUs = std::min<uint64_t>(100ULL << std::min<uint32_t>(iteration, 7), 10'000ULL);
      co_await folly::coro::sleep(std::chrono::microseconds(backoffUs));
    }
    ++iteration;

    std::vector<ChunkId> ids;
    ids.reserve(pending.size());
    for (auto index : pending) ids.push_back(entries[index].chunkId);
    auto read = co_await keyStore.batchRead(table, ids, userInfo, deadline);
    if (read.hasError()) {
      for (auto index : pending) results[index] = makeError(read.error());
      break;
    }

    struct Attempt {
      size_t entryIndex;
      LWWOutcome successOutcome;
      std::optional<PendingRecord> removeRefHint;
    };
    std::vector<KeyStore::WriteOp> ops;
    std::vector<Attempt> attempts;
    ops.reserve(pending.size());
    attempts.reserve(pending.size());
    for (size_t j = 0; j < pending.size(); ++j) {
      const auto index = pending[j];
      const auto &entry = entries[index];
      auto &previous = (*read)[j];
      if (!previous.found) {
        if (previous.status.code() != StorageClientCode::kChunkNotFound) {
          results[index] = makeError(std::move(previous.status));
          continue;
        }
        // Absence must still be checked atomically, including when publishing
        // a tombstone for a key that has never existed.
        ops.push_back(KeyStore::WriteOp{.chunkId = entry.chunkId, .data = entry.data, .failIfExists = true});
        attempts.push_back({index, LWWOutcome::kFreshWrite, std::nullopt});
        continue;
      }

      auto existing = decodeMetaChunkRecord(
          std::string_view(reinterpret_cast<const char *>(previous.data.data()), previous.data.size()));
      if (existing.hasError()) {
        results[index] = makeError(std::move(existing.error()));
        continue;
      }
      if (policy == LWWWritePolicy::kPutIfAbsent && !existing->tombstone) {
        results[index] = LWWOutcome::kRejectedExists;
        continue;
      }
      if (entry.timestampUs <= existing->createTimestampUs) {
        if (existing->tombstone) {
          results[index] = incomingTombstone ? LWWOutcome::kSkippedTombstone : LWWOutcome::kRejectedByTombstone;
        } else if (incomingTombstone) {
          results[index] = LWWOutcome::kRejectedByValue;
        } else {
          results[index] = LWWOutcome::kSkippedValue;
        }
        continue;
      }

      ops.push_back(KeyStore::WriteOp{.chunkId = entry.chunkId, .data = entry.data, .expectedTag = previous.etag});
      // Keep only this attempt's hint; the decoded old record is no longer needed.
      attempts.push_back({index,
                          existing->tombstone ? LWWOutcome::kOverwrittenTombstone : LWWOutcome::kOverwrittenValue,
                          captureRemoveRef(entry.chunkId, std::move(*existing), tableConfig)});
    }
    if (ops.empty()) break;

    auto written = co_await keyStore.batchWrite(table, ops, userInfo, deadline);
    if (written.hasError()) {
      for (const auto &attempt : attempts) results[attempt.entryIndex] = makeError(written.error());
      break;
    }
    std::vector<size_t> nextPending;
    for (size_t j = 0; j < ops.size(); ++j) {
      auto &attempt = attempts[j];
      const auto index = attempt.entryIndex;
      if (ops[j].result.isOK()) {
        results[index] = attempt.successOutcome;
        if (attempt.removeRefHint) {
          // Collect only confirmed replacements; reuse the operation time for Pending age filtering.
          // The request tail writes these hints best-effort; delivery is not guaranteed.
          attempt.removeRefHint->createTimestampUs = entries[index].timestampUs;
          hints.records.push_back(std::move(*attempt.removeRefHint));
        }
      } else if (ops[j].result.code() == StorageClientCode::kChunkETagMismatch ||
                 ops[j].result.code() == StorageClientCode::kChunkAlreadyExists) {
        nextPending.push_back(index);
      } else {
        results[index] = makeError(std::move(ops[j].result));
      }
    }
    pending = std::move(nextPending);
  }
  co_return results;
}

}  // namespace hf3fs::blob_kv
