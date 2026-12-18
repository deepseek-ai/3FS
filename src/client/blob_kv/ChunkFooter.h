#pragma once

#include <cstdint>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "common/utils/Result.h"

namespace hf3fs::blob_kv {

// ============================================================================
// ChunkFooter — self-describing TailRecord at the end of each packed HDD chunk
//
// Parquet-style footer layout:
//
//   [data records ...][zero gap][footer body][body_len u32][body_crc32 u32][flags u64][version u16][magic 8B]
//                                                                                     ↑ end of the chunk
//                                                                                       (actual Blob length)
//
// Chunks are padded to their planned length: the TailRecord ends exactly at
// that boundary, and the gap between the data region and the footer
// body is zero-filled by the writer. The committed length equals the plan's size,
// so the reader contract (fetch the last min(committed_len, footer_reserved)
// bytes, parse backwards) is unchanged.
//
// The last 10 bytes ([version u16][magic 8B]) are the immutable anchor:
// readers first verify the magic, then read `version` to decide how to parse
// everything before it. This lets the trailer layout itself evolve — a
// version field inside the body could not protect trailer changes, since the
// body can only be located by parsing the trailer first.
//
// FOOTER body wire format (version 1):
//   [prefix_len:2][prefix:prefix_len][create_ts_us:8][key_count:4]
//   for each entry:
//     [key_len:2][key][offset:8][size:8][crc32:4][flags:1]
//     [part_index:2][part_count:2]   (only if flags & kMultiPart)
//     [tag_count:2] then per tag: [tk_len:2][tk][tv_len:2][tv]
//
// `create_ts_us` is the physical materialization time for diagnostics and
// association with PendingRecord. It is not a business version: only the
// current KeyRecord determines whether a member is referenced.
//
// Per-entry `flags` bit0 (kMultiPart) marks an entry that is one part of a
// value spanning multiple chunks; part_index/part_count then give its position
// (keeps a large object's HDD chunks self-describing).
// For the common single-part entry the flag byte is the only cost. Remaining
// flag bits are reserved and must be zero (readers reject unknown bits).
// `crc32` covers this entry's physical bytes; whole-value CRC and logical part
// ordering live in KeyRecord.
//
// Trailer `flags` (u64, distinct from the per-entry flags — 64 bits so we
// never run out of reserved room; the footer budget easily absorbs it): bit0
// kTailReserved is RESERVED, never written today (a future in-chunk append back
// pointer). No PUT conflict policy is persisted in Footer or PendingRecord.
// With immutable sealed chunks every chunk
// is written once and sealed; readers reject unknown/reserved bits. Any further
// trailer-layout change goes through the `version` anchor, not reserved fields.
//
// Reader contract: read the last min(committed_len, footer_reserved) bytes,
// verify the tail magic, then parse backwards. The writer budgets
// body + trailer <= footer_reserved, so a footer_reserved-sized first read
// always yields the whole record, clamped to the committed length for small chunks.
// ============================================================================

/// TailRecord trailer flag bits (u64 on wire). Unknown bits are rejected by
/// the reader.
enum TailRecordFlags : uint64_t {
  // 0x01 kTailReserved — RESERVED, not implemented. Earmarked for a future
  // in-chunk append back pointer (a prev_tail_end u64 in the body pointing at
  // the previous TailRecord in the same chunk). Writers never set it today.
  //
  // Footer describes immutable physical membership, never a replayable PUT.
  kTailReserved = 0x01,
};

/// FooterEntry flag bits. Unknown bits are rejected by the reader.
enum FooterEntryFlags : uint8_t {
  kMultiPart = 0x01,  // entry is one part of a value spanning multiple chunks
  // Remaining bits are reserved. Compaction preserves original LWW timestamps
  // in KeyRecord, not in per-entry Footer fields.
};

struct FooterEntry {
  std::string key;                            // variable-length user key
  uint64_t offset;                            // byte offset within chunk data region
  uint64_t size;                              // data length
  uint32_t crc32 = 0;                         // CRC32C of the data (this part's bytes for multi-part)
  uint16_t partIndex = 0;                     // 0-based part position (multi-part only)
  uint16_t partCount = 1;                     // total parts; 1 = single-part (no part info on wire)
  std::map<std::string, std::string> tags{};  // user tags stored with the physical entry

