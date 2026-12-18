#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "client/blob_kv/BlobKVTypes.h"
#include "client/blob_kv/KeyStore.h"
#include "common/utils/UuidV7.h"

namespace hf3fs::blob_kv {

enum class TableEventKind : uint8_t {
  kCreate = 1,
  kIncreaseMaxValueSize = 2,
  kArchive = 3,
  kUnarchive = 4,
  kDelete = 5,
  kUndelete = 6,
  kMarkPurged = 7,
  kRemove = 8,
  kSetMaxInlineMetaChunkSize = 9,
  kIncreaseMaxKeyLen = 10,
};

constexpr std::string_view tableEventKindName(TableEventKind kind) noexcept {
  switch (kind) {
    case TableEventKind::kCreate:
      return "create";
    case TableEventKind::kIncreaseMaxValueSize:
      return "increase_max_value_size";
    case TableEventKind::kArchive:
      return "archive";
    case TableEventKind::kUnarchive:
      return "unarchive";
    case TableEventKind::kDelete:
      return "delete";
    case TableEventKind::kUndelete:
      return "undelete";
    case TableEventKind::kMarkPurged:
      return "mark_purged";
    case TableEventKind::kRemove:
      return "remove";
    case TableEventKind::kSetMaxInlineMetaChunkSize:
      return "set_max_inline_meta_chunk_size";
    case TableEventKind::kIncreaseMaxKeyLen:
      return "increase_max_key_len";
  }
  return "unknown";
}

// Append-only Catalog audit record stored under `CatalogKeyKind::TableEvent` (`key = prefix + kind + eventId`, where
// `eventId` is an RFC 9562 UUIDv7). Outlives `TableByName` removal so deleted/purged table history remains queryable.
struct TableEventRecord {
  SERDE_STRUCT_FIELD(timestampUs, uint64_t{});
  SERDE_STRUCT_FIELD(eventId, Uuid::zero());
  SERDE_STRUCT_FIELD(kind, TableEventKind::kCreate);
  SERDE_STRUCT_FIELD(tableId, Uuid::zero());
  SERDE_STRUCT_FIELD(tableName, std::string{});
  SERDE_STRUCT_FIELD(uid, uint32_t{});
  SERDE_STRUCT_FIELD(actor, std::string{});   // "<hostname>:<pid>" of the process that performed the change.
  SERDE_STRUCT_FIELD(detail, std::string{});  // Structured change parameters (e.g. size transition, retention, counts).

 public:
  // Fails with `StatusCode::kInvalidArg` when fields or inline size constraints are violated.
  Result<std::string> encode() const;
  // Fails with `StatusCode::kDataCorruption` when `bytes` cannot be decoded into a valid event record.
  static Result<TableEventRecord> decode(std::string_view bytes);
};

struct TableEventFilter {
  std::string_view tableName;
  std::optional<Uuid> tableId;
  uint32_t limit;        // Maximum events returned; 0 returns all matching events.
  uint32_t concurrency;  // Maximum SSD key chains listed concurrently; must be > 0.
};

class TableEventLog {
 public:
  explicit TableEventLog(KeyStore &store);

  static constexpr bool isSingleLineText(std::string_view text) noexcept {
    return text.find_first_of(std::string_view("\0\t\r\n", 4)) == std::string_view::npos;
  }
  // Fails with `StatusCode::kInvalidArg` when `!UuidV7::isValid(eventId)`.
  static Result<ChunkId> makeKey(Uuid eventId);
  // Fails with `StatusCode::kInvalidArg` when `key` is not a valid 18-byte `TableEvent` UUIDv7 key.
  static Result<Uuid> parseKey(const ChunkId &key);
  static std::pair<ChunkId, ChunkId> keyRange();

  // Best-effort audit write after the primary Catalog change commits: skipped when `deadline` has already expired,
  // otherwise bounded by `min(deadline.remaining(), 3s)` and WARN-only on error so event logging never fails a
  // committed change or exceeds the caller's deadline.
  CoTask<void> append(TableEventKind kind,
                      Uuid tableId,
                      std::string_view tableName,
                      const flat::UserInfo &user,
                      std::string detail,
                      Deadline deadline);

  // Lists Catalog table events across all key chains in descending `eventId` (UUIDv7) order (newest first).
  CoTryTask<std::vector<TableEventRecord>> list(const TableEventFilter &filter,
                                                const flat::UserInfo &user,
                                                Deadline deadline) const;

 private:
  static std::string detectCallerHostPid();

  KeyStore &store_;
  std::string callerHostPid_;  // "<hostname>:<pid>" captured once at construction for `TableEventRecord::actor`.
  UuidV7Generator idGen_;
};

}  // namespace hf3fs::blob_kv
