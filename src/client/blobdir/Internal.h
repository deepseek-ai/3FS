#pragma once

// Shared internals of the BlobDirectory implementation files (BlobDirectory.cc, Read.cc,
// Write.cc, Remove.cc) — not part of the public interface.

#include <cstring>
#include <folly/lang/Bits.h>
#include <folly/logging/xlog.h>
#include <limits>
#include <span>
#include <string_view>

#include "client/blobdir/BlobDirectory.h"
#include "common/monitor/Recorder.h"
#include "common/serde/Serde.h"
#include "common/utils/Varint64.h"

namespace hf3fs::blobdir::detail {

/* Operation metrics: one OperationRecorder over every public blob-granular operation —
   blob_dir.op.{total,fails,current,succ_latency,fail_latency}, tagged {instance = the
   operation} with statusCode on fails.
   Recorded at the BlobDirectory interface so every user is covered alike (FUSE, the meta
   GC sweep, tools); FUSE-only rejections and session lifecycle events stay
   under fuse.blob.*. Internal chunk primitives are not recorded — the storage client
   already meters the per-IO layer. */

monitor::OperationRecorder &opRecorder();  // defined in BlobDirectory.cc

inline monitor::OperationRecorder::Guard recordOp(std::string_view op) {
  return opRecorder().record(monitor::instanceTagSet(std::string(op)));
}

inline Result<std::span<const uint32_t>> layoutChains(const meta::Layout &layout) {
  // meta validates layouts at creation (Layout::valid rejects chunkSize/stripeSize 0);
  // this local gate only keeps a corrupt layout from dividing by zero in the callers
  if (layout.empty() || layout.stripeSize == 0 || layout.chunkSize == 0) {
    return makeError(StatusCode::kInvalidArg, "blob dir layout is empty or invalid");
  }
  auto chains = layout.getChainIndexList();
  if (chains.empty() || chains.size() != layout.stripeSize) {
    return makeError(StatusCode::kInvalidArg,
                     fmt::format("blob dir layout is invalid: stripe {} chains {}", layout.stripeSize, chains.size()));
  }
  return chains;
}

/* BlobIndex — the entire content of an inline index chunk, the commit point.
   A serde-serialized table (protocol constant): the table's length prefix gives
   forward-compatible field extension (older readers skip appended fields, and fields
   missing from older records decode as defaults), the varint keeps small blobs' records
   small, and a record that fails to deserialize is corruption by definition — transport
   and at-rest integrity are the RPC and storage layers' checksums, so the record carries
   no checksum of its own. formatVersion marks incompatible changes only.
   Every field's position and wire type are frozen (new data goes into appended fields), so
   readers can decode a newer record and reject an unsupported version.
   Storage returns the index chunk's etag with point reads and range lists. It holds
   the data UUID in all supported formats and, from format 2 on, the revision sequence. */

struct BlobIndex {
  SERDE_STRUCT_FIELD(blobLength, Varint64(0));
  // The default is the format of records written before this field, not the current one.
  SERDE_STRUCT_FIELD(formatVersion, uint8_t(0));
  // Present iff the generation's data does not use the directory's index layout;
  // requires format kBlobFormatDataLayout or later.
  SERDE_STRUCT_FIELD(dataLayout, std::optional<meta::Layout>());
  // Unix microseconds of this content version; absent in older records.
  SERDE_STRUCT_FIELD(mtimeUs, uint64_t(0));
};

// A data layout must be addressable like the index layout, without progressive stripes.
inline Result<Void> validateDataLayout(const meta::Layout &layout) {
  RETURN_ON_ERROR(layoutChains(layout));
  if (layout.progressiveStripe()) {
    return makeError(StatusCode::kInvalidArg, "blob data layout uses progressive stripes");
  }
  return Void{};
}

// The record a current writer commits for a generation of `blobLength` bytes: the lowest
// format version that can express it.
inline BlobIndex makeIndex(uint64_t blobLength,
                           std::optional<meta::Layout> dataLayout = std::nullopt,
                           uint64_t mtimeUs = 0) {
  BlobIndex index;
  index.blobLength = Varint64(blobLength);
  index.formatVersion = dataLayout ? BlobDirectory::kBlobFormatDataLayout : BlobDirectory::kBlobFormatBase;
  index.dataLayout = std::move(dataLayout);
  index.mtimeUs = mtimeUs;
  return index;
}

// Serialized bytes of `index`. The engine inline cap is the only size bound — the FATAL
// can only fire if BlobIndex grows past what an inline chunk can hold at all.
inline auto encodeIndex(const BlobIndex &index) {
  auto bytes = serde::serializeBytes(index);
  XLOGF_IF(FATAL,
           bytes.size() > BlobDirectory::kIndexChunkSize,
           "BUG: blob index record {} bytes exceeds the inline cap {}",
           bytes.size(),
           BlobDirectory::kIndexChunkSize);
  return bytes;
}

inline Result<BlobIndex> decodeIndex(std::string_view bytes) {
  // The decode-side cap is the engine's inline cap: a newer writer's record may carry
  // fields this client does not know and must still decode here (the serde table's
  // length prefix skips them).
  if (bytes.empty() || bytes.size() > BlobDirectory::kIndexChunkSize) {
    return makeError(StatusCode::kDataCorruption, fmt::format("bad blob index size {}", bytes.size()));
  }
  BlobIndex index;
  auto result = serde::deserialize(index, bytes);
  if (result.hasError()) {
    return makeError(StatusCode::kDataCorruption, fmt::format("bad blob index record: {}", result.error()));
  }
  if (index.formatVersion > BlobDirectory::kMaxBlobFormatVersion) {
    return makeError(StatusCode::kNotSupported,
                     fmt::format("blob index record uses format version {}, this client supports up to {}",
                                 index.formatVersion,
                                 BlobDirectory::kMaxBlobFormatVersion));
  }
  if (index.dataLayout) {
    if (index.formatVersion < BlobDirectory::kBlobFormatDataLayout) {
      return makeError(
          StatusCode::kDataCorruption,
          fmt::format("blob index record carries a data layout at format version {}", index.formatVersion));
    }
    if (auto valid = validateDataLayout(*index.dataLayout); valid.hasError()) {
      return makeError(StatusCode::kDataCorruption, fmt::format("bad blob data layout: {}", valid.error()));
    }
  }
  return index;
}

// Current puts and guarded removals use the 16-byte etag of formats 0/1.
inline storage::ETag generationTag(const Uuid &putUuid) { return putUuid.asString(); }

inline constexpr size_t kVersionedETagSize = sizeof(Uuid::data) + sizeof(uint64_t);

// Both supported etag encodings start with the data UUID. Call after checking the size.
inline Uuid etagUuid(const storage::ETag &etag) {
  Uuid uuid;
  std::memcpy(uuid.data, etag.data(), sizeof(uuid.data));
  return uuid;
}

// Decode the record first: an unsupported newer format fails with kNotSupported before
// its etag is inspected, and the supported version selects the etag encoding. Every
// format >= kBlobFormatVersionedETag carries (UUID, big-endian seq >= 1); older formats
// carry the UUID alone. Any other etag is a broken invariant, never a compatible
// record, hence DFATAL.
inline Result<BlobDirectory::BlobAttr> decodeBlobAttr(std::string_view bytes,
                                                      const storage::ETag &etag,
                                                      const storage::ChunkId &indexId,
                                                      UtcTime timestamp) {
  auto record = decodeIndex(bytes);
  RETURN_ON_ERROR(record);
  const bool versioned = record->formatVersion >= BlobDirectory::kBlobFormatVersionedETag;
  const size_t expected = versioned ? kVersionedETagSize : sizeof(Uuid::data);
  if (etag.size() != expected) {
    auto msg = fmt::format("blob index {} format {} expects {} etag bytes, got {}",
                           indexId,
                           record->formatVersion,
                           expected,
                           etag.size());
    XLOGF(DFATAL, "{}", msg);
    return makeError(StatusCode::kDataCorruption, std::move(msg));
  }
  BlobDirectory::BlobAttr attr{record->blobLength, etagUuid(etag), timestamp, std::move(record->dataLayout)};
  if (record->mtimeUs != 0) {
    if (record->mtimeUs > uint64_t(std::numeric_limits<int64_t>::max())) {
      return makeError(StatusCode::kDataCorruption,
                       fmt::format("blob index {} mtime out of range: {}", indexId, record->mtimeUs));
    }
    attr.timestamp = UtcTime::fromMicroseconds(record->mtimeUs);
    attr.hasPersistedMtime = true;
  }
  if (versioned) {
    attr.seq = folly::Endian::big(folly::loadUnaligned<uint64_t>(etag.data() + sizeof(Uuid::data)));
    if (attr.seq == 0) {
      auto msg = fmt::format("blob index {} format {} has a zero etag sequence", indexId, record->formatVersion);
      XLOGF(DFATAL, "{}", msg);
      return makeError(StatusCode::kDataCorruption, std::move(msg));
    }
  }
  return attr;
}

}  // namespace hf3fs::blobdir::detail
