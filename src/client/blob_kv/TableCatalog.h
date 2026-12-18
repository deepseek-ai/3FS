#pragma once

#include "client/blob_kv/BlobKVTypes.h"
#include "client/blob_kv/KeyStore.h"
#include "client/blob_kv/TableEvent.h"
#include "client/blob_kv/TableFeatures.h"
#include "client/blob_kv/TableStats.h"

namespace hf3fs::blob_kv {

inline constexpr size_t kMaxTableNameBytes = 255;
inline constexpr uint32_t kMaxCatalogPageSize = 256;
// Fixed UUID used only to seed chain routing: Catalog prefix byte followed by zeros.
// Not a user table ID and not encoded in Catalog keys.
inline constexpr Uuid kCatalogTableRouting = {{static_cast<uint8_t>(storage::ChunkIdPrefix::BlobKvCatalog)}};

enum class CatalogKeyKind : uint8_t {
  TableByName = 1,
  TableStats = 2,
  TableLeakSweep = 3,
  TableEvent = 4,
};

// Where a table is in its lifecycle. Records of binaries that predate it lack the field and decode as active; those
// binaries read every table as active.
enum class TableState : uint8_t {
  kActive = 0,    // Read-write and maintained.
  kArchived = 1,  // Read-only for SDK clients and not maintained.
  kDeleted = 2,   // Hidden from SDK clients and not maintained; reversible until purged.
  kPurged = 3,    // Purge has started (irreversible); removed from Catalog once data cleanup completes.
};

constexpr std::string_view tableStateName(TableState state) noexcept {
  switch (state) {
    case TableState::kActive:
      return "active";
    case TableState::kArchived:
      return "archived";
    case TableState::kDeleted:
      return "deleted";
    case TableState::kPurged:
      return "purged";
  }
  return "unknown";
}

// The shortest time a deleted table waits before it can be purged: requests admitted before the delete, and maintenance
// steps on a table discovered before it, finish well within it.
inline constexpr Duration kMinDeleteRetention = 1_h;

struct TableLifecycle {
  SERDE_STRUCT_FIELD(state, TableState::kActive);
  SERDE_STRUCT_FIELD(sinceUs, uint64_t{});     // When the table entered the state; 0 while active.
  SERDE_STRUCT_FIELD(expireAtUs, uint64_t{});  // Deleted/purged tables: earliest time purge may start.
};

// Immutable table identity and placement, not service config or credentials.
// Fields are positional on disk; future fields must be appended.
struct TableRecord {
  SERDE_STRUCT_FIELD(id, Uuid::zero());
  SERDE_STRUCT_FIELD(name, std::string{});
  SERDE_STRUCT_FIELD(keyCluster, std::string{});
  SERDE_STRUCT_FIELD(chunkCluster, std::string{});
  SERDE_STRUCT_FIELD(keyChainTableId, Varint32{});
  SERDE_STRUCT_FIELD(keyChainTableVersion, Varint32{});
  SERDE_STRUCT_FIELD(chunkChainTableId, Varint32{});
  // Creation version; new writes use the runtime's HDD version.
  SERDE_STRUCT_FIELD(chunkChainTableVersion, Varint32{});
  SERDE_STRUCT_FIELD(keyChainMapper, std::string{});
  SERDE_STRUCT_FIELD(chunkChainMapper, std::string{});
  SERDE_STRUCT_FIELD(chunkSize, uint64_t{});
  SERDE_STRUCT_FIELD(footerReserved, uint64_t{});
  SERDE_STRUCT_FIELD(maxValueSize, uint64_t{});
  SERDE_STRUCT_FIELD(createdAtUs, uint64_t{});
  SERDE_STRUCT_FIELD(lifecycle, TableLifecycle{});
  SERDE_STRUCT_FIELD(features, TableFeatures{});
  // Max total MetaChunk size (KeyRecord + inline payload) stored inline in SSD KeyStore; 0 disables inlining.
  SERDE_STRUCT_FIELD(maxInlineMetaChunkSize, uint32_t{0});
  // Max user key length in bytes; 0 means default kMaxKeyLen (128). Values > kMaxKeyLen require incompat:long_keys.
  SERDE_STRUCT_FIELD(maxKeyLen, uint32_t{0});
};

inline bool isActive(const TableRecord &record) { return record.lifecycle.state == TableState::kActive; }
inline uint32_t effectiveMaxKeyLen(const TableRecord &record) noexcept {
  return record.maxKeyLen != 0 ? record.maxKeyLen : kMaxKeyLen;
}

Result<Void> validateTableName(std::string_view name);

// TableByName keys are namespace + kind + name + NUL; names cannot contain NUL.
Result<ChunkId> tableCatalogKey(std::string_view name);
Result<std::string_view> parseTableCatalogKey(const ChunkId &key);
// Range of TableByName records, excluding other catalog kinds.
std::pair<ChunkId, ChunkId> tableCatalogRange();

Result<Void> validateTableRecord(const TableRecord &record);
Result<std::string> encodeTableRecord(const TableRecord &record);
Result<TableRecord> decodeTableRecord(std::string_view bytes);
// Validate a proposed increase without IO. Identity and physical layout stay unchanged.
// keyRecordBudget is the deployment's key_max_meta_chunk_size, which must hold the largest KeyRecord.
Result<TableRecord> prepareTableMaxValueSizeIncrease(TableRecord record,
                                                     Uuid expectedId,
                                                     uint64_t maxValueSize,
                                                     uint32_t keyRecordBudget);
// Validate a proposed maxInlineMetaChunkSize update without IO. Enabling (> 0) monotonically adds
// `TableFeatures::kInlineValues`; setting back to 0 disables new inline writes while preserving the feature bit.
// Values above `kInlineValueMaxSize` (4096) require `allowExternalMetaChunk = true` and still stay <= keyRecordBudget.
Result<TableRecord> prepareTableMaxInlineMetaChunkSize(TableRecord record,
                                                       Uuid expectedId,
                                                       uint32_t maxInlineMetaChunkSize,
                                                       uint32_t keyRecordBudget,
                                                       bool allowExternalMetaChunk);
// Validate a proposed maxKeyLen increase without IO. Values > kMaxKeyLen monotonically add `TableFeatures::kLongKeys`
// and cannot be decreased; values == kMaxKeyLen keep maxKeyLen = 0 on default tables.
Result<TableRecord> prepareTableMaxKeyLenIncrease(TableRecord record, Uuid expectedId, uint32_t maxKeyLen);

/// Where a leak sweep is on an HDD chain of its window.
struct LeakSweepChainCursor {
  SERDE_STRUCT_FIELD(chainId, Varint32{});
  SERDE_STRUCT_FIELD(end, std::string{});  // Last listed Blob ID; empty before the first page.
  SERDE_STRUCT_FIELD(done, bool{false});
};

/// The leak sweep in progress on a table.
struct LeakSweepProgress {
  SERDE_STRUCT_FIELD(startedAtUs, int64_t{});  // 0: no sweep in progress.
  // Kept small whatever the chain count: chains are swept in chain ID order through a window of the first unfinished
  // ones (twice leak_sweep.concurrency), so every chain below doneBelow is finished and only the window's chains keep
  // a position.
  SERDE_STRUCT_FIELD(doneBelow, Varint32{});
  SERDE_STRUCT_FIELD(cursors, std::vector<LeakSweepChainCursor>{});
  SERDE_STRUCT_FIELD(entries, uint64_t{});  // Footer entries checked so far.
  SERDE_STRUCT_FIELD(retired, uint64_t{});  // Entries retired so far.
  SERDE_STRUCT_FIELD(errors, uint64_t{});  // Chunks and chains it failed to check so far, Candidate conflicts included.
};

/// A table's periodic leak sweep, kept in the Catalog so a sweep outlives a maintenance process. A sweep lists the
/// table's HDD Blobs and retires the Footer entries no KeyRecord references: entries whose RemoveRef was lost.
struct TableLeakSweepRecord {
  SERDE_STRUCT_FIELD(intervalUs, int64_t{});  // From one sweep's end to the next sweep's start.
  SERDE_STRUCT_FIELD(current, LeakSweepProgress{});
  SERDE_STRUCT_FIELD(lastCompletedAtUs, int64_t{});
  SERDE_STRUCT_FIELD(lastEntries, uint64_t{});
  SERDE_STRUCT_FIELD(lastRetired, uint64_t{});
};

struct TableCatalogPage {
  std::vector<TableRecord> tables;
  std::string next;  // Empty means the scan is complete.
};

// Object counts removed during the completing `TablePurger` run (accumulated in memory across rounds of that service
// instance; a lower bound if the service restarted mid-purge).
struct PurgeSummary {
  uint64_t hddBlobsRemoved;
  uint64_t ssdRecordsRemoved;
};

using CorruptEntryCallback = std::function<void(const ChunkId &, const Status &)>;

class TableCatalog {
 public:
  // The started store and its fixed route must outlive this catalog.
  explicit TableCatalog(KeyStore &store)
      : store_(store),
        events_(store) {}

