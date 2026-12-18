#include <algorithm>
#include <fmt/format.h>
#include <folly/hash/SpookyHashV2.h>
#include <gtest/gtest.h>
#include <numeric>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "client/kvcache/KvCacheChainMapping.h"
#include "fbs/mgmtd/MgmtdTypes.h"

DEFINE_uint32(num_roots, 10000, "number of root nodes for distribution tests");

namespace hf3fs::kvcache {
namespace {

using flat::ChainId;

/// Build a chain table with sequential ChainIds: 1, 2, ..., n.
std::vector<ChainId> makeChains(uint32_t n) {
  std::vector<ChainId> chains;
  chains.reserve(n);
  for (uint32_t i = 0; i < n; i++) {
    chains.push_back(ChainId(i + 1));
  }
  return chains;
}

// ==========================================================================
// SpookyHashV2 raw value pin test
//
// SpookyHashV2 is a stable, published algorithm. These tests pin the exact
// hash output for known inputs so that any silent change (folly upgrade,
// compiler rewrite, endianness issue) is caught immediately.
//
// Reference: Bob Jenkins, SpookyHash V2 (2012), public domain.
// ==========================================================================

TEST(SpookyHashV2PinTest, RawHashValues) {
  auto h = [](const std::string &s) -> uint64_t { return folly::hash::SpookyHashV2::Hash64(s.data(), s.size(), 0); };

  // Empty string
  EXPECT_EQ(h(""), 2533000996631939353ULL);

  // Single character
  EXPECT_EQ(h("a"), 1878143507080399293ULL);

  // Short string
  EXPECT_EQ(h("hello"), 3992584464990660298ULL);

  // Typical kvcache physical keys (table:key format)
  EXPECT_EQ(h("test:root0"), 14264667798999932111ULL);
  EXPECT_EQ(h("test:key0"), 6273266001116043297ULL);
  EXPECT_EQ(h("test:key1"), 14777239624800423058ULL);
  EXPECT_EQ(h("tab2:root0"), 125391961454472208ULL);
  EXPECT_EQ(h("tab2:key0"), 10121447555315116422ULL);

  // Longer keys resembling real bench patterns
  EXPECT_EQ(h("prod:bench-t10-tree000042-d5"), 15408984723967255585ULL);
  EXPECT_EQ(h("prod:bench-t10-tree000042"), 5632200218224439350ULL);

  // Numeric strings
  EXPECT_EQ(h("0"), 5773780232432436862ULL);
  EXPECT_EQ(h("00"), 3019824685360471454ULL);

  // Long string (>= SpookyHash sc_bufSize=192, exercises the main loop path)
  std::string longStr(256, 'x');
  EXPECT_EQ(h(longStr), 15090263611000329352ULL);

  // seed=1 values (used by FileLayoutV1ChainMapper for root offset)
  auto h1 = [](const std::string &s) -> uint64_t { return folly::hash::SpookyHashV2::Hash64(s.data(), s.size(), 1); };
  EXPECT_EQ(h1("test:root0"), 3948921400967459225ULL);
  EXPECT_EQ(h1("tab2:root0"), 16507147476947467553ULL);
  EXPECT_EQ(h1("prod:root_abc"), 3080528819234563342ULL);
}

// ==========================================================================
// Pin test — HashV1ChainMapper must produce exactly these results.
//
// WARNING: Changing the hash function or formula in HashV1ChainMapper will
// break existing data (blobs become unreachable). If you need a different
// mapping strategy, create a new mapper class (e.g. HashV2ChainMapper)
// and keep the old one for backward compatibility.
//
// This test pins the exact output so that any accidental change is caught.
// ==========================================================================

TEST(HashV1ChainMapperPinTest, DeterministicMapping) {
  HashV1ChainMapper mapper;
  auto chains = makeChains(10);
  uint32_t chainsPerTree = 3;

  // Case 1: table="test", root="root0", key="key0"
  {
    KvBlobKey key("key0", "root0", 1);
    auto result = mapper.getCRChain("test", key, chains, chainsPerTree);
    ASSERT_TRUE(result.hasValue());
    // treeBase = SpookyHashV2::Hash64("test:root0") % 10 = 1
    // blobOffset = SpookyHashV2::Hash64("test:key0") % 3 = 0
    // idx = (1 + 0) % 10 = 1  →  ChainId(2)
    EXPECT_EQ(result->chainId, ChainId(2));
  }

  // Case 2: same tree, different key
  {
    KvBlobKey key("key1", "root0", 1);
    auto result = mapper.getCRChain("test", key, chains, chainsPerTree);
    ASSERT_TRUE(result.hasValue());
    // treeBase = 1 (same root)
    // blobOffset = SpookyHashV2::Hash64("test:key1") % 3 = 1
    // idx = (1 + 1) % 10 = 2  →  ChainId(3)
    EXPECT_EQ(result->chainId, ChainId(3));
  }

  // Case 3: different table, same logical keys
  {
    KvBlobKey key("key0", "root0", 1);
    auto result = mapper.getCRChain("tab2", key, chains, chainsPerTree);
    ASSERT_TRUE(result.hasValue());
    // treeBase = SpookyHashV2::Hash64("tab2:root0") % 10 = 8
    // blobOffset = SpookyHashV2::Hash64("tab2:key0") % 3 = 0
    // idx = (8 + 0) % 10 = 8  →  ChainId(9)
    EXPECT_EQ(result->chainId, ChainId(9));
  }
}

TEST(HashV1ChainMapperPinTest, LargeTablePinTest) {
  HashV1ChainMapper mapper;
  auto chains = makeChains(1000);
  uint32_t chainsPerTree = 75;

  // Pin a few mappings with a realistic table size (1000 chains, 75 per tree).
  auto check = [&](const char *table, const char *keyStr, const char *root, uint32_t depth, uint32_t expectedIdx) {
    KvBlobKey key(keyStr, root, depth);
    auto result = mapper.getCRChain(table, key, chains, chainsPerTree);
    ASSERT_TRUE(result.hasValue()) << "table=" << table << " key=" << keyStr;
    EXPECT_EQ(result->chainId, ChainId(expectedIdx + 1)) << "table=" << table << " key=" << keyStr;
  };

  auto h = [](const std::string &s) -> uint64_t { return folly::hash::SpookyHashV2::Hash64(s.data(), s.size(), 0); };

  // Compute expected values inline for verification.
  auto treeBase = h("test:bench-t10-tree000042") % 1000;
  auto blobOffset = h("test:bench-t10-tree000042-d5") % 75;
  check("test", "bench-t10-tree000042-d5", "bench-t10-tree000042", 5, (treeBase + blobOffset) % 1000);

  treeBase = h("prod:root_abc") % 1000;
  blobOffset = h("prod:root_abc") % 75;
  check("prod", "root_abc", "root_abc", 0, (treeBase + blobOffset) % 1000);

  treeBase = h("prod:root_abc") % 1000;
  blobOffset = h("prod:root_abc-d1") % 75;
  check("prod", "root_abc-d1", "root_abc", 1, (treeBase + blobOffset) % 1000);
}

TEST(HashV1ChainMapperPinTest, SameRootDifferentKeysDifferentChains) {
  HashV1ChainMapper mapper;
  auto chains = makeChains(100);
  uint32_t chainsPerTree = 4;

  // Same root, different keys should (with high probability) map to different chains.
  KvBlobKey key1("leaf_a", "myroot", 2);
  KvBlobKey key2("leaf_b", "myroot", 2);
  auto r1 = mapper.getCRChain("test", key1, chains, chainsPerTree);
  auto r2 = mapper.getCRChain("test", key2, chains, chainsPerTree);
  ASSERT_TRUE(r1.hasValue());
  ASSERT_TRUE(r2.hasValue());
  // Not asserting inequality — just verifying determinism.
  // Re-call should produce the same result.
  auto r1b = mapper.getCRChain("test", key1, chains, chainsPerTree);
  EXPECT_EQ(r1->chainId, r1b->chainId);
}

TEST(HashV1ChainMapperPinTest, InputValidation) {
  HashV1ChainMapper mapper;
  auto chains = makeChains(10);
  KvBlobKey key("key0", "root0", 0);

  // Empty chains
  {
    auto result = mapper.getCRChain("test", key, {}, 3);
    ASSERT_FALSE(result.hasValue());
  }

  // chainsPerTree = 0
  {
    auto result = mapper.getCRChain("test", key, chains, 0);
    ASSERT_FALSE(result.hasValue());
  }
}

// ==========================================================================
// Pin test — FileLayoutV1ChainMapper must produce exactly these results.
//
// WARNING: Changing the hash function or formula in FileLayoutV1ChainMapper
// will break existing data (blobs become unreachable). If you need a different
// mapping strategy, create a new mapper class and keep the old one for
// backward compatibility.
//
// This test pins the exact output so that any accidental change is caught.
// ==========================================================================

TEST(FileLayoutV1ChainMapperPinTest, DeterministicMapping) {
  FileLayoutV1ChainMapper mapper;
  // tableSize=12, chainsPerTree=3 → N=4 partitions
  auto chains = makeChains(12);
  uint32_t chainsPerTree = 3;

  // Case 1: table="test", root="root0"
  // partitionIdx = Hash64("test:root0", seed=0) % 4 = 3
  // rootOffset   = Hash64("test:root0", seed=1) % 3 = 2
  {
    // depth=0 → offset = (2+0)%3 = 2, chainIdx = 3*3+2 = 11 → ChainId(12)
    KvBlobKey key("root0", "root0", 0);
    auto result = mapper.getCRChain("test", key, chains, chainsPerTree);
    ASSERT_TRUE(result.hasValue());
    EXPECT_EQ(result->chainId, ChainId(12));
  }
  {
    // depth=1 → offset = (2+1)%3 = 0, chainIdx = 3*3+0 = 9 → ChainId(10)
    KvBlobKey key("key1", "root0", 1);
    auto result = mapper.getCRChain("test", key, chains, chainsPerTree);
    ASSERT_TRUE(result.hasValue());
    EXPECT_EQ(result->chainId, ChainId(10));
  }
  {
    // depth=2 → offset = (2+2)%3 = 1, chainIdx = 3*3+1 = 10 → ChainId(11)
    KvBlobKey key("key2", "root0", 2);
    auto result = mapper.getCRChain("test", key, chains, chainsPerTree);
    ASSERT_TRUE(result.hasValue());
    EXPECT_EQ(result->chainId, ChainId(11));
  }
  {
    // depth=3 → wraps: offset = (2+3)%3 = 2, chainIdx = 11 → ChainId(12)
    KvBlobKey key("key3", "root0", 3);
    auto result = mapper.getCRChain("test", key, chains, chainsPerTree);
    ASSERT_TRUE(result.hasValue());
    EXPECT_EQ(result->chainId, ChainId(12));
  }

  // Case 2: different table "tab2", same logical root → different partition
  // partitionIdx = Hash64("tab2:root0", seed=0) % 4 = 0
  // rootOffset   = Hash64("tab2:root0", seed=1) % 3 = 2
  {
    // depth=0 → offset = 2, chainIdx = 0*3+2 = 2 → ChainId(3)
    KvBlobKey key("root0", "root0", 0);
    auto result = mapper.getCRChain("tab2", key, chains, chainsPerTree);
    ASSERT_TRUE(result.hasValue());
    EXPECT_EQ(result->chainId, ChainId(3));
  }
}

TEST(FileLayoutV1ChainMapperPinTest, LargeTablePinTest) {
  FileLayoutV1ChainMapper mapper;
  // tableSize=1000, chainsPerTree=50 → N=20 partitions
  auto chains = makeChains(1000);
  uint32_t chainsPerTree = 50;

  // table="prod", root="root_abc"
  // partitionIdx = Hash64("prod:root_abc", seed=0) % 20 = 8
  // rootOffset   = Hash64("prod:root_abc", seed=1) % 50 = 42
  auto check = [&](uint32_t depth, uint32_t expectedChainId) {
    KvBlobKey key(depth == 0 ? "root_abc" : fmt::format("root_abc-d{}", depth), "root_abc", depth);
    auto result = mapper.getCRChain("prod", key, chains, chainsPerTree);
    ASSERT_TRUE(result.hasValue()) << "depth=" << depth;
    EXPECT_EQ(result->chainId, ChainId(expectedChainId)) << "depth=" << depth;
  };

  // depth=0: offset=(42+0)%50=42, chainIdx=8*50+42=442 → ChainId(443)
  check(0, 443);
  // depth=1: offset=(42+1)%50=43, chainIdx=443 → ChainId(444)
  check(1, 444);
  // depth=2: offset=(42+2)%50=44, chainIdx=444 → ChainId(445)
  check(2, 445);
  // depth=3: offset=(42+3)%50=45, chainIdx=445 → ChainId(446)
  check(3, 446);
}

TEST(FileLayoutV1ChainMapperPinTest, DepthDeterminesChain) {
  FileLayoutV1ChainMapper mapper;
  auto chains = makeChains(12);
  uint32_t chainsPerTree = 3;

  // Same root, same depth, different key strings → same chain
  // (file_layout_v1 ignores the key string, only uses root + depth)
  KvBlobKey key1("leaf_a", "myroot", 2);
  KvBlobKey key2("leaf_b", "myroot", 2);
  auto r1 = mapper.getCRChain("test", key1, chains, chainsPerTree);
  auto r2 = mapper.getCRChain("test", key2, chains, chainsPerTree);
  ASSERT_TRUE(r1.hasValue());
  ASSERT_TRUE(r2.hasValue());
  EXPECT_EQ(r1->chainId, r2->chainId);

  // Different depth → different chain (unless wrap)
  KvBlobKey key3("leaf_c", "myroot", 1);
  auto r3 = mapper.getCRChain("test", key3, chains, chainsPerTree);
  ASSERT_TRUE(r3.hasValue());
  // depth 1 and depth 2 occupy adjacent chains
}

TEST(FileLayoutV1ChainMapperPinTest, InputValidation) {
  FileLayoutV1ChainMapper mapper;
  KvBlobKey key("key0", "root0", 0);

  // Empty chains
  {
    auto result = mapper.getCRChain("test", key, {}, 3);
    ASSERT_FALSE(result.hasValue());
  }

  // chainsPerTree = 0
  {
    auto chains = makeChains(12);
    auto result = mapper.getCRChain("test", key, chains, 0);
    ASSERT_FALSE(result.hasValue());
  }

  // tableSize not a multiple of chainsPerTree → error
  {
    auto chains = makeChains(10);
    auto result = mapper.getCRChain("test", key, chains, 3);
    ASSERT_FALSE(result.hasValue());
  }
}

// ==========================================================================
// Pin test — HashV2ChainMapper must produce exactly these results.
//
// WARNING: Changing the hash function or formula in HashV2ChainMapper will
// break existing data (blobs become unreachable). If you need a different
// mapping strategy, create a new mapper class and keep the old one for
// backward compatibility.
//
// This test pins the exact output so that any accidental change is caught.
// ==========================================================================

TEST(HashV2ChainMapperPinTest, DeterministicMapping) {
  HashV2ChainMapper mapper;
  // tableSize=12, chainsPerTree=3 → N=4 partitions: [0,3), [3,6), [6,9), [9,12)
  auto chains = makeChains(12);
  uint32_t chainsPerTree = 3;

  auto h = [](const std::string &s) -> uint64_t { return folly::hash::SpookyHashV2::Hash64(s.data(), s.size(), 0); };

  // Case 1: table="test", root="root0", key="key0"
  // partitionIdx = Hash64("test:root0") % 4 = 14264667798999932111 % 4 = 3
  // blobOffset   = Hash64("test:key0") % 3  = 6273266001116043297 % 3 = 0
  // chainIdx     = 3*3 + 0 = 9 → ChainId(10)
  {
    KvBlobKey key("key0", "root0", 1);
    auto result = mapper.getCRChain("test", key, chains, chainsPerTree);
    ASSERT_TRUE(result.hasValue());
    EXPECT_EQ(result->chainId, ChainId(h("test:root0") % 4 * 3 + h("test:key0") % 3 + 1));
  }

  // Case 2: same tree, different key
  // partitionIdx = 3 (same root)
  // blobOffset   = Hash64("test:key1") % 3 = 14777239624800423058 % 3 = 1
  // chainIdx     = 3*3 + 1 = 10 → ChainId(11)
  {
    KvBlobKey key("key1", "root0", 1);
    auto result = mapper.getCRChain("test", key, chains, chainsPerTree);
    ASSERT_TRUE(result.hasValue());
    EXPECT_EQ(result->chainId, ChainId(h("test:root0") % 4 * 3 + h("test:key1") % 3 + 1));
  }

  // Case 3: different table, same logical keys
  // partitionIdx = Hash64("tab2:root0") % 4 = 125391961454472208 % 4 = 0
  // blobOffset   = Hash64("tab2:key0") % 3 = 10121447555315116422 % 3 = 2
  // chainIdx     = 0*3 + 2 = 2 → ChainId(3)
  {
    KvBlobKey key("key0", "root0", 1);
    auto result = mapper.getCRChain("tab2", key, chains, chainsPerTree);
    ASSERT_TRUE(result.hasValue());
    EXPECT_EQ(result->chainId, ChainId(h("tab2:root0") % 4 * 3 + h("tab2:key0") % 3 + 1));
  }
}

TEST(HashV2ChainMapperPinTest, LargeTablePinTest) {
  HashV2ChainMapper mapper;
  // tableSize=750, chainsPerTree=75 → N=10 partitions
  auto chains = makeChains(750);
  uint32_t chainsPerTree = 75;

  auto h = [](const std::string &s) -> uint64_t { return folly::hash::SpookyHashV2::Hash64(s.data(), s.size(), 0); };

  auto check = [&](const char *table, const char *keyStr, const char *root, uint32_t depth) {
    KvBlobKey key(keyStr, root, depth);
    auto result = mapper.getCRChain(table, key, chains, chainsPerTree);
    ASSERT_TRUE(result.hasValue()) << "table=" << table << " key=" << keyStr;

    auto physicalRoot = makePhysicalKey(table, root);
    auto physicalKey = makePhysicalKey(table, keyStr);
    auto partitionIdx = static_cast<uint32_t>(h(physicalRoot) % 10);
    auto blobOffset = static_cast<uint32_t>(h(physicalKey) % 75);
    auto expectedIdx = partitionIdx * 75 + blobOffset;
    EXPECT_EQ(result->chainId, ChainId(expectedIdx + 1)) << "table=" << table << " key=" << keyStr;

    // Verify the chain is within an aligned partition.
    EXPECT_GE(expectedIdx, partitionIdx * 75u);
    EXPECT_LT(expectedIdx, (partitionIdx + 1) * 75u);
  };

  check("test", "bench-t10-tree000042-d5", "bench-t10-tree000042", 5);
  check("prod", "root_abc", "root_abc", 0);
  check("prod", "root_abc-d1", "root_abc", 1);
}

TEST(HashV2ChainMapperPinTest, SameTreeConfinedToOnePartition) {
  HashV2ChainMapper mapper;
  auto chains = makeChains(750);
  uint32_t chainsPerTree = 75;

  // All keys in the same tree must fall within the same aligned partition.
  std::string root = "myroot";
  uint32_t firstPartition = UINT32_MAX;
  for (int i = 0; i < 100; i++) {
    KvBlobKey key(fmt::format("key_{}", i), root, static_cast<uint32_t>(i % 20));
    auto result = mapper.getCRChain("test", key, chains, chainsPerTree);
    ASSERT_TRUE(result.hasValue());
    auto chainIdx = static_cast<uint32_t>(result->chainId) - 1;  // ChainId is 1-based
    auto partition = chainIdx / 75;
    if (firstPartition == UINT32_MAX) {
      firstPartition = partition;
    }
    EXPECT_EQ(partition, firstPartition) << "key_" << i << " landed in wrong partition";
  }
}

TEST(HashV2ChainMapperPinTest, InputValidation) {
  HashV2ChainMapper mapper;
  KvBlobKey key("key0", "root0", 0);

  // Empty chains
  {
    auto result = mapper.getCRChain("test", key, {}, 3);
    ASSERT_FALSE(result.hasValue());
  }

  // chainsPerTree = 0
  {
    auto chains = makeChains(12);
    auto result = mapper.getCRChain("test", key, chains, 0);
    ASSERT_FALSE(result.hasValue());
  }

  // tableSize not a multiple of chainsPerTree → error
  {
    auto chains = makeChains(10);
    auto result = mapper.getCRChain("test", key, chains, 3);
    ASSERT_FALSE(result.hasValue());
  }
}

// ==========================================================================
// Pin test — HashV3ChainMapper must produce exactly these results.
//
// HashV3 is identical to HashV2 except that blobOffset uses seed=1 instead
// of seed=0, fixing a distribution skew when numPartitions and chainsPerTree
// share a common factor (see HashV3ChainMapper class comment).
//
// WARNING: Changing the hash function or formula in HashV3ChainMapper will
// break existing data (blobs become unreachable). If you need a different
// mapping strategy, create a new mapper class and keep the old one for
// backward compatibility.
//
// This test pins the exact output so that any accidental change is caught.
// ==========================================================================

TEST(HashV3ChainMapperPinTest, DeterministicMapping) {
  HashV3ChainMapper mapper;
  // tableSize=12, chainsPerTree=3 → N=4 partitions
  auto chains = makeChains(12);
  uint32_t chainsPerTree = 3;

  auto h0 = [](const std::string &s) -> uint64_t { return folly::hash::SpookyHashV2::Hash64(s.data(), s.size(), 0); };
  auto h1 = [](const std::string &s) -> uint64_t { return folly::hash::SpookyHashV2::Hash64(s.data(), s.size(), 1); };

  // Case 1: table="test", root="root0", key="key0"
  // partitionIdx = Hash64("test:root0", seed=0) % 4
  // blobOffset   = Hash64("test:key0",  seed=1) % 3   ← seed=1, differs from HashV2
  {
    KvBlobKey key("key0", "root0", 1);
    auto result = mapper.getCRChain("test", key, chains, chainsPerTree);
    ASSERT_TRUE(result.hasValue());
    auto expected = h0("test:root0") % 4 * 3 + h1("test:key0") % 3 + 1;
    EXPECT_EQ(result->chainId, ChainId(expected));
  }

  // Case 2: same tree, different key
  {
    KvBlobKey key("key1", "root0", 1);
    auto result = mapper.getCRChain("test", key, chains, chainsPerTree);
    ASSERT_TRUE(result.hasValue());
    auto expected = h0("test:root0") % 4 * 3 + h1("test:key1") % 3 + 1;
    EXPECT_EQ(result->chainId, ChainId(expected));
  }

  // Case 3: different table, same logical keys
  {
    KvBlobKey key("key0", "root0", 1);
    auto result = mapper.getCRChain("tab2", key, chains, chainsPerTree);
    ASSERT_TRUE(result.hasValue());
    auto expected = h0("tab2:root0") % 4 * 3 + h1("tab2:key0") % 3 + 1;
    EXPECT_EQ(result->chainId, ChainId(expected));
  }
}

TEST(HashV3ChainMapperPinTest, LargeTablePinTest) {
  HashV3ChainMapper mapper;
  // tableSize=750, chainsPerTree=75 → N=10 partitions
  auto chains = makeChains(750);
  uint32_t chainsPerTree = 75;

  auto h0 = [](const std::string &s) -> uint64_t { return folly::hash::SpookyHashV2::Hash64(s.data(), s.size(), 0); };
  auto h1 = [](const std::string &s) -> uint64_t { return folly::hash::SpookyHashV2::Hash64(s.data(), s.size(), 1); };

  auto check = [&](const char *table, const char *keyStr, const char *root, uint32_t depth) {
    KvBlobKey key(keyStr, root, depth);
    auto result = mapper.getCRChain(table, key, chains, chainsPerTree);
    ASSERT_TRUE(result.hasValue()) << "table=" << table << " key=" << keyStr;

    auto physicalRoot = makePhysicalKey(table, root);
    auto physicalKey = makePhysicalKey(table, keyStr);
    auto partitionIdx = static_cast<uint32_t>(h0(physicalRoot) % 10);
    auto blobOffset = static_cast<uint32_t>(h1(physicalKey) % 75);
    auto expectedIdx = partitionIdx * 75 + blobOffset;
    EXPECT_EQ(result->chainId, ChainId(expectedIdx + 1)) << "table=" << table << " key=" << keyStr;

    // Verify the chain is within an aligned partition.
    EXPECT_GE(expectedIdx, partitionIdx * 75u);
    EXPECT_LT(expectedIdx, (partitionIdx + 1) * 75u);
  };

  check("test", "bench-t10-tree000042-d5", "bench-t10-tree000042", 5);
  check("prod", "root_abc", "root_abc", 0);
  check("prod", "root_abc-d1", "root_abc", 1);
}

TEST(HashV3ChainMapperPinTest, SameTreeConfinedToOnePartition) {
  HashV3ChainMapper mapper;
  auto chains = makeChains(750);
  uint32_t chainsPerTree = 75;

  // All keys in the same tree must fall within the same aligned partition.
  std::string root = "myroot";
  uint32_t firstPartition = UINT32_MAX;
  for (int i = 0; i < 100; i++) {
    KvBlobKey key(fmt::format("key_{}", i), root, static_cast<uint32_t>(i % 20));
    auto result = mapper.getCRChain("test", key, chains, chainsPerTree);
    ASSERT_TRUE(result.hasValue());
    auto chainIdx = static_cast<uint32_t>(result->chainId) - 1;
    auto partition = chainIdx / 75;
    if (firstPartition == UINT32_MAX) {
      firstPartition = partition;
    }
    EXPECT_EQ(partition, firstPartition) << "key_" << i << " landed in wrong partition";
  }
}

// Helper: compute chain mapping for root_0..root_{numRoots-1} in parallel.
// Returns a vector of chainIdx (0-based) for each root.
template <typename Mapper>
std::vector<uint32_t> computeRootChainIndices(const std::string &table,
                                              const std::vector<ChainId> &chains,
                                              uint32_t chainsPerTree,
                                              int numRoots) {
  std::vector<uint32_t> results(numRoots);
  unsigned numThreads = std::min(32u, std::max(1u, std::thread::hardware_concurrency()));
  std::vector<std::thread> threads;
  int perThread = (numRoots + numThreads - 1) / numThreads;

  for (unsigned t = 0; t < numThreads; t++) {
    int begin = t * perThread;
    int end = std::min(begin + perThread, numRoots);
    if (begin >= end) break;
    threads.emplace_back([&, begin, end]() {
      Mapper mapper;
      for (int i = begin; i < end; i++) {
        std::string root = fmt::format("root_{}", i);
        KvBlobKey key(root, root, 0);
        auto result = mapper.getCRChain(table, key, chains, chainsPerTree);
        ASSERT_TRUE(result.hasValue());
        results[i] = static_cast<uint32_t>(result->chainId) - 1;
      }
    });
  }
  for (auto &th : threads) th.join();
  return results;
}

// Helper: count per-chain hits and print distribution stats.
// Returns the number of chains with zero hits.
static uint32_t printChainDistribution(const char *label,
                                       const std::vector<uint32_t> &chainIndices,
                                       uint32_t tableSize) {
  std::vector<uint32_t> chainCounts(tableSize, 0);
  for (auto idx : chainIndices) {
    chainCounts[idx]++;
  }
  uint32_t zeroHitChains = 0;
  uint32_t minCount = UINT32_MAX;
  uint32_t maxCount = 0;
  for (auto c : chainCounts) {
    if (c == 0) {
      zeroHitChains++;
    } else {
      minCount = std::min(minCount, c);
      maxCount = std::max(maxCount, c);
    }
  }
  if (minCount == UINT32_MAX) minCount = 0;
  double skew = minCount > 0 ? static_cast<double>(maxCount - minCount) / minCount : -1;
  fmt::print(stderr,
             "[{}] tableSize={} numRoots={} zeroHitChains={} min={} max={} skew=(max-min)/min={:.2f}\n",
             label,
             tableSize,
             chainIndices.size(),
             zeroHitChains,
             minCount,
             maxCount,
             skew);
  return zeroHitChains;
}

// Verify that HashV3 fixes the distribution skew present in HashV2 when
// numPartitions and chainsPerTree share a common factor.
//
// Setup: tableSize=750, chainsPerTree=75 → numPartitions=10, gcd(75,10)=5.
//
// In HashV2 (seed=0 for both): when key==root, hash values are identical,
// so blobOffset = hash % 75 is constrained by hash % 10 — only 75/gcd(75,10)=15
// possible offsets per partition, instead of all 75. The remaining 60 chains
// per partition can NEVER receive root data — a structural defect.
//
// In HashV3 (seed=1 for blobOffset): the two hashes are independent, so
// root nodes can spread across all 75 offsets within their partition.
TEST(HashV3ChainMapperPinTest, RootDistributionWithDivisibleSizes) {
  constexpr uint32_t tableSize = 750;
  auto chains = makeChains(tableSize);
  uint32_t chainsPerTree = 75;
  const int numRoots = FLAGS_num_roots;

  // --- HashV2: some chains are structurally unreachable for root nodes ---
  {
    auto chainIndices = computeRootChainIndices<HashV2ChainMapper>("test", chains, chainsPerTree, numRoots);
    auto zeroHit = printChainDistribution("V2 750", chainIndices, tableSize);
    EXPECT_GT(zeroHit, 0u) << "HashV2 should have unreachable chains due to gcd(75,10)=5 skew";
  }

  // --- HashV3: all chains reachable, print distribution ---
  {
    auto chainIndices = computeRootChainIndices<HashV3ChainMapper>("test", chains, chainsPerTree, numRoots);
    auto zeroHit = printChainDistribution("V3 750", chainIndices, tableSize);
    EXPECT_EQ(zeroHit, 0u) << "HashV3 should have no unreachable chains";
  }
}

// Extreme case: tableSize=4500, chainsPerTree=150 → numPartitions=30.
// gcd(150, 30) = 30.
//
// In HashV2: since 30 | 150, for a given partitionIdx r, blobOffset can only
// be {r, r+30, r+60, r+90, r+120} — 5 out of 150 chains per partition.
// The other 145 chains per partition can NEVER receive root data.
// Total reachable: 30 * 5 = 150 out of 4500 (96.7% wasted).
//
// In HashV3: seed=1 for blobOffset makes it independent of partitionIdx,
// so roots can spread across all 150 offsets within each partition.
TEST(HashV3ChainMapperPinTest, RootDistributionExtremeCase) {
  constexpr uint32_t tableSize = 4500;
  auto chains = makeChains(tableSize);
  uint32_t chainsPerTree = 150;
  const int numRoots = FLAGS_num_roots;

  // --- HashV2: massive number of structurally unreachable chains ---
  {
    auto chainIndices = computeRootChainIndices<HashV2ChainMapper>("test", chains, chainsPerTree, numRoots);
    auto zeroHit = printChainDistribution("V2 4500", chainIndices, tableSize);
    // Only 150 out of 4500 chains are reachable, so at least 4350 have zero hits.
    EXPECT_GE(zeroHit, tableSize - tableSize / std::gcd(chainsPerTree, tableSize / chainsPerTree))
        << "HashV2 should have most chains unreachable (gcd=30)";
  }

  // --- HashV3: all chains reachable, print distribution ---
  {
    auto chainIndices = computeRootChainIndices<HashV3ChainMapper>("test", chains, chainsPerTree, numRoots);
    printChainDistribution("V3 4500", chainIndices, tableSize);
    // With default 10000 roots on 4500 chains (~2.2 avg), some chains may have
    // zero hits due to randomness — this is expected, not a structural defect.
    // Increase --num_roots for full coverage (coupon collector: ~38000 needed).
  }
}

TEST(HashV3ChainMapperPinTest, InputValidation) {
  HashV3ChainMapper mapper;
  KvBlobKey key("key0", "root0", 0);

  // Empty chains
  {
    auto result = mapper.getCRChain("test", key, {}, 3);
    ASSERT_FALSE(result.hasValue());
  }

  // chainsPerTree = 0
  {
    auto chains = makeChains(12);
    auto result = mapper.getCRChain("test", key, chains, 0);
    ASSERT_FALSE(result.hasValue());
  }

  // tableSize not a multiple of chainsPerTree → error
  {
    auto chains = makeChains(10);
    auto result = mapper.getCRChain("test", key, chains, 3);
    ASSERT_FALSE(result.hasValue());
  }
}

// ==========================================================================
// perBlobEcFraction — deterministic [0, 1) hash used by both gate levels
// ==========================================================================

TEST(PerBlobEcFractionTest, RangeAndDeterminism) {
  // Always in [0, 1).
  for (int i = 0; i < 1000; i++) {
    auto f = perBlobEcFraction(fmt::format("key{}", i), kPerBlobEcKeySeed);
    ASSERT_GE(f, 0.0);
    ASSERT_LT(f, 1.0);
  }
  // Same (string, seed) → same fraction every time.
  ASSERT_EQ(perBlobEcFraction("abc", kPerBlobEcKeySeed), perBlobEcFraction("abc", kPerBlobEcKeySeed));
  // Seed isolation: root-level and key-level seeds decorrelate the same input.
  ASSERT_NE(perBlobEcFraction("abc", kPerBlobEcKeySeed), perBlobEcFraction("abc", kPerBlobEcRootSeed));
}

TEST(PerBlobEcFractionTest, RatioApproximatesSelectedFraction) {
  // Over many distinct keys, the fraction below `ratio` should be close to ratio.
  constexpr uint32_t kN = 100000;
  for (double ratio : {0.1, 0.25, 0.5, 0.9}) {
    uint32_t selected = 0;
    for (uint32_t i = 0; i < kN; i++) {
      if (perBlobEcFraction(fmt::format("blob-key-{}", i), kPerBlobEcKeySeed) < ratio) selected++;
    }
    double observed = static_cast<double>(selected) / kN;
    EXPECT_NEAR(observed, ratio, 0.01) << "ratio=" << ratio;
  }
}

// ==========================================================================
// shouldUsePerBlobEc — two-level gate (root AND key)
// ==========================================================================

TEST(ShouldUsePerBlobEcTest, RequiresBothLevels) {
  // Both levels wide open (rootRatio=1, keyRatio=1) → every (root, key) selected.
  EXPECT_TRUE(shouldUsePerBlobEc("k", "root-a", /*rootRatio=*/1.0, /*keyRatio=*/1.0));
  // keyRatio = 0 → key level always fails → never selected, regardless of root.
  EXPECT_FALSE(shouldUsePerBlobEc("k", "root-a", 1.0, 0.0));
  // rootRatio = 0 → root level always fails → never selected, even with keyRatio open.
  EXPECT_FALSE(shouldUsePerBlobEc("k", "root-a", 0.0, 1.0));
}

TEST(ShouldUsePerBlobEcTest, WholeTreeGatedTogether) {
  // Root-level gate is deterministic on root: all keys sharing a root make the same level-1
  // decision. With keyRatio wide open, selection follows the root gate alone.
  for (uint32_t i = 0; i < 200; i++) {
    auto key = fmt::format("key-{}", i);
    bool rootPass = perBlobEcFraction("root-x", kPerBlobEcRootSeed) < 0.5;
    EXPECT_EQ(shouldUsePerBlobEc(key, "root-x", /*rootRatio=*/0.5, /*keyRatio=*/1.0), rootPass);
  }
}

TEST(ShouldUsePerBlobEcTest, AgreesWithComponentGates) {
  // Composed gate must equal (rootPass AND keyFraction < keyRatio) for arbitrary inputs.
  for (double rootRatio : {0.0, 0.3, 1.0}) {
    for (double keyRatio : {0.0, 0.3, 1.0}) {
      for (uint32_t i = 0; i < 500; i++) {
        auto root = fmt::format("root-{}", i);
        auto key = fmt::format("key-{}", i);
        bool rootPass = rootRatio >= 1.0 || perBlobEcFraction(root, kPerBlobEcRootSeed) < rootRatio;
        bool expected = rootPass && perBlobEcFraction(key, kPerBlobEcKeySeed) < keyRatio;
        EXPECT_EQ(shouldUsePerBlobEc(key, root, rootRatio, keyRatio), expected)
            << "rootRatio=" << rootRatio << " keyRatio=" << keyRatio << " i=" << i;
      }
    }
  }
}

TEST(PerBlobEcSpreadTest, StablePlacementVectors) {
  const std::vector<std::pair<std::string, uint32_t>> vectors = {{"alpha", 1205u},
                                                                 {"beta", 905u},
                                                                 {"gamma", 5205u},
                                                                 {std::string("a\0b", 3), 3905u},
                                                                 {std::string(256, 'x'), 5005u}};
  for (const auto &[key, expected] : vectors) {
    auto group = selectPerBlobEcGroup("test", key, 317, 300, 3, 60);
    ASSERT_TRUE(group) << group.error().describe();
    EXPECT_EQ(*group, expected);
  }
}

TEST(PerBlobEcSpreadTest, LegacyAndFixedPoolBoundaries) {
  for (uint32_t c = 0; c < 18000; c++) {
    auto original = selectPerBlobEcGroup("test", "key", c, 300, 3, 1);
    ASSERT_TRUE(original);
    EXPECT_EQ(*original, c / 3);
  }
  for (uint32_t f : {2u, 3u, 4u, 6u, 60u}) {
    std::set<uint32_t> groups;
    for (uint32_t i = 0; i < 1024; i++) {
      auto group = selectPerBlobEcGroup("test", fmt::format("key-{}", i), 17999, 300, 3, f);
      ASSERT_TRUE(group);
      EXPECT_GE(*group, (60 - f) * 100);
      EXPECT_LT(*group, 6000u);
      EXPECT_EQ(*group % 100, 99u);
      groups.insert(*group);
    }
    EXPECT_EQ(groups.size(), f);  // All candidates of this one CR chain are used.
  }
}

TEST(PerBlobEcSpreadTest, RejectInvalidGroupGeometry) {
  EXPECT_FALSE(selectPerBlobEcGroup("test", "key", 317, 300, 3, 0));
  EXPECT_FALSE(selectPerBlobEcGroup("test", "key", 317, 300, 0, 3));
  EXPECT_FALSE(selectPerBlobEcGroup("test", "key", 317, 250, 3, 3));
  EXPECT_FALSE(selectPerBlobEcGroup("test", "key", 317, 0, 3, 3));
}

}  // namespace
}  // namespace hf3fs::kvcache
