#include "client/blob_kv/ChunkFooter.h"

#include <cassert>
#include <folly/String.h>
#include <folly/container/F14Set.h>

#include "common/utils/Crc32c.h"
#include "common/utils/Result.h"
#include "common/utils/StatusCode.h"
#include "common/utils/coding.h"

namespace hf3fs::blob_kv {

size_t ChunkFooter::wireSize() const {
  size_t body = bodyFixedWireSize(tablePrefix.size());
  for (auto &entry : entries) {
    body += entryWireSize(entry.key.size(), tagsWireSize(entry.tags), entry.isMultiPart());
  }
  return body + TRAILER_SIZE;
}

Result<size_t> ChunkFooter::serializeInto(uint8_t *dst, size_t capacity) const {
  RETURN_ON_ERROR(validateUniqueKeys());
  const size_t total = wireSize();
  if (total > capacity) {
    return makeError(StatusCode::kInvalidArg,
                     fmt::format("TailRecord wire size {} exceeds buffer capacity {}", total, capacity));
  }

  char *out = reinterpret_cast<char *>(dst);
  size_t pos = 0;

  // ── body ──
  EncodeFixed16(out + pos, static_cast<uint16_t>(tablePrefix.size()));
  pos += 2;
  std::memcpy(out + pos, tablePrefix.data(), tablePrefix.size());
  pos += tablePrefix.size();

  EncodeFixed64(out + pos, createTimestampUs);
  pos += 8;

  if (entries.size() > MAX_KEY_COUNT) [[unlikely]] {
    return makeError(StatusCode::kInvalidArg,
                     fmt::format("footer key count {} exceeds {}", entries.size(), MAX_KEY_COUNT));
  }
  EncodeFixed32(out + pos, static_cast<uint32_t>(entries.size()));
  pos += 4;

  for (auto &entry : entries) {
    if (entry.key.size() > MAX_KEY_LEN) [[unlikely]] {
      return makeError(StatusCode::kInvalidArg,
                       fmt::format("footer entry key length {} exceeds {}", entry.key.size(), MAX_KEY_LEN));
    }
    EncodeFixed16(out + pos, static_cast<uint16_t>(entry.key.size()));
    pos += 2;
    std::memcpy(out + pos, entry.key.data(), entry.key.size());
    pos += entry.key.size();
    EncodeFixed64(out + pos, entry.offset);
    pos += 8;
    EncodeFixed64(out + pos, entry.size);
    pos += 8;
    EncodeFixed32(out + pos, entry.crc32);
    pos += 4;

    // Per-entry flags byte, plus part_index/part_count only when multi-part.
    const bool multiPart = entry.isMultiPart();
    if (entry.partCount == 0 || entry.partIndex >= entry.partCount) [[unlikely]] {
      return makeError(
          StatusCode::kInvalidArg,
          fmt::format("footer entry invalid part info: index={} count={}", entry.partIndex, entry.partCount));
    }
    out[pos++] = multiPart ? static_cast<char>(FooterEntryFlags::kMultiPart) : 0;
    if (multiPart) {
      EncodeFixed16(out + pos, entry.partIndex);
      pos += 2;
      EncodeFixed16(out + pos, entry.partCount);
      pos += 2;
    }

    if (entry.tags.size() > MAX_TAG_COUNT) [[unlikely]] {
      return makeError(StatusCode::kInvalidArg,
                       fmt::format("footer entry tag count {} exceeds {}", entry.tags.size(), MAX_TAG_COUNT));
    }
    EncodeFixed16(out + pos, static_cast<uint16_t>(entry.tags.size()));
    pos += 2;
    for (auto &[tk, tv] : entry.tags) {
      if (tk.size() > UINT16_MAX || tv.size() > UINT16_MAX) [[unlikely]] {
        return makeError(StatusCode::kInvalidArg,
                         fmt::format("footer entry tag too long: key {}B / value {}B", tk.size(), tv.size()));
      }
      EncodeFixed16(out + pos, static_cast<uint16_t>(tk.size()));
      pos += 2;
      std::memcpy(out + pos, tk.data(), tk.size());
      pos += tk.size();
      EncodeFixed16(out + pos, static_cast<uint16_t>(tv.size()));
      pos += 2;
      std::memcpy(out + pos, tv.data(), tv.size());
      pos += tv.size();
    }
  }

  const size_t bodyLen = pos;

  // ── trailer: body_len(4) + body_crc32(4) + flags(8) + version(2) + magic(8) ──
  EncodeFixed32(out + pos, static_cast<uint32_t>(bodyLen));
  pos += 4;
  EncodeFixed32(out + pos, crc32c::checksum(dst, bodyLen));
  pos += 4;
  EncodeFixed64(out + pos, 0);  // trailer flags: none set today (kTailReserved unused)
  pos += 8;
  EncodeFixed16(out + pos, VERSION);
  pos += 2;
  std::memcpy(out + pos, MAGIC, sizeof(MAGIC));
  pos += sizeof(MAGIC);

  assert(pos == total);
  return pos;
}

Result<ChunkFooter> ChunkFooter::deserializeFromTail(const uint8_t *data, size_t len) {
  if (len < TRAILER_SIZE) {
    return makeError(StatusCode::kDataCorruption,
                     fmt::format("buffer size {} smaller than TailRecord trailer {}", len, TRAILER_SIZE));
  }

  const char *src = reinterpret_cast<const char *>(data);

  // ── trailer (parse backwards from the end) ──
  const size_t magicPos = len - sizeof(MAGIC);
  if (std::memcmp(src + magicPos, MAGIC, sizeof(MAGIC)) != 0) {
    return makeError(StatusCode::kDataCorruption, "TailRecord magic mismatch");
  }
  const uint16_t version = DecodeFixed16(src + magicPos - 2);
  if (version != VERSION) {
    return makeError(StatusCode::kDataCorruption,
                     fmt::format("unsupported TailRecord version {}, expected {}", version, VERSION));
  }
  const uint64_t trailerFlags = DecodeFixed64(src + magicPos - 2 - 8);
  if (trailerFlags != 0) {
    return makeError(StatusCode::kDataCorruption,
                     fmt::format("TailRecord has unknown trailer flags 0x{:x}", trailerFlags));
  }
  const size_t trailerStart = len - TRAILER_SIZE;
  const uint32_t bodyLen = DecodeFixed32(src + trailerStart);
  const uint32_t bodyCrc = DecodeFixed32(src + trailerStart + 4);

  if (bodyLen > trailerStart) {
    // The footer body is larger than the buffer we were given (caller read too
    // few tail bytes). This is NOT data corruption — it means footer_reserved
    // is smaller than the actual footer wire size. Use kInvalidArg so callers
    // can distinguish "buffer too short, need retry with larger read" from
    // genuine corruption (kDataCorruption).
    return makeError(
        StatusCode::kInvalidArg,
        fmt::format("TailRecord body_len {} exceeds bytes available before trailer {} (buffer too short, need {})",
                    bodyLen,
                    trailerStart,
                    bodyLen + TRAILER_SIZE));
  }
  const size_t bodyStart = trailerStart - bodyLen;
  if (crc32c::checksum(data + bodyStart, bodyLen) != bodyCrc) {
    return makeError(StatusCode::kDataCorruption, "TailRecord body crc32 mismatch");
  }

  // ── body ──
  size_t pos = bodyStart;
  const size_t bodyEnd = trailerStart;
  auto need = [&](size_t n) { return pos + n <= bodyEnd; };

  ChunkFooter footer;
  footer.version = version;
  if (!need(2)) [[unlikely]] {
    return makeError(StatusCode::kDataCorruption, "footer body truncated at header");
  }
  uint16_t prefixLen = DecodeFixed16(src + pos);
  pos += 2;
  if (!need(prefixLen + 8 + 4)) [[unlikely]] {
    return makeError(StatusCode::kDataCorruption, "footer body truncated at tablePrefix");
  }
  footer.tablePrefix.assign(src + pos, prefixLen);
  pos += prefixLen;

  footer.createTimestampUs = DecodeFixed64(src + pos);
  pos += 8;

  uint32_t keyCount = DecodeFixed32(src + pos);
  pos += 4;
  // Bound persisted counts before allocation, even when the body CRC is valid.
  constexpr size_t minEntrySize = entryWireSize(0, /*tagsWireBytes=*/2, /*multiPart=*/false);
  if (keyCount > (bodyEnd - pos) / minEntrySize) [[unlikely]] {
    return makeError(StatusCode::kDataCorruption, "footer key count exceeds remaining body capacity");
  }
  footer.entries.reserve(keyCount);

  for (uint32_t i = 0; i < keyCount; i++) {
    if (!need(2)) [[unlikely]] {
      return makeError(StatusCode::kDataCorruption, "footer body truncated at entry");
    }
    FooterEntry entry;
    uint16_t keyLen = DecodeFixed16(src + pos);
    pos += 2;
    if (!need(keyLen + 8 + 8 + 4 + 1)) [[unlikely]] {
      return makeError(StatusCode::kDataCorruption, "footer entry exceeds body bounds");
    }
    entry.key.assign(src + pos, keyLen);
    pos += keyLen;
    entry.offset = DecodeFixed64(src + pos);
    pos += 8;
    entry.size = DecodeFixed64(src + pos);
    pos += 8;
    entry.crc32 = DecodeFixed32(src + pos);
    pos += 4;

    const uint8_t entryFlags = static_cast<uint8_t>(src[pos]);
    pos += 1;
    if (entryFlags & ~static_cast<uint8_t>(FooterEntryFlags::kMultiPart)) [[unlikely]] {
      return makeError(StatusCode::kDataCorruption, fmt::format("footer entry has unknown flags 0x{:x}", entryFlags));
    }
    if (entryFlags & FooterEntryFlags::kMultiPart) {
      if (!need(2 + 2)) [[unlikely]] {
        return makeError(StatusCode::kDataCorruption, "footer entry truncated at part info");
      }
      entry.partIndex = DecodeFixed16(src + pos);
      pos += 2;
      entry.partCount = DecodeFixed16(src + pos);
      pos += 2;
      if (entry.partCount <= 1 || entry.partIndex >= entry.partCount) [[unlikely]] {
        return makeError(
            StatusCode::kDataCorruption,
            fmt::format("footer entry invalid part info: index={} count={}", entry.partIndex, entry.partCount));
      }
    }

    if (!need(2)) [[unlikely]] {
      return makeError(StatusCode::kDataCorruption, "footer entry truncated at tag count");
    }
    uint16_t tagCount = DecodeFixed16(src + pos);
    pos += 2;
    for (uint16_t t = 0; t < tagCount; t++) {
      if (!need(2)) [[unlikely]] {
        return makeError(StatusCode::kDataCorruption, "footer entry tag truncated");
      }
      uint16_t tkLen = DecodeFixed16(src + pos);
      pos += 2;
      if (!need(tkLen + 2)) [[unlikely]] {
        return makeError(StatusCode::kDataCorruption, "footer entry tag key exceeds body bounds");
      }
      std::string tk(src + pos, tkLen);
      pos += tkLen;
      uint16_t tvLen = DecodeFixed16(src + pos);
      pos += 2;
      if (!need(tvLen)) [[unlikely]] {
        return makeError(StatusCode::kDataCorruption, "footer entry tag value exceeds body bounds");
      }
      entry.tags.emplace(std::move(tk), std::string(src + pos, tvLen));
      pos += tvLen;
    }

    footer.entries.push_back(std::move(entry));
  }

  if (pos != bodyEnd) {
    return makeError(StatusCode::kDataCorruption,
                     fmt::format("footer body has {} trailing bytes after last entry", bodyEnd - pos));
  }

  RETURN_ON_ERROR(footer.validateUniqueKeys());
  return footer;
}

Result<Void> ChunkFooter::validateUniqueKeys() const {
  if (entries.size() < 2) return Void{};
  folly::F14FastSet<std::string_view> keys;
  keys.reserve(entries.size());
  for (const auto &entry : entries) {
    if (!keys.insert(entry.key).second) [[unlikely]] {
      return makeError(StatusCode::kDataCorruption,
                       fmt::format("duplicate key in Footer: key_hex={}", folly::hexlify(entry.key)));
    }
  }
  return Void{};
}

}  // namespace hf3fs::blob_kv
