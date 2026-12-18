#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cassert>
#include <cstdint>
#include <cstring>
#include <folly/container/F14Set.h>
#include <folly/logging/xlog.h>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "client/blob_kv/ChunkStoreTypes.h"
#include "client/storage/blob/Blob.h"
#include "common/serde/Serde.h"
#include "common/serde/SerdeHelper.h"
#include "common/utils/Crc32c.h"
#include "common/utils/Uuid.h"
#include "common/utils/Varint32.h"
#include "common/utils/Varint64.h"
#include "common/utils/coding.h"
#include "fbs/storage/ChunkIdPrefix.h"
#include "fbs/storage/Common.h"

namespace hf3fs::blob_kv {

using hf3fs::storage::ChecksumInfo;
using hf3fs::storage::ChecksumType;
using hf3fs::storage::ChunkId;

// ============================================================================
// Key / table prefix limits
//
// Keys are typically ~32B (hashes/UUIDs); the empty key is also allowed
// (length is encoded explicitly everywhere, so "" is a valid distinct key).
// Table identities are 16-byte UUIDs, independent of catalog names.
// Tight caps keep every derived structure small by construction:
//   - MetaChunkId (0x20 + UUID16 + LE16 + key) stays short
//   - KeyRecord and PendingRecord values stay within key_max_meta_chunk_size
//   - footer entries stay small (entryWireSize)
// ============================================================================

/// Server-side inline chunk threshold (chunk_engine CHUNK_SIZE_INLINE, constants.rs).
/// KeyStore writes values up to this size inline and larger values as regular chunks;
/// overwrites may cross it in either direction. A storage cost boundary, not a size limit.
inline constexpr uint32_t kInlineValueMaxSize = 4096;

/// Default max user key length in bytes.
inline constexpr uint32_t kMaxKeyLen = 128;

/// Maximum configurable per-table user key length in bytes (well below kInlineValueMaxSize).
inline constexpr uint32_t kMaxConfigurableKeyLen = 1024;

/// Validate a user key: 0..maxKeyLen bytes (empty key is allowed).
inline Result<Void> validateKey(std::string_view key, uint32_t maxKeyLen) {
  if (key.size() > maxKeyLen) {
    return makeError(StatusCode::kInvalidArg, fmt::format("key length {} exceeds max {}", key.size(), maxKeyLen));
  }
  return Void{};
}

/// Decode a table identity at a byte-oriented API or persisted-key boundary.
inline Result<Uuid> decodeTableId(std::string_view bytes) {
  if (bytes.size() != kTableIdSize) {
    return makeError(StatusCode::kInvalidArg, "Table identity must contain exactly 16 bytes");
  }
  Uuid table;
  std::memcpy(table.data, bytes.data(), sizeof(table.data));
  RETURN_ON_ERROR(validateTableId(table));
  return table;
}

// ============================================================================
// ChunkType — Chunk type prefix bytes for Blob KV (0x20~0x2F range).
//
// Two storage tiers:
//
// ── ChunkStore → StorageClientBlobImpl ──
//
//  Blob KV reuses StorageClientBlobImpl's blob semantics for EC/GC management.
//  A blobId is constructed as:
//    blob::DataChunk + kHddBlobSubtype + table UUID + chunk UUID.
//    - byte[0] = blob::DataChunk (0x00): identifies this as a blob for EC lifecycle.
//    - byte[1] = kHddBlobSubtype (0x02): distinguishes from filesystem blobs (0x00+0x00+...).
//    - StorageClientBlobImpl derives EC variants by replacing byte[0]:
//        0x00 DataChunk, 0x01 MetaChunk(EC), 0x02 GcChunk, 0x03 ECFragment.
//      The table prefix and UUID bytes remain unchanged across derivation.
//      These are managed automatically; blob_kv only deals with the blobId.
//
// ── KeyStore → StorageClientTxn ──
//
//  KeyStoreChunkType::MetaChunk (0x20): per-key metadata index (KeyRecord).
//    ChunkId = 0x20 + table UUID + LE16(key.len) + key.
//    Same-table keys remain contiguous, enabling per-table range scans.
//
//  KeyStoreChunkType::PendingChunk (0x21): immutable one-pass inspection request.
//    ChunkId = 0x21 + table UUID + task UUID.
//    Same fixed-length-prefix scheme as MetaChunk: same-table pending records
//    are lexicographically contiguous, enabling per-table maintenance scans.
//
// Prefix bytes are registered in the central chunk id prefix registry
// (fbs/storage/ChunkIdPrefix.h), which guards against conflicts with other
// namespaces (blob 0x00~0x03, KvCache 0x10~0x13, filesystem blobs 0x00+0x00+...).
// ============================================================================

/// SSD-side ChunkId prefix bytes used by KeyStore (StorageClientTxn path).
enum KeyStoreChunkType : uint8_t {
  MetaChunk = 0x20,     // per-key metadata index (KeyRecord)
  PendingChunk = 0x21,  // one-pass inspection request
};

// Bound to the central chunk id prefix registry (fbs/storage/ChunkIdPrefix.h).
static_assert(MetaChunk == static_cast<uint8_t>(storage::ChunkIdPrefix::BlobKvMeta));
static_assert(PendingChunk == static_cast<uint8_t>(storage::ChunkIdPrefix::BlobKvPending));

// ============================================================================
// Chunk ID helpers
// ============================================================================

// ── Range helpers (following kvcache pattern) ──

/// Returns [begin, end) range for MetaChunk IDs (0x20 prefix).
inline std::pair<ChunkId, ChunkId> metaChunkRange() {
  return {ChunkId(std::string(1, KeyStoreChunkType::MetaChunk)),
          ChunkId(std::string(1, KeyStoreChunkType::MetaChunk + 1))};
}

// ── HDD BlobId (ChunkStore → StorageClientBlobImpl) ──
//
// Within the shared HDD chain table, byte[0] of a blobId must be blob::DataChunk (0x00)
// to reuse StorageClientBlobImpl's EC/GC lifecycle.  byte[1] acts as a sub-namespace
// identifier to distinguish ownership:
//
//   byte[1] = 0x00  →  filesystem (meta::ChunkId, 16B total)
//   byte[1] = 0x02  →  blob_kv
//                       (0x00 + 0x02 + table UUID + chunk UUID)
//
// byte[1] sub-namespace tags are registered in the central registry
// (fbs/storage/ChunkIdPrefix.h DataChunkSubtype).

/// byte[1] sub-namespace tag within the HDD blobId space.
/// Distinguishes blob_kv blobs from filesystem blobs on the same chain table.
inline constexpr uint8_t kHddBlobSubtype = static_cast<uint8_t>(storage::DataChunkSubtype::BlobKv);

inline constexpr size_t kBlobIdByteSize = kChunkStoreBlobIdByteSize;

struct ParsedBlobKvBlobId {
  Uuid table;
  Uuid uuid;
};

inline std::array<char, kBlobIdByteSize> encodeBlobIdBytes(const Uuid &table, const Uuid &uuid) {
  return encodeChunkStoreBlobIdBytes(storage::DataChunkSubtype::BlobKv, table, uuid);
}

inline ChunkId makeBlobId(const Uuid &table, const Uuid &uuid) {
  return makeChunkStoreBlobId(storage::DataChunkSubtype::BlobKv, table, uuid);
}

/// Strictly parse a BlobKV data blobId. Derived Meta/GC/EC chunk IDs must first be normalized with blob::getBlobId().
inline Result<ParsedBlobKvBlobId> parseBlobKvBlobId(const ChunkId &blobId) {
  CHECK_RESULT(parsed, parseChunkStoreBlobId(storage::DataChunkSubtype::BlobKv, blobId));
  return ParsedBlobKvBlobId{.table = parsed.tableId, .uuid = parsed.chunkUuid};
}

/// Check if a ChunkId is a strict BlobKV data blobId.
inline bool isBlobKvBlobId(const ChunkId &chunkId) { return parseBlobKvBlobId(chunkId).hasValue(); }

/// Returns the exact [begin, end) data-blob range for one table.
inline std::pair<ChunkId, ChunkId> blobIdRangeForTable(const Uuid &table) {
  return chunkStoreBlobIdRange(storage::DataChunkSubtype::BlobKv, table);
}

// ── SSD MetaChunk (KeyStore → StorageClientTxn) ──

/// MetaChunkId = 0x20 + table UUID + LE16(key.len) + key.
inline ChunkId makeMetaChunkId(const Uuid &table, std::string_view key) {
  assert(validateTableId(table));
  assert(key.size() <= UINT16_MAX);
  std::string id;
  id.reserve(1 + kTableIdSize + 2 + key.size());
  id.push_back(static_cast<char>(KeyStoreChunkType::MetaChunk));
  id.append(table.asStringView());
  char buf[2];
  EncodeFixed16(buf, static_cast<uint16_t>(key.size()));
  id.append(buf, 2);
  id.append(key);
  return ChunkId(std::move(id));
}

/// Parse a MetaChunkId back into (table UUID, key).
/// Caller must ensure chunkId was constructed by makeMetaChunkId.
inline std::pair<Uuid, std::string_view> parseMetaChunkId(const ChunkId &chunkId) {
  std::string_view data = chunkId.data();
  data.remove_prefix(1);  // skip 0x20
  Uuid table;
  std::memcpy(table.data, data.data(), sizeof(table.data));
  data.remove_prefix(kTableIdSize);
  uint16_t keyLen = DecodeFixed16(data.data());
  data.remove_prefix(2);
  auto key = data.substr(0, keyLen);
  return {table, key};
}

/// Key of a listed MetaChunkId; validates the stored length against the hard configurable key ceiling.
inline Result<std::string_view> parseListedMetaChunkKey(const ChunkId &chunkId) {
  constexpr size_t kKeyOffset = 1 + kTableIdSize + sizeof(uint16_t);
  const std::string_view bytes = chunkId.data();
  if (bytes.size() < kKeyOffset ||
      DecodeFixed16(bytes.data() + kKeyOffset - sizeof(uint16_t)) != bytes.size() - kKeyOffset) {
    return makeError(StatusCode::kDataCorruption, "Invalid MetaChunk key");
  }
  RETURN_ON_ERROR(validateKey(bytes.substr(kKeyOffset), kMaxConfigurableKeyLen));
  return bytes.substr(kKeyOffset);
}

/// Returns [begin, end) scan range for all MetaChunks of a specific table.
/// Same-table keys share the fixed prefix [0x20, table UUID], so they are
/// lexicographically contiguous regardless of the encoded key length/content.
inline std::pair<ChunkId, ChunkId> metaChunkRangeForTable(const Uuid &table) {
  assert(validateTableId(table));
  std::string prefix(1, KeyStoreChunkType::MetaChunk);
  prefix.append(table.asStringView());
  ChunkId begin(std::move(prefix));
  return {begin, begin.incrementedAsBigEndian()};
}

// ── SSD PendingChunk (KeyStore → StorageClientTxn) ──

/// PendingChunkId = 0x21 + table UUID + task UUID.
/// Table prefix lives in the chunkId (not in the record payload) so maintenance
/// workers can range-scan per table without deserializing every record.
inline ChunkId makePendingChunkId(const Uuid &table, const Uuid &uuid) {
  assert(validateTableId(table));
  std::string id;
  id.reserve(1 + kTableIdSize + sizeof(Uuid));
  id.push_back(static_cast<char>(KeyStoreChunkType::PendingChunk));
  id.append(table.asStringView());
  id.append(uuid.asStringView());
  return ChunkId(std::move(id));
}

/// Parse a PendingChunk ID back into (table UUID, task UUID).
/// Returns error if prefix byte / structure / length is wrong.
inline Result<std::pair<Uuid, Uuid>> parsePendingChunkId(const ChunkId &chunkId) {
  auto &data = chunkId.data();
  constexpr size_t kFixedSize = 1 + kTableIdSize + sizeof(Uuid);
  if (data.size() != kFixedSize) {
    return makeError(StatusCode::kInvalidArg, fmt::format("pendingChunkId size {} != {}", data.size(), kFixedSize));
  }
  if (static_cast<uint8_t>(data[0]) != KeyStoreChunkType::PendingChunk) {
    return makeError(StatusCode::kInvalidArg,
                     fmt::format("pendingChunkId prefix 0x{:02x} != 0x{:02x}",
                                 static_cast<uint8_t>(data[0]),
                                 static_cast<uint8_t>(KeyStoreChunkType::PendingChunk)));
  }
  CHECK_RESULT(table, decodeTableId(std::string_view(data).substr(1, kTableIdSize)));
  Uuid uuid;
  std::memcpy(uuid.data, data.data() + 1 + kTableIdSize, sizeof(uuid.data));
  return std::make_pair(table, uuid);
}

/// Returns [begin, end) scan range for all PendingChunks of a specific table.
inline std::pair<ChunkId, ChunkId> pendingChunkRangeForTable(const Uuid &table) {
  assert(validateTableId(table));
  std::string prefix(1, KeyStoreChunkType::PendingChunk);
  prefix.append(table.asStringView());
  ChunkId begin(std::move(prefix));
  return {begin, begin.incrementedAsBigEndian()};
}

// ============================================================================
// SSD Metadata Serde Types
// ============================================================================

/// Location of a blob's data within a single DataChunk.
///
/// offset and size are always within a chunk — Varint64 serializes them in
/// 1-10 bytes (7 payload bits/byte: 3B < 2MiB, 4B < 256MiB) instead of a
/// fixed 8 bytes.
DEFINE_SERDE_HELPER_STRUCT(Location) {
  SERDE_STRUCT_FIELD(chunkUuid, std::string{});  // 16B UUID as raw bytes
  SERDE_STRUCT_FIELD(offset, Varint64{});        // byte offset within chunk
  SERDE_STRUCT_FIELD(size, Varint64{});          // data length in bytes
};

/// Parses a Uuid from a Location's chunkUuid field, validating the expected 16-byte length.
/// Returns kDataCorruption if the stored bytes are not exactly sizeof(Uuid).
inline Result<Uuid> uuidFromLocation(const Location &loc) {
  if (loc.chunkUuid.size() != sizeof(Uuid)) {
    return makeError(
        StatusCode::kDataCorruption,
        fmt::format("Location chunkUuid has invalid size {}, expected {}", loc.chunkUuid.size(), sizeof(Uuid)));
  }
  Uuid uuid;
  std::memcpy(uuid.data, loc.chunkUuid.data(), sizeof(uuid.data));
  return uuid;
}

/// Per-key record stored on KeyStore (main index, generally on SSD).
///
/// Fields NOT stored here (provided by storage layer natively):
///   - etag: via IOResult.etag / expectedTag+desiredTag for CAS (see kvcache pattern)
///   - totalSize: derivable from sum(locations[i].size)
DEFINE_SERDE_HELPER_STRUCT(KeyRecord) {
  SERDE_STRUCT_FIELD(locations, std::vector<Location>{});  // single or multi-partition (mostly single)
  SERDE_STRUCT_FIELD(crc32, uint32_t{});                   // CRC32C of the blob data (for read-time verification)
  SERDE_STRUCT_FIELD(tags, (std::map<std::string, std::string>{}));

  // Deletes publish a timestamped tombstone at the same MetaChunk. Empty
  // locations alone cannot distinguish deletion from a present zero-length value.
  SERDE_STRUCT_FIELD(tombstone, bool{false});

  // Persist ChunkStore chain routing info for online expansion.
  // Readers can locate the DataChunk even after the HDD chain table is expanded,
  // enabling a "read-new, fallback read-old" migration strategy without full data drop.
  SERDE_STRUCT_FIELD(chunkChainTableId, Varint32{});       // flat::ChainTableId at write time
  SERDE_STRUCT_FIELD(chunkChainTableVersion, Varint32{});  // flat::ChainTableVersion at write time

  // Original client batch timestamp for foreground PUT/DELETE LWW arbitration.
  // Never compare the storage-layer timestamp or use this as a GC safety token.
  SERDE_STRUCT_FIELD(createTimestampUs, uint64_t{});

  // Non-zero when the value payload is stored inline immediately after this KeyRecord's
  // outer serde table inside the same SSD MetaChunk (`locations` must be empty).
  SERDE_STRUCT_FIELD(inlineSize, Varint32{0});

 public:
  bool isInlineValue() const noexcept { return !tombstone && inlineSize > 0; }
};

inline Result<Void> validateTombstoneRecord(const KeyRecord &record) {
  if (record.tombstone &&
      (!record.locations.empty() || record.crc32 != 0 || !record.tags.empty() || record.inlineSize != 0)) [[unlikely]] {
    return makeError(StatusCode::kDataCorruption, "tombstone contains value locations, inlineSize, CRC, or tags");
  }
  return Void{};
}

inline Result<Void> validateInlineRecordInvariants(const KeyRecord &record) {
  if (record.inlineSize > 0 &&
      (!record.locations.empty() || record.chunkChainTableId != 0 || record.chunkChainTableVersion != 0)) [[unlikely]] {
    return makeError(StatusCode::kDataCorruption, "inline KeyRecord must have empty locations and zero chunk route");
  }
  return Void{};
}

inline size_t keyRecordMaxSerdeSize(const std::map<std::string, std::string> &tags, size_t numLocations);

/// Encode a KeyRecord and optional inline payload (`inlinePayload.size() == record.inlineSize`) into a MetaChunk.
/// Uses `DownwardBytes` so the payload is copied once at the tail, optionally checksummed on the copied bytes
/// (preventing race conditions with concurrent caller mutation), and the KeyRecord is serialized once right in front.
inline std::string encodeMetaChunk(KeyRecord record, std::span<const uint8_t> inlinePayload, bool computeCrc32c) {
  assert(inlinePayload.size() == static_cast<size_t>(record.inlineSize));
  serde::Out<DownwardBytes<net::Allocator<>>> out;
  const size_t estimatedSize = keyRecordMaxSerdeSize(record.tags, record.locations.size()) + inlinePayload.size();
  out.bytes().reserve(static_cast<uint32_t>(estimatedSize));
  if (!inlinePayload.empty()) {
    out.append(inlinePayload.data(), inlinePayload.size());
    if (computeCrc32c) {
      record.crc32 = crc32c::checksum(out.bytes().data(), inlinePayload.size());
    }
  }
  serde::serialize(record, out);
  return out.bytes().toString();
}

/// Decode a persisted SSD MetaChunk into its validated KeyRecord.
/// When `inlineSize > 0`, strictly verifies that the trailing payload equals `inlineSize` bytes (which readers
/// slice directly from the end of the MetaChunk buffer).
/// When `inlineSize == 0`, preserves serde forward compatibility and ignores trailing bytes.
inline Result<KeyRecord> decodeMetaChunkRecord(std::string_view bytes) {
  KeyRecord record;
  serde::In<std::string_view> input(bytes);
  if (auto res = serde::deserialize(record, input); res.hasError()) [[unlikely]] {
    return makeError(StatusCode::kDataCorruption, fmt::format("failed to deserialize KeyRecord: {}", res.error()));
  }
  RETURN_ON_ERROR(validateTombstoneRecord(record));
  RETURN_ON_ERROR(validateInlineRecordInvariants(record));
  if (record.inlineSize > 0) {
    if (input.str().size() != static_cast<size_t>(record.inlineSize)) [[unlikely]] {
      return makeError(StatusCode::kDataCorruption,
                       fmt::format("inline MetaChunk payload size {} does not match KeyRecord.inlineSize {}",
                                   input.str().size(),
                                   static_cast<uint32_t>(record.inlineSize)));
    }
  } else if (record.locations.empty() && record.crc32 != 0) [[unlikely]] {
    return makeError(StatusCode::kDataCorruption, "zero-size value has nonzero CRC32C");
  }
  return record;
}

/// Validate and sum an ordered logical location list without trusting persisted
/// arithmetic. Empty locations represent a zero-size value or a tombstone.
inline Result<uint64_t> validateLocations(const KeyRecord &record,
                                          uint64_t chunkSize,
                                          uint64_t maxValueSize,
                                          uint64_t chunkDataCapacity) {
  if (record.locations.empty()) {
    return 0;
  }
  const uint64_t maxLocations = (maxValueSize + chunkDataCapacity - 1) / chunkDataCapacity;
  if (record.locations.size() > maxLocations) [[unlikely]] {
    return makeError(StatusCode::kDataCorruption,
                     fmt::format("location count {} exceeds maximum {}", record.locations.size(), maxLocations));
  }

  uint64_t total = 0;
  folly::F14FastSet<std::string_view> chunks;
  if (record.locations.size() > 1) {
    chunks.reserve(record.locations.size());
  }
  for (const auto &loc : record.locations) {
    RETURN_ON_ERROR(uuidFromLocation(loc));
    if (record.locations.size() > 1 && !chunks.insert(loc.chunkUuid).second) [[unlikely]] {
      return makeError(StatusCode::kDataCorruption, "key has multiple locations in the same Chunk");
    }
    const uint64_t offset = loc.offset;
    const uint64_t size = loc.size;
    if (size == 0 || offset > chunkSize || size > chunkSize - offset) [[unlikely]] {
      return makeError(StatusCode::kDataCorruption,
                       fmt::format("invalid location range: offset={} size={} chunkSize={}", offset, size, chunkSize));
    }
    if (size > maxValueSize - total) [[unlikely]] {
      return makeError(StatusCode::kDataCorruption,
                       fmt::format("logical value exceeds max_value_size {}", maxValueSize));
    }
    total += size;
  }
  return total;
}

// ============================================================================
// Varint wire-size helpers
//
// Serde's Varint32/Varint64 encode 7 payload bits per byte (MSB continuation):
//   1B: [0, 128)    2B: [128, 16384)    3B: [16384, 2097152)
//   4B: [2097152, 268435456)            5B: [268435456, 2^35)
// ============================================================================

/// Wire bytes needed to encode `n` as a Varint32.
inline constexpr size_t varint32WireSize(uint32_t n) {
  if (n < (1u << 7)) return 1;
  if (n < (1u << 14)) return 2;
  if (n < (1u << 21)) return 3;
  if (n < (1u << 28)) return 4;
  return 5;
}

/// Wire bytes needed to encode `n` as a Varint64.
inline constexpr size_t varint64WireSize(uint64_t n) {
  if (n < (1ull << 7)) return 1;
  if (n < (1ull << 14)) return 2;
  if (n < (1ull << 21)) return 3;
  if (n < (1ull << 28)) return 4;
  if (n < (1ull << 35)) return 5;
  if (n < (1ull << 42)) return 6;
  if (n < (1ull << 49)) return 7;
  if (n < (1ull << 56)) return 8;
  if (n < (1ull << 63)) return 9;
  return 10;
}

/// Total serde wire bytes for a map<string,string> tag set:
/// per pair: key_data + varint32(key_len) + val_data + varint32(val_len)
/// trailing: varint32(pair_count)
inline size_t tagsSerdeWireSize(const std::map<std::string, std::string> &tags) {
  size_t bytes = varint32WireSize(static_cast<uint32_t>(tags.size()));
  for (auto &[k, v] : tags) {
    bytes += k.size() + varint32WireSize(static_cast<uint32_t>(k.size()));
    bytes += v.size() + varint32WireSize(static_cast<uint32_t>(v.size()));
  }
  return bytes;
}

/// Upper-bound estimate of a KeyRecord's serde wire size, given the user tags
/// and the number of Locations. Used by planPack / batchPut to reject requests
/// whose KeyRecord would exceed key_max_meta_chunk_size at publication time
/// (KeyStore::batchWrite). Callers must pass numLocations explicitly:
/// 0 for empty values, 1 for packed single-location values, and the part count
/// for large multi-part values.
///
/// Every varint term is rounded up to its worst case independently (no term
/// borrows slack from another), so the result is always >= actual.
inline size_t keyRecordMaxSerdeSize(const std::map<std::string, std::string> &tags, size_t numLocations) {
  // Location body: 16B uuid + varint32(len=16)=1B + 5B offset + 5B size.
  // offset/size use 5B (covers up to 32GiB — future-proof against larger chunk_size configs).
  // Struct suffix varint32(body=27)=1B, vector suffix varint32(count=1)=1B.
  constexpr size_t kLocationBody = 16 + 1 + 5 + 5 + 1;
  // crc32(4) + tombstone(1) + chunkChainTableId(5B worst) + chunkChainTableVersion(5B worst) +
  // createTimestampUs(8) + inlineSize(5B worst).
  constexpr size_t kFixedFields = 4 + 1 + 5 + 5 + 8 + 5;
  const size_t body = numLocations * kLocationBody + varint32WireSize(static_cast<uint32_t>(numLocations)) +
                      kFixedFields + tagsSerdeWireSize(tags);
  // Outer struct varint32(body).
  return body + varint32WireSize(static_cast<uint32_t>(body));
}

enum class PendingKind : uint8_t {
  kAllocation,
  kRemoveRef,
};

enum class PendingCheckMode : uint8_t {
  kAllKeys,
  kHintKeysFirst,
};

DEFINE_SERDE_HELPER_STRUCT(PendingRef) {
  SERDE_STRUCT_FIELD(chunkIndex, Varint32{});
  SERDE_STRUCT_FIELD(keyIndex, Varint32{});
  SERDE_STRUCT_FIELD(offset, Varint64{});
  SERDE_STRUCT_FIELD(size, Varint64{});
};

/// Closure of an Allocation's write group, written once in the CAS that closes it: the group's layout and its
/// publication outcome. Every entry is either published or set in unpublishedBitmap; none is left uncertain.
/// Entries are numbered across the group by allocationEntryRanges. The arrays are uint32_t/uint64_t, not Varint:
/// serde bounds memcpyable arrays nested in a struct by the remaining bytes.
DEFINE_SERDE_HELPER_STRUCT(AllocationOutcome) {
  SERDE_STRUCT_FIELD(entryCounts, std::vector<uint32_t>{});  // Entries per chunk, indexed like chunkUuids.
  // Empty, or value bytes per entry, so maintenance can build a Candidate without reading the Footer. Writers fill
  // it only for groups with few entries; consumers must handle it empty.
  SERDE_STRUCT_FIELD(entryLengths, std::vector<uint32_t>{});
  // One bitmap for the whole group, indexed by group-wide entry number, not one per chunk. 1 = no KeyRecord
  // references the entry now or later, so it is as good as retired; 0 = published. A 1 usually means the write never
  // committed. It can also be a commit the writer could not recognize: its response was lost, the retry re-executed
  // after the dedup cache was gone, and another writer had already replaced it. That entry is replaced for good too,
  // and the replacer's RemoveRef also names it. Empty = no unpublished entry; otherwise
  // exactly one bit per entry. All-zero is equivalent to empty, and writers write empty. Entry k is bit k % 64 of word
  // k / 64, least significant bit first. ChunkCandidateRecord::retired packs bits the same way but per chunk: group
  // entry k of chunk c, whose range is [begin, end) in allocationEntryRanges, is bit k - begin of that chunk's
  // Candidate.
  SERDE_STRUCT_FIELD(unpublishedBitmap, std::vector<uint64_t>{});
  SERDE_STRUCT_FIELD(publishedKeys, Varint32{});
  SERDE_STRUCT_FIELD(publishedBytes, Varint64{});  // Value bytes of the published keys.

 public:
  // An entry beyond the bitmap reads as published: consumers only retire unpublished entries, so a wrong index
  // can leak space but never delete data.
  bool isUnpublished(uint64_t entry) const {
    return entry / 64 < unpublishedBitmap.size() && (unpublishedBitmap[entry / 64] >> (entry % 64)) & 1;
  }
};

/// Immutable request for one inspection. Kind records the source, not a
/// committed mutation; keys are hints, not a complete owner directory.
/// Check mode controls read order, never owner completeness or deletion rights.
/// AllKeys allows empty hints and discovers owners from the Footer; HintKeysFirst
/// requires at least one hint. Old records without refs keep ordinary hint semantics.
/// Delivery and coverage of later mutations are not guaranteed.
/// This is not a replay manifest, a lease, or a deletion authorization.
/// Fields by kind: both use kind, checkMode, createTimestampUs, chunkUuids and the chunk route. RemoveRef adds
/// keys (hints) and optional refs. Allocation keeps keys and refs empty and adds blobLengths/footerLengths and,
/// once its write group is closed, outcome.
DEFINE_SERDE_HELPER_STRUCT(PendingRecord) {
  SERDE_STRUCT_FIELD(kind, PendingKind::kAllocation);
  SERDE_STRUCT_FIELD(checkMode, PendingCheckMode::kAllKeys);
  SERDE_STRUCT_FIELD(createTimestampUs, uint64_t{});  // Time base for maintenance age filtering
  SERDE_STRUCT_FIELD(chunkUuids, std::vector<std::string>{});
  SERDE_STRUCT_FIELD(keys, std::vector<std::string>{});
  SERDE_STRUCT_FIELD(chunkChainTableId, Varint32{});
  SERDE_STRUCT_FIELD(chunkChainTableVersion, Varint32{});
  SERDE_STRUCT_FIELD(refs, std::vector<PendingRef>{});  // Optional tail; old records use ordinary hint checks.
  // Optional Allocation layout hints, indexed exactly like chunkUuids. Not publication/existence evidence.
  SERDE_STRUCT_FIELD(blobLengths, std::vector<Varint32>{});
  SERDE_STRUCT_FIELD(footerLengths, std::vector<Varint32>{});
  // Allocation only: present once the write group is closed. Absent on RemoveRef and on Allocations that were never
  // closed, which maintenance handles the same way as Allocations from older writers.
  SERDE_STRUCT_FIELD(outcome, std::optional<AllocationOutcome>{});
};

/// Allocation entries are numbered across the group: chunk by chunk in chunkUuids order, offset order within a
/// chunk (the Footer directory order). AllocationOutcome's entryLengths and unpublishedBitmap use this numbering.
struct AllocationEntryRange {
  uint64_t begin;  // First entry of the chunk.
  uint64_t end;    // One past its last entry.
};

/// The entries of each chunk, indexed like entryCounts. Validation guarantees one range per chunk in chunkUuids.
inline std::vector<AllocationEntryRange> allocationEntryRanges(const AllocationOutcome &outcome) {
  std::vector<AllocationEntryRange> ranges;
  ranges.reserve(outcome.entryCounts.size());
  uint64_t begin = 0;
  for (const auto count : outcome.entryCounts) {
    ranges.push_back({begin, begin + count});
    begin += count;
  }
  return ranges;
}

/// Checks an outcome against the record alone; matching it to each chunk's Footer is the consumer's job.
/// - Layout: one entryCounts per chunk, each at least 1; entryLengths empty or one per entry, each at least 1
///   (empty values are never packed).
/// - Results: a closed group has no uncertain entry, so a zero bit means published. With `unpublished` = the number
///   of set bits: the bitmap is empty or has exactly one bit per entry; publishedKeys <= entries - unpublished;
///   publishedKeys == 0 exactly when every entry is unpublished; publishedKeys and publishedBytes are both zero or
///   both nonzero; with entryLengths, publishedBytes equals the lengths of the published entries.
/// These are equalities and necessary conditions, not estimates: consumers delete data by the bitmap, so
/// contradictory records are rejected. Harmless redundancy (an all-zero bitmap) is accepted.
inline Result<Void> validateAllocationOutcome(const AllocationOutcome &outcome, size_t chunks) {
  if (outcome.entryCounts.size() != chunks) {
    return makeError(StatusCode::kDataCorruption,
                     fmt::format("entryCounts has {} counts for {} chunks", outcome.entryCounts.size(), chunks));
  }
  uint64_t entries = 0;
  for (size_t chunk = 0; chunk < chunks; ++chunk) {
    if (!outcome.entryCounts[chunk]) {
      return makeError(StatusCode::kDataCorruption, fmt::format("Allocation chunk {} has no entries", chunk));
    }
    entries += outcome.entryCounts[chunk];
  }
  const auto &lengths = outcome.entryLengths;
  if (!lengths.empty() && lengths.size() != entries) {
    return makeError(StatusCode::kDataCorruption,
                     fmt::format("entryLengths has {} lengths for {} entries", lengths.size(), entries));
  }
  for (size_t entry = 0; entry < lengths.size(); ++entry) {
    if (!lengths[entry]) {
      return makeError(StatusCode::kDataCorruption, fmt::format("Allocation entry {} has no value bytes", entry));
    }
  }
  const auto &bitmap = outcome.unpublishedBitmap;
  if (!bitmap.empty() && (bitmap.size() != (entries + 63) / 64 || (entries % 64 && bitmap.back() >> (entries % 64)))) {
    return makeError(
        StatusCode::kDataCorruption,
        fmt::format("unpublishedBitmap has {} words for {} entries, or bits beyond them", bitmap.size(), entries));
  }
  uint64_t unpublished = 0;
  for (const auto word : bitmap) unpublished += std::popcount(word);
  // A published key has at least one value byte.
  const uint64_t keys = outcome.publishedKeys, bytes = outcome.publishedBytes;
  if (keys > entries - unpublished || (keys == 0) != (unpublished == entries) || (keys == 0) != (bytes == 0)) {
    return makeError(StatusCode::kDataCorruption,
                     fmt::format("publishedKeys {} and publishedBytes {} contradict {} entries with {} unpublished",
                                 keys,
                                 bytes,
                                 entries,
                                 unpublished));
  }
  if (!lengths.empty()) {
    uint64_t publishedLengths = 0;
    for (uint64_t entry = 0; entry < lengths.size(); ++entry) {
      if (!outcome.isUnpublished(entry)) publishedLengths += lengths[entry];
    }
    if (bytes != publishedLengths) {
      return makeError(
          StatusCode::kDataCorruption,
          fmt::format("publishedBytes {} differs from the {} bytes of published entries", bytes, publishedLengths));
    }
  }
  return Void{};
}

inline Result<Void> validatePendingRecord(const PendingRecord &record) {
  if (record.kind != PendingKind::kAllocation && record.kind != PendingKind::kRemoveRef) {
    return makeError(StatusCode::kDataCorruption, "unknown Pending kind");
  }
  if (record.checkMode != PendingCheckMode::kAllKeys && record.checkMode != PendingCheckMode::kHintKeysFirst) {
    return makeError(StatusCode::kDataCorruption, "unknown Pending check mode");
  }
  if (record.chunkUuids.empty()) {
    return makeError(StatusCode::kDataCorruption, "Pending must contain chunks");
  }
  if (record.checkMode == PendingCheckMode::kHintKeysFirst && record.keys.empty()) {
    return makeError(StatusCode::kDataCorruption, "HintKeysFirst requires keys");
  }
  folly::F14FastSet<std::string_view> chunks;
  for (const auto &uuid : record.chunkUuids) {
    if (uuid.size() != sizeof(Uuid) || !chunks.insert(uuid).second) {
      return makeError(StatusCode::kDataCorruption, "invalid or duplicate Pending chunk UUID");
    }
  }
  folly::F14FastSet<std::string_view> keys;
  for (const auto &key : record.keys) {
    if (key.size() > kMaxConfigurableKeyLen || !keys.insert(key).second) {
      return makeError(StatusCode::kDataCorruption, "invalid or duplicate Pending key");
    }
  }
  if (record.kind == PendingKind::kAllocation && !record.refs.empty()) {
    return makeError(StatusCode::kDataCorruption, "Allocation cannot contain retired references");
  }
  std::vector<std::tuple<uint32_t, uint64_t, uint64_t, uint32_t>> ranges;
  for (const auto &ref : record.refs) {
    const uint64_t offset = ref.offset, size = ref.size;
    if (ref.chunkIndex >= record.chunkUuids.size() || ref.keyIndex >= record.keys.size() || size == 0 ||
        offset > UINT64_MAX - size) [[unlikely]] {
      return makeError(StatusCode::kDataCorruption, "invalid Pending reference");
    }
    ranges.emplace_back(ref.chunkIndex, offset, size, ref.keyIndex);
  }
  std::sort(ranges.begin(), ranges.end());
  for (size_t i = 1; i < ranges.size(); ++i) {
    const auto &[chunk, offset, size, key] = ranges[i];
    const auto &[prevChunk, prevOffset, prevSize, prevKey] = ranges[i - 1];
    if (chunk == prevChunk && offset < prevOffset + prevSize && ranges[i] != ranges[i - 1]) {
      return makeError(StatusCode::kDataCorruption, "conflicting Pending reference ranges");
    }
  }
  if (!record.outcome) return Void{};
  if (record.kind != PendingKind::kAllocation) {
    return makeError(StatusCode::kDataCorruption, "RemoveRef cannot carry an Allocation outcome");
  }
  return validateAllocationOutcome(*record.outcome, record.chunkUuids.size());
}

/// Compatible serde layout with maintenance array counts bounded before allocation.
/// Missing tail fields keep defaults; unknown tail fields are ignored.
template <typename Record>
Result<Record> deserializeMaintenanceRecord(std::string_view serialized) {
  serde::In<std::string_view> input(serialized);
  auto body = input.parseTable();
  RETURN_ON_ERROR(body);
  Record record;
  auto decoded = refl::Helper::iterate<Record>([&](auto field) -> Result<Void> {
    if (body->str().empty()) return Void{};
    auto &value = record.*field.getter;
    if constexpr (is_vector_v<std::decay_t<decltype(value)>>) {
      Varint32 count;
      RETURN_ON_ERROR(serde::deserialize(count, *body));
      if (count > body->str().size()) {
        return makeError(StatusCode::kDataCorruption, "maintenance array count exceeds remaining bytes");
      }
      value.reserve(count);
      for (uint32_t i = 0; i < count; ++i) {
        typename std::decay_t<decltype(value)>::value_type item;
        RETURN_ON_ERROR(serde::deserialize(item, *body));
        value.push_back(std::move(item));
      }
      return Void{};
    } else {
      return serde::deserialize(value, *body);
    }
  });
  RETURN_ON_ERROR(decoded);
  if (!input.str().empty()) {
    return makeError(StatusCode::kDataCorruption, "unexpected trailing maintenance bytes");
  }
  return record;
}

inline Result<PendingRecord> deserializePendingRecord(std::string_view serialized) {
  CHECK_RESULT(record, deserializeMaintenanceRecord<PendingRecord>(serialized));
  RETURN_ON_ERROR(validatePendingRecord(record));
  return record;
}

// ============================================================================
// Request / Response types
// ============================================================================

struct PutReq {
  std::string key;      // variable-length user key
  const uint8_t *data;  // pointer to blob data
  uint64_t size;        // blob size in bytes
  std::map<std::string, std::string> tags{};
};

// Status-only response; a PUT losing LWW to a live value succeeds without writing.
struct PutRsp {};

struct GetReq {
  std::string key;
};

struct GetRsp {
  KeyRecord meta;
  std::vector<uint8_t> data;  // empty if metaOnly or readIntoOutputBuffer
  storage::ETag etag;
  uint64_t logicalSize = 0;
  // The value was read into the buffer attached by PreparedBatchGet::setOutputBuffer instead of `data`.
  bool readIntoOutputBuffer = false;
};

struct DeleteReq {
  std::string key;
};

struct DeleteRsp {
  bool found = false;  // whether the key existed before deletion
};

}  // namespace hf3fs::blob_kv