  TableEventLog &events() noexcept { return events_; }
  const TableEventLog &events() const noexcept { return events_; }

  // Conditional creation. Errors can have an unknown outcome; no implicit open/retry. Starts the table's stats
  // journal first, best-effort.
  CoTryTask<void> create(const TableRecord &record, const flat::UserInfo &user, Deadline deadline);
  CoTryTask<TableRecord> open(std::string_view name, const flat::UserInfo &user, Deadline deadline);
  // Equal limits are a no-op. CAS conflicts are returned without retrying.
  // Existing readers/writers and maintenance must reload before larger values are written.
  CoTryTask<void> increaseMaxValueSize(std::string_view name,
                                       Uuid expectedId,
                                       uint64_t maxValueSize,
                                       const flat::UserInfo &user,
                                       Deadline deadline);
  // Set `TableRecord.maxInlineMetaChunkSize` (0 disables new inline writes). Enabling (> 0) monotonically sets
  // `TableFeatures::kInlineValues`. Equal values are a no-op; CAS conflicts are returned without retrying.
  CoTryTask<void> setMaxInlineMetaChunkSize(std::string_view name,
                                            Uuid expectedId,
                                            uint32_t maxInlineMetaChunkSize,
                                            bool allowExternalMetaChunk,
                                            const flat::UserInfo &user,
                                            Deadline deadline);
  // Increase `TableRecord.maxKeyLen` up to `kMaxConfigurableKeyLen`. Raising above `kMaxKeyLen` monotonically sets
  // `TableFeatures::kLongKeys`. Equal limits are a no-op; CAS conflicts are returned without retrying.
  CoTryTask<void> increaseMaxKeyLen(std::string_view name,
                                    Uuid expectedId,
                                    uint32_t maxKeyLen,
                                    const flat::UserInfo &user,
                                    Deadline deadline);
  // Newer scan starts win; equal timestamps preserve the existing result. An existing journal is kept; the record's
  // journal starts one only for a table without it.
  CoTryTask<void> updateStats(Uuid table,
                              const TableStatsRecord &record,
                              const flat::UserInfo &user,
                              Deadline deadline);
  // Adds maintenance's journal changes to a journaled table's counts; tables without a journal are left to scans.
  // Tables with `TableFeatures::kInlineValues` apply only HDD deltas; `liveKeys`/`logicalBytes` are calibrated by
  // scans. CAS conflicts are retried a few times, then returned; the caller decides whether to keep the changes.
  CoTryTask<void> mergeStats(Uuid table,
                             const TableFeatures &features,
                             const TableStatsDelta &delta,
                             const flat::UserInfo &user,
                             Deadline deadline);
  // Removes the Catalog record and best-effort removes stats and leak sweep records after data has been cleaned up.
  // Drain scans too; this does not fence existing handles.
  CoTryTask<void> remove(std::string_view name, Uuid expectedId, const flat::UserInfo &user, Deadline deadline);
  // Finalizes automatic table purge: requires the record to be in `kPurged` state, removes Catalog entries, and records
  // the reclaimed object counts in the audit log.
  CoTryTask<void> removePurged(std::string_view name,
                               Uuid expectedId,
                               PurgeSummary summary,
                               const flat::UserInfo &user,
                               Deadline deadline);

