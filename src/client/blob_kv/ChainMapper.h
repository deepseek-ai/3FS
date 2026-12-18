#pragma once

#include <array>
#include <cassert>
#include <cstring>
#include <folly/hash/SpookyHashV2.h>
#include <folly/logging/xlog.h>
#include <memory>
#include <span>
#include <string>

#include "client/blob_kv/BlobKVTypes.h"
#include "common/utils/Result.h"
#include "fbs/mgmtd/MgmtdTypes.h"

namespace hf3fs::blob_kv {

// ============================================================================
// ChainMapper — abstract hash strategy for mapping (table, ChunkId) → chain index.
//
// Similar to kvcache's KvChainMapper:
// - KvChainMapper: getCRChain(table, key, chains, chainsPerTree)
// - BlobKV ChainMapper: mapToIndex(table, chunkId, numChains)
//
// hash_v1 hashes chunkId using Hash64(table UUID bytes) as its seed.
// Catalog uses a fixed UUID; the catalog key contains the table name.
//
// IMPORTANT: Once deployed with data, a mapper's behavior MUST NOT change.
// Create new mapper classes for new strategies; keep old ones for backward
// compatibility (same as kvcache's policy).
// ============================================================================

class ChainMapper {
 public:
  virtual ~ChainMapper() = default;

  /// Map raw chunkId bytes for `table` to an index in [0, numChains).
  virtual size_t mapBytesToIndex(const Uuid &table, std::string_view chunkIdBytes, size_t numChains) const = 0;

  /// Map a (table, chunkId) pair to an index in [0, numChains).
  /// @param table Table UUID, or the Catalog's fixed UUID.
  /// @param chunkId   The chunk identifier (already encodes table prefix in its bytes).
  /// @param numChains Number of chains in the chain table.
  size_t mapToIndex(const Uuid &table, const ChunkId &chunkId, size_t numChains) const {
    return mapBytesToIndex(table, chunkId.data(), numChains);
  }

  /// Batch version: map multiple chunkIds to indices in one call (avoids per-element virtual dispatch).
  /// Default implementation loops over mapToIndex; subclasses may override for tighter loops.
  virtual void mapToIndices(const Uuid &table,
                            std::span<const ChunkId> chunkIds,
                            size_t numChains,
                            std::span<size_t> outIndices) const {
    assert(chunkIds.size() == outIndices.size());
    for (size_t i = 0; i < chunkIds.size(); i++) {
      outIndices[i] = mapToIndex(table, chunkIds[i], numChains);
    }
  }
};

// ============================================================================
// HashV1ChainMapper — Hash64(chunkId, seed=Hash64(table)) mod numChains.
//
// Default strategy. Uses table hash as the seed for chunkId hashing, which is
// equivalent to selecting a different hash function per table (universal hashing
// family). This is the most efficient way to incorporate table into the mapping:
// zero-allocation (vs. concatenating table+chunkId into a temporary buffer),
// and SpookyHash guarantees independent outputs across different seeds.
//
// Note: For KeyStore, ChunkId bytes encode the table prefix (via makeMetaChunkId).
//
// For ChunkStore, blobId also carries the table UUID before the chunk UUID.
// hash_v1 deliberately keeps the table-derived seed as well: this layout change
// adds a persistent namespace but does not also change the routing algorithm.
//
// Naming follows kvcache convention (hash_v1, hash_v2, ...).
// ============================================================================

class HashV1ChainMapper : public ChainMapper {
 public:
  size_t mapBytesToIndex(const Uuid &table, std::string_view chunkIdBytes, size_t numChains) const override {
    assert(numChains > 0);
    auto bytes = table.asStringView();
    auto seed = folly::hash::SpookyHashV2::Hash64(bytes.data(), bytes.size(), 0);
    auto hash = folly::hash::SpookyHashV2::Hash64(chunkIdBytes.data(), chunkIdBytes.size(), seed);
    return hash % numChains;
  }

  void mapToIndices(const Uuid &table,
                    std::span<const ChunkId> chunkIds,
                    size_t numChains,
                    std::span<size_t> outIndices) const override {
    assert(chunkIds.size() == outIndices.size());
    auto bytes = table.asStringView();
    auto seed = folly::hash::SpookyHashV2::Hash64(bytes.data(), bytes.size(), 0);
    for (size_t i = 0; i < chunkIds.size(); i++) {
      auto &data = chunkIds[i].data();
      auto hash = folly::hash::SpookyHashV2::Hash64(data.data(), data.size(), seed);
      outIndices[i] = hash % numChains;
    }
  }
};

// ============================================================================
// Factory — creates a ChainMapper from a config string.
//
// Supported values:
//   "hash_v1"  — SpookyHashV2::Hash64(chunkId, seed=Hash64(table)), default
//
// Add new strategies here following kvcache's naming: hash_v2, hash_v3, etc.
// ============================================================================

inline Result<std::shared_ptr<ChainMapper>> createChainMapper(const std::string &name) {
  if (name == "hash_v1") {
    return std::make_shared<HashV1ChainMapper>();
  }
  return makeError(StatusCode::kInvalidArg, fmt::format("unknown chain_mapper: {}", name));
}

}  // namespace hf3fs::blob_kv