  bool isMultiPart() const { return partCount > 1; }
};

struct ChunkFooter {
  Result<Void> validateUniqueKeys() const;
  /// 8-byte magic at the very end of the chunk.
  static constexpr char MAGIC[8] = {'3', 'F', 'S', '-', 'B', 'K', 'V', 'T'};
  /// TailRecord format version, stored in the trailer next to the magic.
  static constexpr uint16_t VERSION = 1;
  /// Trailer: body_len(4) + body_crc32(4) + flags(8) + version(2) + magic(8).
  static constexpr size_t TRAILER_SIZE = 4 + 4 + 8 + 2 + 8;
  static constexpr size_t MAX_KEY_LEN = UINT16_MAX;    // key_len is encoded as uint16
  static constexpr size_t MAX_TAG_COUNT = UINT16_MAX;  // tag_count is encoded as uint16
  static constexpr size_t MAX_KEY_COUNT = UINT32_MAX;  // key_count is encoded as uint32

  static Result<Void> validateBudget(uint64_t chunkSize, uint64_t footerReserved) {
    if (footerReserved < TRAILER_SIZE || footerReserved >= chunkSize) {
      return makeError(StatusCode::kInvalidArg,
                       fmt::format("footer_reserved ({}) must be >= trailer size ({}) and < chunk_size ({})",
                                   footerReserved,
                                   TRAILER_SIZE,
                                   chunkSize));
    }
    return Void{};
  }

  /// Wire size of one tag pair: tk_len(2) + tk + tv_len(2) + tv.
  static constexpr size_t tagWireSize(size_t keyLen, size_t valueLen) { return 2 + keyLen + 2 + valueLen; }

  /// Wire size of an entry's tags block: tag_count(2) + each tag pair.
  static size_t tagsWireSize(const std::map<std::string, std::string> &tags) {
    size_t total = 2;
    for (auto &[k, v] : tags) {
      total += tagWireSize(k.size(), v.size());
    }
    return total;
  }

  /// Wire size of one serialized entry:
  /// key_len(2) + key + offset(8) + size(8) + crc32(4) + flags(1)
  /// [+ part_index(2) + part_count(2) if multi-part] + tags block.
  static constexpr size_t entryWireSize(size_t keyLen, size_t tagsWireBytes, bool multiPart) {
    return 2 + keyLen + 8 + 8 + 4 + 1 + (multiPart ? /*part_index*/ 2 + /*part_count*/ 2 : 0) + tagsWireBytes;
  }

  /// Wire size of the body excluding entries:
  /// prefix_len(2) + prefix + create_ts_us(8) + key_count(4).
  static constexpr size_t bodyFixedWireSize(size_t prefixLen) { return 2 + prefixLen + 8 + 4; }

  uint16_t version = VERSION;
  std::string tablePrefix;         // Raw table UUID16 bytes; v1 retains the length prefix.
  uint64_t createTimestampUs = 0;  // Pack materialization time; foreground PUT uses its LWW time.
  std::vector<FooterEntry> entries;

  /// Total wire size (body + trailer) when serialized.
  size_t wireSize() const;

  /// Serialize body + trailer into dst. Returns total bytes written (== wireSize()).
  /// Returns error if it does not fit in capacity or an entry exceeds a wire-format limit.
  Result<size_t> serializeInto(uint8_t *dst, size_t capacity) const;

  /// Parse a TailRecord whose trailer ends exactly at data+len (i.e. the buffer
  /// tail is the chunk's committed end). Verifies magic, trailer flags (must be
  /// contains only supported bits) and the body CRC32C, then parses backwards
  /// from the trailer.
  /// Error codes:
  ///   kInvalidArg     — body_len says the body starts before `data` (caller
  ///                     read fewer tail bytes than the record requires). This
  ///                     is NOT corruption: the caller should retry with a
  ///                     larger buffer (at least body_len + TRAILER_SIZE bytes).
  ///   kDataCorruption — magic mismatch, CRC failure, unknown flags/version,
  ///                     or body parse failure. Data is genuinely corrupt.
  static Result<ChunkFooter> deserializeFromTail(const uint8_t *data, size_t len);
};

}  // namespace hf3fs::blob_kv