  // Operator lifecycle transitions under `name`, each a single conditional write guarded by `expectedId`.
  // SDK clients check the state only when they open a table.
  CoTryTask<TableRecord> archive(std::string_view name, Uuid expectedId, const flat::UserInfo &user, Deadline deadline);
  CoTryTask<TableRecord> unarchive(std::string_view name,
                                   Uuid expectedId,
                                   const flat::UserInfo &user,
                                   Deadline deadline);
  CoTryTask<TableRecord> deleteTable(std::string_view name,
                                     Uuid expectedId,
                                     Duration retention,
                                     const flat::UserInfo &user,
                                     Deadline deadline);
  CoTryTask<TableRecord> undelete(std::string_view name,
                                  Uuid expectedId,
                                  const flat::UserInfo &user,
                                  Deadline deadline);
  // Marks an expired deleted table (`now >= expireAtUs`) as purged before its data is removed; idempotent when already
  // purged.
  CoTryTask<TableRecord> markPurged(std::string_view name,
                                    Uuid expectedId,
                                    const flat::UserInfo &user,
                                    Deadline deadline);

  /// TEST ONLY: accept delete retentions down to `retention`, so tests can purge without waiting kMinDeleteRetention.
  void TEST_setMinDeleteRetention(Duration retention) { minDeleteRetention_ = retention; }
  // Cursors belong to this deployment's fixed key route. When `onCorrupt` is non-empty, unreadable entries are reported
  // to it and skipped; when empty (`{}`), unreadable entries abort the scan.
  CoTryTask<TableCatalogPage> list(std::string_view cursor,
                                   uint32_t limit,
                                   uint32_t concurrency,
                                   const flat::UserInfo &user,
                                   Deadline deadline,
                                   const CorruptEntryCallback &onCorrupt);

