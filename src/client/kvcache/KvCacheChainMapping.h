#pragma once

#include <cstdint>
#include <fmt/format.h>
#include <folly/hash/SpookyHashV2.h>
#include <limits>
#include <string>
#include <vector>

#include "client/kvcache/KvCacheKey.h"
#include "common/utils/Result.h"
#include "fbs/mgmtd/MgmtdTypes.h"

namespace hf3fs::kvcache {

// ============================================================================
// Per-blob EC group selection
// ============================================================================

/// Two independent hash seeds keep the root-level and key-level gates statistically
/// independent of each other and of CR-chain placement (which uses seeds 0/1).
inline constexpr uint64_t kPerBlobEcKeySeed = 0x6b7663616365ec01ull;
inline constexpr uint64_t kPerBlobEcRootSeed = 0x6b7663616365ec02ull;
inline constexpr uint64_t kPerBlobEcSpreadSeed = 0x6b7663616365ec03ull;

/// Select within a fixed pool of adjacent partitions, preserving the group offset.
/// The caller validates the routing-dependent partition count before using this layout.
/// Keep the hash/seed stable: overwrites and CLI inspection must agree on the target.
inline Result<uint32_t> selectPerBlobEcGroup(const std::string &table,
                                             const std::string &key,
                                             uint32_t crChainIdx,
                                             uint32_t chainsPerTree,
                                             uint32_t crGroupSize,
                                             uint32_t spreadFactor) {
  if (crGroupSize == 0 || spreadFactor == 0) {
    return makeError(StorageClientCode::kInvalidArg, "cr_group_size and ec_spread_factor must be > 0");
  }
  if (spreadFactor == 1) return crChainIdx / crGroupSize;
  if (chainsPerTree == 0 || chainsPerTree % crGroupSize != 0) {
    return makeError(StorageClientCode::kInvalidArg, "chains_per_tree must be a positive multiple of cr_group_size");
  }
  auto partition = crChainIdx / chainsPerTree;
  auto localGroup = (crChainIdx % chainsPerTree) / crGroupSize;
  auto poolBegin = partition / spreadFactor * spreadFactor;
  auto physicalKey = makePhysicalKey(table, key);
  auto hash = folly::hash::SpookyHashV2::Hash64(physicalKey.data(), physicalKey.size(), kPerBlobEcSpreadSeed);
  uint64_t group = (uint64_t(poolBegin) + hash % spreadFactor) * (chainsPerTree / crGroupSize) + localGroup;
  if (group > std::numeric_limits<uint32_t>::max()) {
    return makeError(StorageClientCode::kInvalidArg, "EC spread group index overflow");
  }
  return static_cast<uint32_t>(group);
}

/// Deterministically map a string to a fraction in [0, 1) under the given seed.
inline double perBlobEcFraction(const std::string &s, uint64_t seed) {
  auto h = folly::hash::SpookyHashV2::Hash64(s.data(), s.size(), seed);
  return static_cast<double>(h) / (static_cast<double>(std::numeric_limits<uint64_t>::max()) + 1.0);
}

/// Two-level deterministic gate for whether a write uses a per-blob EC group:
///   root level — whole tree gated together; passes iff rootRatio >= 1.0 OR hash(root) < rootRatio.
///   key  level — passes iff hash(key) < keyRatio.
/// A write uses a per-blob group iff BOTH levels pass. Deterministic on (root, key), so the choice
/// is stable across retries and overwrites of the same blob. The caller is responsible for first
/// checking that a per-blob allocator is configured.
inline bool shouldUsePerBlobEc(const std::string &key, const std::string &root, double rootRatio, double keyRatio) {
  if (rootRatio < 1.0 && perBlobEcFraction(root, kPerBlobEcRootSeed) >= rootRatio) {
    return false;
  }
  return perBlobEcFraction(key, kPerBlobEcKeySeed) < keyRatio;
}

// ============================================================================
// KvChainMapper — pluggable Key → CR Chain mapping interface
// Note: No blob client equivalent — blob client receives chain from caller.
//       KvCache computes key→CR chain internally via configurable mapper.
// ============================================================================

/// Result of mapping a key to a CR chain: the chain's index within the chain table
/// plus the resolved ChainId (chains[index]). The index is needed by the per-blob EC
/// group allocator (groupIdx = index / cr_group_size).
struct CrChainSelection {
  uint32_t index;
  flat::ChainId chainId;
};

/// Abstract interface for mapping a blob key to a CR chain.
/// Different tables may use different mapping strategies (hash, consistent hash, range, etc.).
///
/// IMPORTANT: Once a mapper is deployed with data written through it, its mapping
/// behavior MUST NOT be changed — doing so would make existing blobs unreachable.
/// If you need a different mapping strategy, create a new mapper class (e.g.
/// HashV2ChainMapper) and keep the old one for backward compatibility.
class KvChainMapper {
 public:
  virtual ~KvChainMapper() = default;

