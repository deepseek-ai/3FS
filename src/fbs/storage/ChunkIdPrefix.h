#pragma once

#include <cstdint>
#include <optional>
#include <string_view>

namespace hf3fs::storage {

// ============================================================================
// ChunkIdPrefix — the single registry of every chunk id first byte.
//
// The first byte of a chunk id acts as a type/namespace tag on storage targets.
// Every chunk type MUST be registered in HF3FS_CHUNK_ID_PREFIX_TABLE below;
// subsystem-local enums (blob::ChunkType, kvcache KvChunkType, blob_kv
// KeyStoreChunkType) bind to these values with static_asserts at their
// definition sites. Registering two types with the same byte fails to compile
// (duplicated case label in chunkIdPrefixName), so a new type only needs one
// line here to be conflict-checked and to get a display name in admin tools.
//
// Allocated ranges:
//   0x00~0x0F  blob/file namespace (client/storage/blob/Blob.h)
//              0x00 is also the first byte of every plain 3FS file chunk;
//              blob chunk ids share the file chunk id layout. Only Data..EC
//              (0x00~0x03) are blob layout prefixes.
//              0x04 is the blob directory inline index (raw CR, not a blob layout);
//              0x05~0x0F remain unallocated. New blob layout prefixes also require
//              updating Common.cc layout branches that gate on ChunkIdPrefix::EC.
//   0x10~0x1F  KvCache namespace (client/kvcache/KvCacheBlobMeta.h)
//   0x20~0x2F  Blob KV KeyStore namespace (client/blob_kv/BlobKVTypes.h)
//   0x30~0x7F  unallocated, legacy range-query order
//   0x80~0xFF  unallocated, ascending unsigned-byte range-query order
//              (requires the V6 chunk engine and matching storage protocol support)
//
// Note: within the blob namespace, byte[1] is a further sub-namespace tag,
// registered in DataChunkSubtype below.
//
// The display name is what ChunkId::describeVerbose() prints; for the blob and
// KvCache namespaces it is also what ChunkId::fromVerboseString() accepts.
// Display names must be unique too: the switch only guards the byte value against
// duplicates, while a duplicated displayName would compile but make the reverse
// lookup chunkIdPrefixFromName() silently return the first match.
// ============================================================================

// X(name, value, displayName)
#define HF3FS_CHUNK_ID_PREFIX_TABLE(X)                        \
  /* 0x00~0x0F: blob/file namespace */                        \
  X(Data, 0x00, "Data") /* also every plain 3FS file chunk */ \
  X(Meta, 0x01, "Meta")                                       \
  X(GC, 0x02, "GC")                                           \
  X(EC, 0x03, "EC")                                           \
  X(BlobDirIndex, 0x04, "BlobDir:Index")                      \
  /* 0x10~0x1F: KvCache namespace */                          \
  X(KvData, 0x10, "Kv:Data")                                  \
  X(KvMeta, 0x11, "Kv:Meta")                                  \
  X(KvGC, 0x12, "Kv:GC")                                      \
  X(KvEC, 0x13, "Kv:EC")                                      \
  /* 0x20~0x2F: Blob KV KeyStore namespace */                 \
  X(BlobKvMeta, 0x20, "BlobKv:Meta")                          \
  X(BlobKvPending, 0x21, "BlobKv:Pending")                    \
  X(BlobKvCatalog, 0x22, "BlobKv:Catalog")                    \
  X(BlobKvCandidate, 0x23, "BlobKv:Candidate")

enum class ChunkIdPrefix : uint8_t {
#define HF3FS_CHUNK_ID_PREFIX_ENUMERATOR(name, value, displayName) name = (value),
  HF3FS_CHUNK_ID_PREFIX_TABLE(HF3FS_CHUNK_ID_PREFIX_ENUMERATOR)
#undef HF3FS_CHUNK_ID_PREFIX_ENUMERATOR
};

// Display name of a registered prefix byte; empty for unregistered bytes.
// The switch doubles as the registry's uniqueness check: a duplicated byte in
// HF3FS_CHUNK_ID_PREFIX_TABLE produces a duplicated case label and fails to compile.
constexpr std::string_view chunkIdPrefixName(uint8_t prefix) {
  switch (prefix) {
#define HF3FS_CHUNK_ID_PREFIX_CASE(name, value, displayName) \
  case (value):                                              \
    return displayName;
    HF3FS_CHUNK_ID_PREFIX_TABLE(HF3FS_CHUNK_ID_PREFIX_CASE)
#undef HF3FS_CHUNK_ID_PREFIX_CASE
    default:
      return {};
  }
}

// Reverse lookup: display name -> registered prefix byte.
constexpr std::optional<uint8_t> chunkIdPrefixFromName(std::string_view name) {
#define HF3FS_CHUNK_ID_PREFIX_FROM_NAME(name_, value, displayName) \
  if (name == std::string_view(displayName)) return (value);
  HF3FS_CHUNK_ID_PREFIX_TABLE(HF3FS_CHUNK_ID_PREFIX_FROM_NAME)
#undef HF3FS_CHUNK_ID_PREFIX_FROM_NAME
  return std::nullopt;
}

// ============================================================================
// DataChunkSubtype — registry of byte[1] sub-namespace tags within the blob
// namespace (first byte one of the layout prefixes ChunkIdPrefix::Data..ChunkIdPrefix::EC).
//
// Subsystems share the blob namespace's chain tables and EC/GC lifecycle, and
// byte[1] tells their chunk ids apart. EC/GC derivation only rewrites byte[0]
// (see client/storage/blob/Blob.h getChunkId), so byte[1] stays stable across
// all four derived chunk types of one blob.
//
// Allocated values:
//   0x00  filesystem file chunks — meta::ChunkId's reserved_ byte; its
//         unpack() rejects any other value.
//   0x01  blob directory data (client/blobdir/BlobDirectory.cc); also used
//         under ChunkIdPrefix::BlobDirIndex for its inline index ids.
//   0x02  blob_kv HDD blobs (client/blob_kv/BlobKVTypes.h kHddBlobSubtype)
//   0x03~0xFF  unallocated
// ============================================================================

// X(name, value, displayName)
#define HF3FS_DATA_CHUNK_SUBTYPE_TABLE(X) \
  X(File, 0x00, "File")                   \
  X(BlobDir, 0x01, "BlobDir")             \
  X(BlobKv, 0x02, "BlobKv")

enum class DataChunkSubtype : uint8_t {
#define HF3FS_DATA_CHUNK_SUBTYPE_ENUMERATOR(name, value, displayName) name = (value),
  HF3FS_DATA_CHUNK_SUBTYPE_TABLE(HF3FS_DATA_CHUNK_SUBTYPE_ENUMERATOR)
#undef HF3FS_DATA_CHUNK_SUBTYPE_ENUMERATOR
};

// Display name of a registered subtype byte; empty for unregistered bytes.
// As with chunkIdPrefixName, the switch is the uniqueness check: a duplicated
// byte in HF3FS_DATA_CHUNK_SUBTYPE_TABLE fails to compile.
constexpr std::string_view dataChunkSubtypeName(uint8_t subtype) {
  switch (subtype) {
#define HF3FS_DATA_CHUNK_SUBTYPE_CASE(name, value, displayName) \
  case (value):                                                 \
    return displayName;
    HF3FS_DATA_CHUNK_SUBTYPE_TABLE(HF3FS_DATA_CHUNK_SUBTYPE_CASE)
#undef HF3FS_DATA_CHUNK_SUBTYPE_CASE
    default:
      return {};
  }
}

// The X-macro tables above are expanded at each use site in this header and then
// #undef'd, so a TU that includes this header does not carry stray macro names.
#undef HF3FS_CHUNK_ID_PREFIX_TABLE
#undef HF3FS_DATA_CHUNK_SUBTYPE_TABLE

}  // namespace hf3fs::storage