  // The stored statistics; a missing record returns kChunkNotFound, an undecodable one kDataCorruption. A journal
  // marks a table counted by the journal.
  CoTryTask<TableStatsRecord> readStats(Uuid table, const flat::UserInfo &user, Deadline deadline);

  struct StoredLeakSweep {
    std::optional<TableLeakSweepRecord> record;  // nullopt: never swept, or unreadable (the etag allows replacing it).
    storage::ETag etag;
  };
  CoTryTask<StoredLeakSweep> readLeakSweep(Uuid table, const flat::UserInfo &user, Deadline deadline);
  // CAS on `etag`; an empty one creates. Returns the new ETag; a conflict fails with the write's code.
  CoTryTask<storage::ETag> writeLeakSweep(Uuid table,
                                          const TableLeakSweepRecord &record,
                                          const storage::ETag &etag,
                                          const flat::UserInfo &user,
                                          Deadline deadline);

 private:
  struct RecordUpdate {
    bool changed;
    std::string eventDetail;
  };
  template <typename ChangeFn>
  CoTryTask<TableRecord> updateRecord(std::string_view name,
                                      Uuid expectedId,
                                      TableEventKind eventKind,
                                      ChangeFn &&change,
                                      const flat::UserInfo &user,
                                      Deadline deadline);
  CoTryTask<void> removeImpl(std::string_view name,
                             Uuid expectedId,
                             bool requirePurged,
                             std::string detail,
                             const flat::UserInfo &user,
                             Deadline deadline);

  KeyStore &store_;
  TableEventLog events_;
  Duration minDeleteRetention_ = kMinDeleteRetention;
};

}  // namespace hf3fs::blob_kv