  /// Map a blob key to a CR chain within the given chain table.
  /// @param table          Table name
  /// @param key            Blob key (contains root, depth)
  /// @param chains         All chains in the chain table (ordered)
  /// @param chainsPerTree  Number of chains used per tree
  /// @return Target CR chain index + ChainId
  virtual Result<CrChainSelection> getCRChain(const std::string &table,
                                              const KvBlobKey &key,
                                              const std::vector<flat::ChainId> &chains,
                                              uint32_t chainsPerTree) = 0;
};

/// Default mapper: two-level SpookyHashV2 hash with modular distribution.
///
/// Formula: cr_chain(key) = (hash64(physicalRoot) % tableSize + hash64(physicalKey) % chainsPerTree) % tableSize
///
/// WARNING: Do NOT modify the hash function or formula — this would silently
/// break existing data. Pin test: TestKvCacheChainMapping.cc / HashV1ChainMapperPinTest.
class HashV1ChainMapper : public KvChainMapper {
 public:
  Result<CrChainSelection> getCRChain(const std::string &table,
                                      const KvBlobKey &key,
                                      const std::vector<flat::ChainId> &chains,
                                      uint32_t chainsPerTree) override {
    if (chains.empty()) {
      return makeError(StorageClientCode::kInvalidArg, "chain table is empty");
    }
    if (chainsPerTree == 0) {
      return makeError(StorageClientCode::kInvalidArg, "chainsPerTree must be > 0");
    }
    auto physicalRoot = makePhysicalKey(table, key.root);
    auto physicalKey = makePhysicalKey(table, key.key);
    auto tableSize = static_cast<uint32_t>(chains.size());
    auto treeBase = folly::hash::SpookyHashV2::Hash64(physicalRoot.data(), physicalRoot.size(), 0) % tableSize;
    auto blobOffset = folly::hash::SpookyHashV2::Hash64(physicalKey.data(), physicalKey.size(), 0) % chainsPerTree;
    auto chainIdx = static_cast<uint32_t>((treeBase + blobOffset) % tableSize);
    return CrChainSelection{chainIdx, chains[chainIdx]};
  }
};

/// File-layout mapper: partitions the chain table into N = tableSize / chainsPerTree
/// equal-sized partitions. Each tree is assigned to a random partition (by root hash),
/// and within that partition the root gets a random offset; deeper nodes advance
/// sequentially from the root position (wrapping within the partition).
///
/// Constraint: tableSize must be a multiple of chainsPerTree.
///
/// Formula:
///   N             = tableSize / chainsPerTree
///   partitionIdx  = hash64(physicalRoot, seed=0) % N
///   rootOffset    = hash64(physicalRoot, seed=1) % chainsPerTree
///   offset        = (rootOffset + depth) % chainsPerTree
///   chainIdx      = partitionIdx * chainsPerTree + offset
///
/// This gives spatial locality: nodes of the same tree cluster within one partition,
/// and within that partition they are laid out in depth order — similar to how 3fs
/// lays out file data across chains.
///
/// WARNING: Do NOT modify the hash function or formula — this would silently
/// break existing data. Pin test: TestKvCacheChainMapping.cc / FileLayoutV1ChainMapperPinTest.
class FileLayoutV1ChainMapper : public KvChainMapper {
 public:
  Result<CrChainSelection> getCRChain(const std::string &table,
                                      const KvBlobKey &key,
                                      const std::vector<flat::ChainId> &chains,
                                      uint32_t chainsPerTree) override {
    if (chains.empty()) {
      return makeError(StorageClientCode::kInvalidArg, "chain table is empty");
    }
    if (chainsPerTree == 0) {
      return makeError(StorageClientCode::kInvalidArg, "chainsPerTree must be > 0");
    }
    auto tableSize = static_cast<uint32_t>(chains.size());
    if (tableSize % chainsPerTree != 0) {
      return MAKE_ERROR_F(StorageClientCode::kInvalidArg,
                          "tableSize ({}) must be a multiple of chainsPerTree ({})",
                          tableSize,
                          chainsPerTree);
    }
    auto numPartitions = tableSize / chainsPerTree;
    auto physicalRoot = makePhysicalKey(table, key.root);
    // Use seed=0 for partition selection, seed=1 for root offset within partition.
    auto partitionIdx = static_cast<uint32_t>(
        folly::hash::SpookyHashV2::Hash64(physicalRoot.data(), physicalRoot.size(), 0) % numPartitions);
    auto rootOffset = static_cast<uint32_t>(
        folly::hash::SpookyHashV2::Hash64(physicalRoot.data(), physicalRoot.size(), 1) % chainsPerTree);
    auto offset = (rootOffset + key.depth) % chainsPerTree;
    auto chainIdx = partitionIdx * chainsPerTree + offset;
    return CrChainSelection{chainIdx, chains[chainIdx]};
  }
};

/// HashV2 mapper: like HashV1 but confines each tree to an aligned partition.
///
/// Partitions the chain table into N = tableSize / chainsPerTree equal-sized,
/// aligned partitions. Each tree is assigned to one partition (by root hash),
/// and within that partition blobs are distributed by key hash.
///
/// Constraint: tableSize must be a multiple of chainsPerTree.
///
/// Formula:
///   N             = tableSize / chainsPerTree
///   partitionIdx  = hash64(physicalRoot, seed=0) % N
///   blobOffset    = hash64(physicalKey,  seed=0) % chainsPerTree
///   chainIdx      = partitionIdx * chainsPerTree + blobOffset
///
/// Example (chainsPerTree=75, tableSize=750):
///   tree A → partition 2 → chains [150, 225)
///   tree B → partition 0 → chains [0, 75)
///
/// WARNING: Do NOT modify the hash function or formula — this would silently
/// break existing data. Pin test: TestKvCacheChainMapping.cc / HashV2ChainMapperPinTest.
class HashV2ChainMapper : public KvChainMapper {
 public:
  Result<CrChainSelection> getCRChain(const std::string &table,
                                      const KvBlobKey &key,
                                      const std::vector<flat::ChainId> &chains,
                                      uint32_t chainsPerTree) override {
    if (chains.empty()) {
      return makeError(StorageClientCode::kInvalidArg, "chain table is empty");
    }
    if (chainsPerTree == 0) {
      return makeError(StorageClientCode::kInvalidArg, "chainsPerTree must be > 0");
    }
    auto tableSize = static_cast<uint32_t>(chains.size());
    if (tableSize % chainsPerTree != 0) {
      return MAKE_ERROR_F(StorageClientCode::kInvalidArg,
                          "tableSize ({}) must be a multiple of chainsPerTree ({})",
                          tableSize,
                          chainsPerTree);
    }
    auto numPartitions = tableSize / chainsPerTree;
    auto physicalRoot = makePhysicalKey(table, key.root);
    auto physicalKey = makePhysicalKey(table, key.key);
    auto partitionIdx = static_cast<uint32_t>(
        folly::hash::SpookyHashV2::Hash64(physicalRoot.data(), physicalRoot.size(), 0) % numPartitions);
    auto blobOffset = static_cast<uint32_t>(
        folly::hash::SpookyHashV2::Hash64(physicalKey.data(), physicalKey.size(), 0) % chainsPerTree);
    auto chainIdx = partitionIdx * chainsPerTree + blobOffset;
    return CrChainSelection{chainIdx, chains[chainIdx]};
  }
};

/// HashV3 mapper: like HashV2 but uses different seeds for partition selection
/// and blob offset, fixing a distribution skew in HashV2.
///
/// Problem with HashV2: both partitionIdx and blobOffset use seed=0. When
/// key == root (depth-0 root nodes), physicalRoot == physicalKey so hash values
/// are identical. If numPartitions and chainsPerTree share a common factor g,
/// then hash % numPartitions determines hash % g, which constrains hash %
/// chainsPerTree to only chainsPerTree/g possible residues instead of the full
/// chainsPerTree — root nodes cluster on a subset of chains within their partition.
///
/// Fix: blobOffset uses seed=1, making the two hash values independent.
///
/// Formula:
///   N             = tableSize / chainsPerTree
///   partitionIdx  = hash64(physicalRoot, seed=0) % N
///   blobOffset    = hash64(physicalKey,  seed=1) % chainsPerTree
///   chainIdx      = partitionIdx * chainsPerTree + blobOffset
///
/// WARNING: Do NOT modify the hash function or formula — this would silently
/// break existing data. Pin test: TestKvCacheChainMapping.cc / HashV3ChainMapperPinTest.
class HashV3ChainMapper : public KvChainMapper {
 public:
  Result<CrChainSelection> getCRChain(const std::string &table,
                                      const KvBlobKey &key,
                                      const std::vector<flat::ChainId> &chains,
                                      uint32_t chainsPerTree) override {
    if (chains.empty()) {
      return makeError(StorageClientCode::kInvalidArg, "chain table is empty");
    }
    if (chainsPerTree == 0) {
      return makeError(StorageClientCode::kInvalidArg, "chainsPerTree must be > 0");
    }
    auto tableSize = static_cast<uint32_t>(chains.size());
    if (tableSize % chainsPerTree != 0) {
      return MAKE_ERROR_F(StorageClientCode::kInvalidArg,
                          "tableSize ({}) must be a multiple of chainsPerTree ({})",
                          tableSize,
                          chainsPerTree);
    }
    auto numPartitions = tableSize / chainsPerTree;
    auto physicalRoot = makePhysicalKey(table, key.root);
    auto physicalKey = makePhysicalKey(table, key.key);
    auto partitionIdx = static_cast<uint32_t>(
        folly::hash::SpookyHashV2::Hash64(physicalRoot.data(), physicalRoot.size(), 0) % numPartitions);
    auto blobOffset = static_cast<uint32_t>(
        folly::hash::SpookyHashV2::Hash64(physicalKey.data(), physicalKey.size(), 1) % chainsPerTree);
    auto chainIdx = partitionIdx * chainsPerTree + blobOffset;
    return CrChainSelection{chainIdx, chains[chainIdx]};
  }
};

}  // namespace hf3fs::kvcache
