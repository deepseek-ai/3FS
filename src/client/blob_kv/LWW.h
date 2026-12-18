#pragma once

#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

#include "client/blob_kv/BlobKVTypes.h"
#include "client/blob_kv/Deadline.h"
#include "common/utils/Coroutine.h"
#include "common/utils/Result.h"
#include "fbs/core/user/User.h"

namespace hf3fs::blob_kv {

class KeyStore;
class TableConfig;

// How arbitration settled one write. Every outcome is certain; an uncertain write is an error, which may have
// committed. Skips and rejections write nothing: earlier attempts only failed their conditions, so no KeyRecord
// references the value now or later (nothing committed, or a commit replaced before its retry could recognize it).
enum class LWWOutcome : uint8_t {
  kFreshWrite,
  kOverwrittenValue,
  kOverwrittenTombstone,
  kSkippedValue,
  kSkippedTombstone,
  kRejectedExists,       // Put-if-absent found a live value.
  kRejectedByTombstone,  // A put lost to a tombstone.
  kRejectedByValue,      // A delete lost to a value.
};

// Equal timestamps preserve the existing record.
// Upserts losing to a value and deletes losing to a tombstone are skipped; puts
// losing to a tombstone and deletes losing to a value are rejected. Put-if-absent
// rejects any live value, but can replace an older tombstone.
enum class LWWWritePolicy : uint8_t {
  kPutIfAbsent,
  kUpsert,
  kDelete,
};

inline constexpr LWWWritePolicy putLWWPolicy(bool overwrite) {
  return overwrite ? LWWWritePolicy::kUpsert : LWWWritePolicy::kPutIfAbsent;
}

inline constexpr bool lwwWroteRecord(LWWOutcome outcome) {
  return outcome == LWWOutcome::kFreshWrite || outcome == LWWOutcome::kOverwrittenValue ||
         outcome == LWWOutcome::kOverwrittenTombstone;
}

// The caller's result: a rejection fails with kChunkAlreadyExists or kStaleVersion; writes and skips succeed.
Status lwwStatus(LWWOutcome outcome);

struct LWWWriteEntry {
  ChunkId chunkId;
  std::span<const uint8_t> data;  // serialized KeyRecord; owned by the caller
  uint64_t timestampUs;           // must match KeyRecord.createTimestampUs
};

// Request-local collection appended to after each confirmed successful CAS.
// Pending consumers cannot infer CAS success or guaranteed delivery from it.
struct RemoveRefHints {
  std::vector<PendingRecord> records;
};

// Build a hint from the old revision; callers emit it only after confirmed CAS success.
std::optional<PendingRecord> captureRemoveRef(const ChunkId &id, KeyRecord &&previous, const TableConfig &config);

// Packs one request's valid hints (validatePendingRecord) into few Pending records, so consuming them costs per record
// and per chunk, not per key. Hints written under the same chunk chain table share a record, sorted by chunk so a
// chunk's refs land together; each key appears once in a record. Records are filled by a conservative bound of their
// encoding up to kInlineValueMaxSize, so they stay inline in the KeyStore; a single larger hint keeps its own record,
// stored out of line. Hints without refs (old-style checks) stay one record each. A merged record takes the latest
// createTimestampUs.
std::vector<PendingRecord> mergeRemoveRefHints(std::vector<PendingRecord> hints);

// One best-effort batch at the API tail, sharing the request deadline. Hints are merged (mergeRemoveRefHints); the
// remove_ref metrics count hints, not records.
CoTask<void> writeRemoveRefHints(KeyStore &keyStore,
                                 Uuid table,
                                 std::vector<PendingRecord> hints,
                                 const flat::UserInfo &userInfo,
                                 Deadline deadline);

// Foreground publication only: Maintenance must never replay writes through here.
// PUT starts with FailIfExists; DELETE starts with a read. Conflicts are resolved
// by reading the existing timestamp and conditionally replacing that exact etag.
// All retries retain the original timestamp and share the operation deadline.
CoTask<std::vector<Result<LWWOutcome>>> executeLWWProtocol(KeyStore &keyStore,
                                                           Uuid table,
                                                           const TableConfig &tableConfig,
                                                           std::span<const LWWWriteEntry> entries,
                                                           LWWWritePolicy policy,
                                                           const flat::UserInfo &userInfo,
                                                           Deadline deadline,
                                                           RemoveRefHints &hints);

}  // namespace hf3fs::blob_kv
