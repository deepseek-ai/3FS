#include <fmt/format.h>
#include <gtest/gtest.h>
#include <memory>
#include <string>
#include <vector>

#include "client/blob_kv/BlobKVTypes.h"
#include "client/blob_kv/ChainMapper.h"
#include "client/blob_kv/ChunkStore.h"
#include "common/serde/Serde.h"
#include "fbs/mgmtd/MgmtdTypes.h"
#include "fbs/mgmtd/RoutingInfo.h"

namespace hf3fs::blob_kv {
namespace {

const Uuid kTestTable = Uuid::from(1, 0);
const Uuid kProdTable = Uuid::from(2, 0);

/// Helper: build a blobId from a counter for deterministic testing.
ChunkId makeBlobIdFromCounter(const Uuid &table, int i) {
  auto uuid = Uuid{};
  auto s = fmt::format("{:016d}", i);
  std::memcpy(uuid.data, s.data(), 16);
  return makeBlobId(table, uuid);
}

/// Build a RoutingInfo with the specified chain tables populated.
/// Each chain table gets chains with IDs starting from `baseChainId`.
flat::RoutingInfo buildRoutingInfo(
    std::vector<std::tuple<flat::ChainTableId, flat::ChainTableVersion, size_t /*numChains*/>> tables,
    uint32_t baseChainId = 100) {
  flat::RoutingInfo ri;
  uint32_t nextId = baseChainId;
  for (auto &[tableId, tableVer, numChains] : tables) {
    flat::ChainTable ct;
    ct.chainTableId = tableId;
    ct.chainTableVersion = tableVer;
    for (size_t c = 0; c < numChains; c++) {
      ct.chains.push_back(flat::ChainId(nextId++));
    }
    ri.chainTables[tableId][tableVer] = std::move(ct);
  }
  return ri;
}

/// Replicate batchResolveChainIds logic for testing (same algorithm as Client::batchResolveChainIds).
/// This allows L1 testing without constructing a full Client.
std::vector<Result<flat::ChainId>> resolveChainIds(const flat::RoutingInfo &ri,
                                                   const ChainMapper &mapper,
                                                   const Uuid &table,
                                                   std::span<const ChunkId> dataChunkIds,
                                                   std::span<const flat::ChainTableId> tableIds,
                                                   std::span<const flat::ChainTableVersion> tableVersions) {
  size_t n = dataChunkIds.size();
  std::vector<Result<flat::ChainId>> out(n, makeError(StatusCode::kNotImplemented, ""));

  struct ChainTableKey {
    flat::ChainTableId tableId;
    flat::ChainTableVersion tableVer;
    bool operator==(const ChainTableKey &o) const = default;
  };
  struct Group {
    ChainTableKey key;
    const std::vector<flat::ChainId> *chains;
    std::vector<size_t> indices;
  };
  std::vector<Group> groups;

  for (size_t i = 0; i < n; i++) {
    ChainTableKey ctKey{tableIds[i], tableVersions[i]};
    Group *grp = nullptr;
    for (auto &g : groups) {
      if (g.key == ctKey) {
        grp = &g;
        break;
      }
    }
    if (!grp) {
      auto *chainTable = ri.getChainTable(ctKey.tableId, ctKey.tableVer);
      if (!chainTable || chainTable->chains.empty()) {
        out[i] = makeError(StatusCode::kInvalidArg,
                           fmt::format("chain table not found: id={} ver={}", ctKey.tableId, ctKey.tableVer));
        continue;
      }
      groups.push_back(Group{ctKey, &chainTable->chains, {}});
      grp = &groups.back();
    }
    grp->indices.push_back(i);
  }

  for (auto &grp : groups) {
    std::vector<ChunkId> groupChunkIds;
    groupChunkIds.reserve(grp.indices.size());
    for (auto idx : grp.indices) {
      groupChunkIds.push_back(dataChunkIds[idx]);
    }
    std::vector<size_t> hashIndices(grp.indices.size());
    mapper.mapToIndices(table, groupChunkIds, grp.chains->size(), hashIndices);
    for (size_t j = 0; j < grp.indices.size(); j++) {
      out[grp.indices[j]] = (*grp.chains)[hashIndices[j]];
    }
  }

  return out;
}

// ==========================================================================
// T1: RoutingInfo::getChainTable — basic lookup semantics
// ==========================================================================

TEST(BlobKvChainResolution, LookupChainTable_ExactVersion) {
  auto ri = buildRoutingInfo({{flat::ChainTableId{2}, flat::ChainTableVersion{1}, 4}});
  auto *ct = ri.getChainTable(flat::ChainTableId{2}, flat::ChainTableVersion{1});
  ASSERT_NE(ct, nullptr);
  EXPECT_EQ(ct->chains.size(), 4u);
  EXPECT_EQ(ct->chainTableId, flat::ChainTableId{2});
  EXPECT_EQ(ct->chainTableVersion, flat::ChainTableVersion{1});
}

TEST(BlobKvChainResolution, LookupChainTable_VersionZeroMeansLatest) {
  // version=0 returns the latest (highest) version
  auto ri = buildRoutingInfo({
      {flat::ChainTableId{2}, flat::ChainTableVersion{1}, 2},
      {flat::ChainTableId{2}, flat::ChainTableVersion{3}, 6},
  });
  auto *ct = ri.getChainTable(flat::ChainTableId{2}, flat::ChainTableVersion{0});
  ASSERT_NE(ct, nullptr);
  EXPECT_EQ(ct->chainTableVersion, flat::ChainTableVersion{3});
  EXPECT_EQ(ct->chains.size(), 6u);
}

TEST(BlobKvChainResolution, LookupChainTable_NotFound) {
  auto ri = buildRoutingInfo({{flat::ChainTableId{2}, flat::ChainTableVersion{1}, 4}});
  // Wrong table ID
  EXPECT_EQ(ri.getChainTable(flat::ChainTableId{99}, flat::ChainTableVersion{1}), nullptr);
  // Wrong version
  EXPECT_EQ(ri.getChainTable(flat::ChainTableId{2}, flat::ChainTableVersion{5}), nullptr);
}

TEST(BlobKvChainResolution, HistoricalLookupRequiresExplicitNonemptyVersion) {
  const flat::ChainTableId table{2};
  const flat::ChainTableVersion version{1};
  auto routing = buildRoutingInfo({{table, version, 4}, {table, flat::ChainTableVersion{2}, 0}});
  EXPECT_EQ(ChunkStore::findHistoricalChainTable(&routing, table, version), routing.getChainTable(table, version));
  for (uint32_t invalidVersion : {0u, 2u, 99u}) {
    EXPECT_EQ(ChunkStore::findHistoricalChainTable(&routing, table, flat::ChainTableVersion{invalidVersion}), nullptr);
  }
  EXPECT_EQ(ChunkStore::findHistoricalChainTable(&routing, flat::ChainTableId{99}, version), nullptr);
  EXPECT_EQ(ChunkStore::findHistoricalChainTable(nullptr, table, version), nullptr);
}

// ==========================================================================
// T2: Basic chain resolution — single version, all reads route correctly
// ==========================================================================

TEST(BlobKvChainResolution, SingleVersion_AllResolve) {
  constexpr size_t kNumChains = 4;
  auto ri = buildRoutingInfo({{flat::ChainTableId{2}, flat::ChainTableVersion{1}, kNumChains}}, /*baseChainId=*/100);
  HashV1ChainMapper mapper;

  constexpr size_t kNumReads = 20;
  std::vector<ChunkId> chunkIds;
  std::vector<flat::ChainTableId> tableIds;
  std::vector<flat::ChainTableVersion> tableVersions;
  for (size_t i = 0; i < kNumReads; i++) {
    chunkIds.push_back(makeBlobIdFromCounter(kTestTable, static_cast<int>(i)));
    tableIds.push_back(flat::ChainTableId{2});
    tableVersions.push_back(flat::ChainTableVersion{1});
  }

  auto results = resolveChainIds(ri, mapper, kTestTable, chunkIds, tableIds, tableVersions);
  ASSERT_EQ(results.size(), kNumReads);

  auto *ct = ri.getChainTable(flat::ChainTableId{2}, flat::ChainTableVersion{1});
  for (size_t i = 0; i < kNumReads; i++) {
    ASSERT_TRUE(results[i].hasValue()) << "read " << i << " failed: " << results[i].error().describe();
    // Verify: resolved chain == mapper hash into chain table
    auto expectedIdx = mapper.mapToIndex(kTestTable, chunkIds[i], kNumChains);
    EXPECT_EQ(*results[i], ct->chains[expectedIdx]) << "mismatch at read " << i;
  }
}

// ==========================================================================
// T3: Multi-version grouping — keys from two versions route to their own chains
// ==========================================================================

TEST(BlobKvChainResolution, MultiVersion_GroupRouting) {
  // Version 1: 2 chains (IDs 100, 101)
  // Version 2: 4 chains (IDs 102, 103, 104, 105)
  auto ri = buildRoutingInfo(
      {
          {flat::ChainTableId{2}, flat::ChainTableVersion{1}, 2},
          {flat::ChainTableId{2}, flat::ChainTableVersion{2}, 4},
      },
      /*baseChainId=*/100);
  HashV1ChainMapper mapper;

  // Interleave keys from version 1 and version 2
  std::vector<ChunkId> chunkIds;
  std::vector<flat::ChainTableId> tableIds;
  std::vector<flat::ChainTableVersion> tableVersions;

  for (int i = 0; i < 10; i++) {
    chunkIds.push_back(makeBlobIdFromCounter(kTestTable, i));
    tableIds.push_back(flat::ChainTableId{2});
    tableVersions.push_back(flat::ChainTableVersion{(i % 2 == 0) ? 1u : 2u});
  }

  auto results = resolveChainIds(ri, mapper, kTestTable, chunkIds, tableIds, tableVersions);
  ASSERT_EQ(results.size(), 10u);

  auto *ctV1 = ri.getChainTable(flat::ChainTableId{2}, flat::ChainTableVersion{1});
  auto *ctV2 = ri.getChainTable(flat::ChainTableId{2}, flat::ChainTableVersion{2});

  for (int i = 0; i < 10; i++) {
    ASSERT_TRUE(results[i].hasValue()) << "read " << i << " failed";
    if (i % 2 == 0) {
      // Version 1: route within chains 100,101
      auto idx = mapper.mapToIndex(kTestTable, chunkIds[i], ctV1->chains.size());
      EXPECT_EQ(*results[i], ctV1->chains[idx]);
      // Sanity: chain ID should be in [100, 101]
      EXPECT_GE(uint32_t(*results[i]), 100u);
      EXPECT_LE(uint32_t(*results[i]), 101u);
    } else {
      // Version 2: route within chains 102,103,104,105
      auto idx = mapper.mapToIndex(kTestTable, chunkIds[i], ctV2->chains.size());
      EXPECT_EQ(*results[i], ctV2->chains[idx]);
      EXPECT_GE(uint32_t(*results[i]), 102u);
      EXPECT_LE(uint32_t(*results[i]), 105u);
    }
  }
}

// ==========================================================================
// T4: Online expansion scenario — old keys still route to old chain set
// ==========================================================================

TEST(BlobKvChainResolution, ExpansionScenario_OldKeysUnaffected) {
  // Before expansion: version 1 with 2 chains
  // After expansion:  version 2 with 8 chains (superset of targets)
  auto ri = buildRoutingInfo(
      {
          {flat::ChainTableId{2}, flat::ChainTableVersion{1}, 2},
          {flat::ChainTableId{2}, flat::ChainTableVersion{2}, 8},
      },
      /*baseChainId=*/200);
  HashV1ChainMapper mapper;

  // Simulate: 100 keys written with version 1 (before expansion)
  std::vector<ChunkId> chunkIds;
  std::vector<flat::ChainTableId> tableIds;
  std::vector<flat::ChainTableVersion> tableVersions;
  for (int i = 0; i < 100; i++) {
    chunkIds.push_back(makeBlobIdFromCounter(kProdTable, i));
    tableIds.push_back(flat::ChainTableId{2});
    tableVersions.push_back(flat::ChainTableVersion{1});  // stored at write time
  }

  auto results = resolveChainIds(ri, mapper, kProdTable, chunkIds, tableIds, tableVersions);
  auto *ctV1 = ri.getChainTable(flat::ChainTableId{2}, flat::ChainTableVersion{1});

  for (int i = 0; i < 100; i++) {
    ASSERT_TRUE(results[i].hasValue()) << "key " << i << " failed";
    // All old keys route to version 1's 2 chains (200, 201), NOT version 2's 8 chains
    auto idx = mapper.mapToIndex(kProdTable, chunkIds[i], ctV1->chains.size());
    EXPECT_EQ(*results[i], ctV1->chains[idx]);
    EXPECT_GE(uint32_t(*results[i]), 200u);
    EXPECT_LE(uint32_t(*results[i]), 201u);
  }
}

// ==========================================================================
// T5: Missing version — partial failure, other reads still succeed
// ==========================================================================

TEST(BlobKvChainResolution, MissingVersion_PartialFailure) {
  // Only version 1 exists
  auto ri = buildRoutingInfo({{flat::ChainTableId{2}, flat::ChainTableVersion{1}, 4}}, /*baseChainId=*/300);
  HashV1ChainMapper mapper;

  std::vector<ChunkId> chunkIds;
  std::vector<flat::ChainTableId> tableIds;
  std::vector<flat::ChainTableVersion> tableVersions;

  // Read 0: valid version 1
  chunkIds.push_back(makeBlobIdFromCounter(kTestTable, 0));
  tableIds.push_back(flat::ChainTableId{2});
  tableVersions.push_back(flat::ChainTableVersion{1});

  // Read 1: references pruned version 99 → should fail
  chunkIds.push_back(makeBlobIdFromCounter(kTestTable, 1));
  tableIds.push_back(flat::ChainTableId{2});
  tableVersions.push_back(flat::ChainTableVersion{99});

  // Read 2: valid version 1
  chunkIds.push_back(makeBlobIdFromCounter(kTestTable, 2));
  tableIds.push_back(flat::ChainTableId{2});
  tableVersions.push_back(flat::ChainTableVersion{1});

  // Read 3: wrong table ID → should fail
  chunkIds.push_back(makeBlobIdFromCounter(kTestTable, 3));
  tableIds.push_back(flat::ChainTableId{77});
  tableVersions.push_back(flat::ChainTableVersion{1});

  auto results = resolveChainIds(ri, mapper, kTestTable, chunkIds, tableIds, tableVersions);
  ASSERT_EQ(results.size(), 4u);

  // Read 0: success
  EXPECT_TRUE(results[0].hasValue()) << results[0].error().describe();
  // Read 1: error (pruned version)
  EXPECT_TRUE(results[1].hasError());
  // Read 2: success
  EXPECT_TRUE(results[2].hasValue()) << results[2].error().describe();
  // Read 3: error (wrong table ID)
  EXPECT_TRUE(results[3].hasError());
}

// ==========================================================================
// T6: KeyRecord serde — chunkChainTableId/Version round-trip correctly
// ==========================================================================

TEST(BlobKvChainResolution, KeyRecord_ChainMetadataRoundTrip) {
  KeyRecord record;
  record.chunkChainTableId = Varint32(2);
  record.chunkChainTableVersion = Varint32(7);
  record.crc32 = 0xDEADBEEF;
  record.locations.push_back(
      Location{.chunkUuid = std::string(16, '\x01'), .offset = Varint64(0), .size = Varint64(4096)});

  // Serialize
  auto serialized = serde::serialize(record);

  // Deserialize
  KeyRecord deserialized;
  auto res = serde::deserialize(deserialized, serialized);
  ASSERT_TRUE(res.hasValue()) << res.error().describe();

  EXPECT_EQ(uint32_t(deserialized.chunkChainTableId), 2u);
  EXPECT_EQ(uint32_t(deserialized.chunkChainTableVersion), 7u);
  EXPECT_EQ(deserialized.crc32, 0xDEADBEEF);
  EXPECT_EQ(deserialized.locations.size(), 1u);
  EXPECT_EQ(deserialized.locations[0].size, 4096u);
}

TEST(BlobKvChainResolution, KeyRecord_ZeroTableIdMeansLegacy) {
  // Legacy records written before per-key routing have tableId=0, version=0
  KeyRecord record;
  record.crc32 = 0x12345678;
  record.locations.push_back(
      Location{.chunkUuid = std::string(16, '\x02'), .offset = Varint64(128), .size = Varint64(512)});
  // Default: chunkChainTableId=0, chunkChainTableVersion=0

  auto serialized = serde::serialize(record);
  KeyRecord deserialized;
  auto res = serde::deserialize(deserialized, serialized);
  ASSERT_TRUE(res.hasValue());

  EXPECT_EQ(uint32_t(deserialized.chunkChainTableId), 0u);
  EXPECT_EQ(uint32_t(deserialized.chunkChainTableVersion), 0u);
}

// ==========================================================================
// T7: Empty input — zero reads produces zero results
// ==========================================================================

TEST(BlobKvChainResolution, EmptyInput) {
  auto ri = buildRoutingInfo({{flat::ChainTableId{2}, flat::ChainTableVersion{1}, 4}});
  HashV1ChainMapper mapper;

  std::vector<ChunkId> empty;
  std::vector<flat::ChainTableId> emptyIds;
  std::vector<flat::ChainTableVersion> emptyVers;
  auto results = resolveChainIds(ri, mapper, kTestTable, empty, emptyIds, emptyVers);
  EXPECT_TRUE(results.empty());
}

// ==========================================================================
// T8: Deterministic — same inputs always produce same outputs
// ==========================================================================

TEST(BlobKvChainResolution, Deterministic) {
  auto ri = buildRoutingInfo({{flat::ChainTableId{2}, flat::ChainTableVersion{1}, 10}});
  HashV1ChainMapper mapper;

  std::vector<ChunkId> chunkIds;
  std::vector<flat::ChainTableId> tableIds;
  std::vector<flat::ChainTableVersion> tableVersions;
  for (int i = 0; i < 50; i++) {
    chunkIds.push_back(makeBlobIdFromCounter(kTestTable, i));
    tableIds.push_back(flat::ChainTableId{2});
    tableVersions.push_back(flat::ChainTableVersion{1});
  }

  auto r1 = resolveChainIds(ri, mapper, kTestTable, chunkIds, tableIds, tableVersions);
  auto r2 = resolveChainIds(ri, mapper, kTestTable, chunkIds, tableIds, tableVersions);
  ASSERT_EQ(r1.size(), r2.size());
  for (size_t i = 0; i < r1.size(); i++) {
    ASSERT_TRUE(r1[i].hasValue());
    ASSERT_TRUE(r2[i].hasValue());
    EXPECT_EQ(*r1[i], *r2[i]) << "non-deterministic at index " << i;
  }
}

}  // namespace
}  // namespace hf3fs::blob_kv
