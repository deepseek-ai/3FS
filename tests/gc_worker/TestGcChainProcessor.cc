#include <array>
#include <ctime>
#include <gtest/gtest.h>
#include <limits>
#include <numeric>
#define OPENSSL_SUPPRESS_DEPRECATED
#include <openssl/md5.h>

#include "analytics/SerdeObjectWriter.h"
#include "client/kvcache/KvCacheBlobMeta.h"
#include "client/kvcache/KvCacheKey.h"
#include "common/utils/UtcTime.h"
#include "fbs/gc_worker/SerdeService.h"
#include "fbs/storage/Common.h"
#include "gc_worker/service/GcChainProcessor.h"
#include "gc_worker/service/GcRules.h"
#include "gc_worker/service/GcWorkerConfig.h"
#include "gc_worker/service/GcWorkerTypes.h"

namespace hf3fs::gc_worker::server {
namespace {

using gc_worker::GcChainState;
using gc_worker::GcChainSummary;
using gc_worker::GetDiskStatusReq;

// ===========================================================================
// BlobEntry tests — verify the new KvCache-oriented structure
// ===========================================================================

TEST(GcChainProcessor, BlobEntryFromKvCacheListBlobs) {
  // Simulate what listBlobsFromHead does: create a BlobEntry from KvBlobInfo
  // returned by KvCacheClient::listBlobs().
  // BlobEntry only retains lightweight fields (etag, storageType, accessTimestamp)
  // instead of the full KvCacheBlobMeta.
  kvcache::KvCacheBlobMeta meta;
  meta.length = 65536;
  meta.etag = storage::ETag("meta-etag-abc");
  meta.storageType = kvcache::StorageType::CR;
  meta.accessTimestamp = storage::AccessTimestamp(42);

  auto createTime = UtcTime::fromSeconds(1);
  meta.createTime = createTime;

  BlobEntry entry;
  entry.table = "test_table";
  entry.physicalTable = "physical_test_table";
  entry.blobKey = kvcache::KvBlobKey("key1", "root1", 1);
  entry.size = meta.length;
  entry.etag = meta.etag;
  entry.storageType = meta.storageType;
  entry.accessTimestamp = meta.accessTimestamp;
  entry.evictAge = 100;

  EXPECT_EQ(entry.table, "test_table");
  EXPECT_EQ(entry.physicalTable, "physical_test_table");
  EXPECT_EQ(entry.blobKey.key, "key1");
  EXPECT_EQ(entry.blobKey.root, "root1");
  EXPECT_EQ(entry.blobKey.depth, 1u);
  EXPECT_EQ(entry.size, 65536u);
  EXPECT_EQ(entry.evictAge, 100);
  EXPECT_EQ(entry.etag, storage::ETag("meta-etag-abc"));
  EXPECT_EQ(entry.storageType, kvcache::StorageType::CR);
}

TEST(GcChainProcessor, BlobEntryDefaultValues) {
  BlobEntry entry;
  EXPECT_TRUE(entry.table.empty());
  EXPECT_TRUE(entry.physicalTable.empty());
  EXPECT_TRUE(entry.blobKey.key.empty());
  EXPECT_EQ(entry.size, 0u);
  EXPECT_EQ(entry.evictAge, 0);
}

TEST(GcChainProcessor, BlobEntrySortByEvictAge) {
  // Verify that BlobEntry can be sorted by evictAge for LRU ordering.
  std::vector<BlobEntry> entries;

  BlobEntry e1;
  e1.blobKey = kvcache::KvBlobKey("key1", "root", 0);
  e1.evictAge = 100;  // oldest
  e1.size = 100;
  entries.push_back(std::move(e1));

  BlobEntry e2;
  e2.blobKey = kvcache::KvBlobKey("key2", "root", 0);
  e2.evictAge = 300;  // most aged
  e2.size = 200;
  entries.push_back(std::move(e2));

  BlobEntry e3;
  e3.blobKey = kvcache::KvBlobKey("key3", "root", 0);
  e3.evictAge = 200;
  e3.size = 300;
  entries.push_back(std::move(e3));

  // Sort ascending by evictAge (youngest first).
  std::sort(entries.begin(), entries.end(), [](const BlobEntry &a, const BlobEntry &b) {
    return a.evictAge < b.evictAge;
  });

  // After sort: key1 (100s) < key3 (200s) < key2 (300s)
  EXPECT_EQ(entries[0].blobKey.key, "key1");
  EXPECT_EQ(entries[1].blobKey.key, "key3");
  EXPECT_EQ(entries[2].blobKey.key, "key2");
}

TEST(GcChainProcessor, BlobEntryToKvBlobInfoForConditionalRemove) {
  // Verify that BlobEntry carries enough data to construct KvBlobInfo
  // for conditional remove.  BlobEntry only stores etag and storageType;
  // flushEvictBatch rebuilds a minimal KvCacheBlobMeta from those fields.
  BlobEntry entry;
  entry.table = "t1";
  entry.blobKey = kvcache::KvBlobKey("blob-to-remove", "blob-to-remove", 0);
  entry.etag = storage::ETag("remove-etag");
  entry.storageType = kvcache::StorageType::CR;
  entry.size = 1024;

  // This is what flushEvictBatch does: rebuild a minimal meta.
  kvcache::KvCacheBlobMeta meta;
  meta.etag = entry.etag;
  meta.storageType = entry.storageType;
  meta.accessTimestamp = storage::AccessTimestamp(99);  // scanAccessTimestamp_

  kvcache::KvBlobInfo target{entry.blobKey, std::move(meta)};
  EXPECT_EQ(target.key.key, "blob-to-remove");
  EXPECT_EQ(target.meta.etag, storage::ETag("remove-etag"));
  EXPECT_EQ(target.meta.storageType, kvcache::StorageType::CR);
  EXPECT_EQ(target.meta.accessTimestamp.raw(), 99u);
}

// ===========================================================================
// EvictResult tests
// ===========================================================================

TEST(GcChainProcessor, EvictResultDefaults) {
  EvictResult r;
  EXPECT_EQ(r.evictedBlobs, 0u);
  EXPECT_EQ(r.evictedSize, 0u);
  EXPECT_EQ(r.skippedBlobs, 0u);
}

// ===========================================================================
// GcRuleConfig tests
// ===========================================================================

TEST(GcChainProcessor, GcRuleConfigDefaults) {
  GcRuleConfig rule;
  EXPECT_TRUE(rule.tables().empty());
  EXPECT_DOUBLE_EQ(rule.capacity_ratio(), 1.0);
}

TEST(GcChainProcessor, GcRuleConfigSetFields) {
  GcRuleConfig rule;
  rule.set_tables({"tableA", "tableB"});
  rule.set_capacity_ratio(0.3);

  ASSERT_EQ(rule.tables().size(), 2u);
  EXPECT_EQ(rule.tables()[0], "tableA");
  EXPECT_EQ(rule.tables()[1], "tableB");
  EXPECT_DOUBLE_EQ(rule.capacity_ratio(), 0.3);
}

TEST(GcChainProcessor, GcRulesSortByCapacityRatio) {
  // Rules should be sorted by capacity_ratio ascending (tightest first).
  std::vector<GcRuleConfig> rules;

  GcRuleConfig r1;
  r1.set_tables({"A", "B", "C"});
  r1.set_capacity_ratio(1.0);
  rules.push_back(std::move(r1));

  GcRuleConfig r2;
  r2.set_tables({"A"});
  r2.set_capacity_ratio(0.2);
  rules.push_back(std::move(r2));

  GcRuleConfig r3;
  r3.set_tables({"B"});
  r3.set_capacity_ratio(0.3);
  rules.push_back(std::move(r3));

  std::sort(rules.begin(), rules.end(), [](const GcRuleConfig &a, const GcRuleConfig &b) {
    return a.capacity_ratio() < b.capacity_ratio();
  });

  EXPECT_DOUBLE_EQ(rules[0].capacity_ratio(), 0.2);
  EXPECT_DOUBLE_EQ(rules[1].capacity_ratio(), 0.3);
  EXPECT_DOUBLE_EQ(rules[2].capacity_ratio(), 1.0);
}

TEST(GcChainProcessor, GcRulesEvaluationOrder) {
  // Simulate rule evaluation: a single-table rule (A <= 20%) should
  // trigger before a joint rule (A+B+C <= 100%) when table A exceeds 20%.
  uint64_t capacityLimit = 10000;
  double highRatio = 0.9;

  robin_hood::unordered_map<std::string, uint64_t> tableSizeMap;
  tableSizeMap["A"] = 2500;  // 25% — exceeds A's 20% rule
  tableSizeMap["B"] = 1000;  // 10%
  tableSizeMap["C"] = 500;   //  5%
  // Total = 4000 = 40% — does not exceed 100% joint rule

  GcRuleConfig ruleA;
  ruleA.set_tables({"A"});
  ruleA.set_capacity_ratio(0.2);  // limit = 2000, high watermark = 1800

  GcRuleConfig ruleAll;
  ruleAll.set_tables({"A", "B", "C"});
  ruleAll.set_capacity_ratio(1.0);  // limit = 10000, high watermark = 9000

  // Rule A: usage(A) = 2500 > 1800 (high watermark) → violated
  uint64_t ruleAUsage = tableSizeMap["A"];
  uint64_t ruleALimit = static_cast<uint64_t>(capacityLimit * ruleA.capacity_ratio());
  uint64_t ruleAHigh = static_cast<uint64_t>(ruleALimit * highRatio);
  EXPECT_GT(ruleAUsage, ruleAHigh);

  // Rule All: usage(A+B+C) = 4000 < 9000 → not violated
  uint64_t ruleAllUsage = tableSizeMap["A"] + tableSizeMap["B"] + tableSizeMap["C"];
  uint64_t ruleAllLimit = static_cast<uint64_t>(capacityLimit * ruleAll.capacity_ratio());
  uint64_t ruleAllHigh = static_cast<uint64_t>(ruleAllLimit * highRatio);
  EXPECT_LE(ruleAllUsage, ruleAllHigh);
}

// ===========================================================================
// GcRule eviction logic simulation tests
//
// These tests replicate the single-pass algorithm from evictByRules():
// sort blobs by accessTime descending (newest first), walk once, retain
// a blob only if ALL covering rules still have remaining budget.
// ===========================================================================

/// Helper: build a BlobEntry with the given table, size, and evictAge (seconds).
static BlobEntry makeBlob(const std::string &table, uint64_t size, int64_t ageSec) {
  BlobEntry e;
  e.table = table;
  e.physicalTable = table;
  e.blobKey = kvcache::KvBlobKey(fmt::format("{}-{}-{}", table, size, ageSec), "", 0);
  e.size = size;
  e.evictAge = ageSec;
  return e;
}

/// Result of the simulation: which blobs to delete and per-table retained stats.
struct SimResult {
  std::vector<std::string> deletedKeys;  // blob keys marked for deletion (oldest-first order)
  robin_hood::unordered_map<std::string, uint64_t> retainedSize;
  robin_hood::unordered_map<std::string, uint64_t> retainedCount;
};

/// Replicate the evictByRules single-pass algorithm (no RPC, no coroutine).
/// Uses PriorityCalculator to assign priority to blobs, then a single LRU walk
/// with budget rules.  Matches the current production evictByRules() flow.
static SimResult simulateRuleEviction(std::vector<BlobEntry> blobs,
                                      uint64_t capacityLimit,
                                      const std::vector<GcRuleConfig> &inputRules,
                                      double watermarkRatio,
                                      const std::vector<String> &watermarkTables,
                                      const GcPriorityCalcRuleConfig &priorityCalcRule = {}) {
  // Always prepend an implicit watermark rule (matches production evictByRules).
  auto rules = inputRules;
  {
    GcRuleConfig watermarkRule;
    watermarkRule.set_tables(watermarkTables);
    watermarkRule.set_capacity_ratio(watermarkRatio);
    rules.insert(rules.begin(), std::move(watermarkRule));
  }

  // Pre-compute each rule's budget = capacityLimit * capacity_ratio.
  struct RuleState {
    robin_hood::unordered_set<std::string> tables;
    uint64_t remaining;
    UserType filterUserType;
  };
  std::vector<RuleState> ruleStates;
  for (const auto &rule : rules) {
    uint64_t budget = static_cast<uint64_t>(capacityLimit * rule.capacity_ratio());
    ruleStates.push_back(RuleState{
        .tables = robin_hood::unordered_set<std::string>(rule.tables().begin(), rule.tables().end()),
        .remaining = budget,
        .filterUserType = rule.user_type(),
    });
  }

  // Build per-table → covering rule indices.
  robin_hood::unordered_map<std::string, std::vector<size_t>> tableToCoveringRules;
  for (size_t ri = 0; ri < ruleStates.size(); ri++) {
    for (const auto &t : ruleStates[ri].tables) {
      tableToCoveringRules[t].push_back(ri);
    }
  }

  // Apply priority calculator (replaces the old two-pass FilterNeverReuseRule logic).
  // Blobs matching "never reuse" criteria get priority=1 (evicted first);
  // all others keep priority=0 (normal retention).
  if (!priorityCalcRule.tables().empty()) {
    PriorityCalculator calc(
        robin_hood::unordered_set<std::string>(priorityCalcRule.tables().begin(), priorityCalcRule.tables().end()),
        priorityCalcRule.reuse_rules());
    for (auto &entry : blobs) {
      entry.priority = calc.calculate(entry);
    }
  }

  auto ruleApplies = [](UserType filter, UserType entryType) -> bool {
    if (filter == UserType::ANY || filter == UserType::UNKNOWN) return true;
    if (filter == UserType::WEB) return entryType == UserType::WEB;
    if (filter == UserType::API) return entryType == UserType::API;
    return true;
  };

  // Sort using operator<: entries with high priority, small evictAge, large depth are retained first, others are
  // evicted. Matches production: std::sort(allBlobs.begin(), allBlobs.end()).
  std::sort(blobs.begin(), blobs.end());

  SimResult result;
  std::vector<std::string> toDeleteKeys;

  // Single pass: walk sorted blobs, retain if all covering rules have budget.
  for (size_t i = 0; i < blobs.size(); i++) {
    const auto &entry = blobs[i];
    bool canRetain = true;
    auto it = tableToCoveringRules.find(entry.table);
    if (it != tableToCoveringRules.end()) {
      for (size_t ri : it->second) {
        if (!ruleApplies(ruleStates[ri].filterUserType, entry.userType)) continue;
        if (ruleStates[ri].remaining < entry.size) {
          canRetain = false;
          break;
        }
      }
    }

    if (canRetain) {
      if (it != tableToCoveringRules.end()) {
        for (size_t ri : it->second) {
          if (!ruleApplies(ruleStates[ri].filterUserType, entry.userType)) continue;
          ruleStates[ri].remaining -= entry.size;
        }
      }
      result.retainedSize[entry.table] += entry.size;
      result.retainedCount[entry.table]++;
    } else {
      toDeleteKeys.push_back(entry.blobKey.key);
    }
  }

  // Reverse to get oldest-first order (matching evictByRules output).
  std::reverse(toDeleteKeys.begin(), toDeleteKeys.end());
  result.deletedKeys = std::move(toDeleteKeys);
  return result;
}

TEST(GcRuleEviction, SingleTableRuleEvictsOldest) {
  // watermark: tables={A}, ratio=0.5, budget=500.
  // Rule A: tables={A}, ratio=0.2, budget=200.
  // Blobs: A@100(100), A@100(200), A@100(300). Total=300.
  // Walk youngest-first: age=100 (100) retain (w:500→400, rA:200→100),
  //   age=200 (100) retain (w:400→300, rA:100→0),
  //   age=300 (100) delete (rA budget exhausted).
  auto blobs = std::vector<BlobEntry>{makeBlob("A", 100, 100), makeBlob("A", 100, 200), makeBlob("A", 100, 300)};

  GcRuleConfig rule;
  rule.set_tables({"A"});
  rule.set_capacity_ratio(0.2);

  auto sim = simulateRuleEviction(blobs, 1000, {rule}, 0.5, {"A"}, {});
  ASSERT_EQ(sim.deletedKeys.size(), 1u);
  // deletedKeys reversed: oldest first
  EXPECT_EQ(sim.deletedKeys[0], "A-100-300");
  EXPECT_EQ(sim.retainedSize["A"], 200u);
  EXPECT_EQ(sim.retainedCount["A"], 2u);
}

TEST(GcRuleEviction, RuleNotViolatedNoEviction) {
  // watermark: tables={A}, ratio=0.5, budget=500.
  // Rule A: tables={A}, ratio=0.2, budget=200.
  // A has one blob of 100 → fits in both budgets.
  auto blobs = std::vector<BlobEntry>{makeBlob("A", 100, 100)};

  GcRuleConfig rule;
  rule.set_tables({"A"});
  rule.set_capacity_ratio(0.2);

  auto sim = simulateRuleEviction(blobs, 1000, {rule}, 0.5, {"A"}, {});
  EXPECT_TRUE(sim.deletedKeys.empty());
  EXPECT_EQ(sim.retainedSize["A"], 100u);
}

TEST(GcRuleEviction, JointRuleEvictsAcrossTables) {
  // watermark: tables={A,B}, ratio=0.5, budget=500.
  // Joint rule: tables={A,B}, ratio=0.5, budget=500.
  // Blobs: B@200(100), A@100(200), A@100(300), A@100(400). Total=500.
  // Walk youngest-first: all 4 blobs (500 total) fit within both budgets → no eviction.
  auto blobs = std::vector<BlobEntry>{
      makeBlob("B", 200, 100),
      makeBlob("A", 100, 200),
      makeBlob("A", 100, 300),
      makeBlob("A", 100, 400),
  };

  GcRuleConfig rule;
  rule.set_tables({"A", "B"});
  rule.set_capacity_ratio(0.5);

  auto sim = simulateRuleEviction(blobs, 1000, {rule}, 0.5, {"A", "B"}, {});
  ASSERT_EQ(sim.deletedKeys.size(), 0u);
  EXPECT_EQ(sim.retainedSize["B"], 200u);
  EXPECT_EQ(sim.retainedCount["B"], 1u);
}

TEST(GcRuleEviction, TightRuleLimitsTable) {
  // watermark: tables={A,B}, ratio=0.5, budget=500.
  // Rule 1: A <= 10% of 1000, budget=100.
  // Rule 2: A+B <= 100% of 1000, budget=1000.
  // Blobs: A@50(1), B@100(2), A@50(3), A@50(5). Total=250.
  // Walk youngest-first:
  //   A@age=1(50): w:500→450, r1:100→50, r2:1000→950. Retain.
  //   B@age=2(100): w:450→350, r2:950→850. Retain.
  //   A@age=3(50): w:350→300, r1:50→0, r2:850→800. Retain.
  //   A@age=5(50): r1:0<50 → delete.
  auto blobs = std::vector<BlobEntry>{
      makeBlob("A", 50, 1),
      makeBlob("B", 100, 2),
      makeBlob("A", 50, 3),
      makeBlob("A", 50, 5),
  };

  GcRuleConfig r1;
  r1.set_tables({"A"});
  r1.set_capacity_ratio(0.1);

  GcRuleConfig r2;
  r2.set_tables({"A", "B"});
  r2.set_capacity_ratio(1.0);

  auto sim = simulateRuleEviction(blobs, 1000, {r1, r2}, 0.5, {"A", "B"}, {});

  ASSERT_EQ(sim.deletedKeys.size(), 1u);
  // deletedKeys reversed: oldest first
  EXPECT_EQ(sim.deletedKeys[0], "A-50-5");
  EXPECT_EQ(sim.retainedSize["A"], 100u);
  EXPECT_EQ(sim.retainedSize["B"], 100u);
}

TEST(GcRuleEviction, MultipleRulesInteract) {
  // watermark: tables={A,B}, ratio=0.5, budget=500.
  // Rule 1: A <= 10% of 1000, budget=100.
  // Rule 2: A+B <= 20% of 1000, budget=200.
  // Blobs: A@50(1), B@50(2), A@50(3), B@50(4), A@50(5), B@50(6). Total=300.
  // Walk youngest-first:
  //   A@age=1(50): w:500→450, r1:100→50, r2:200→150. Retain.
  //   B@age=2(50): w:450→400, r2:150→100. Retain.
  //   A@age=3(50): w:400→350, r1:50→0, r2:100→50. Retain.
  //   B@age=4(50): w:350→300, r2:50→0. Retain.
  //   A@age=5(50): r1:0<50 → delete.
  //   B@age=6(50): r2:0<50 → delete.
  auto blobs = std::vector<BlobEntry>{
      makeBlob("A", 50, 1),
      makeBlob("B", 50, 2),
      makeBlob("A", 50, 3),
      makeBlob("B", 50, 4),
      makeBlob("A", 50, 5),
      makeBlob("B", 50, 6),
  };

  GcRuleConfig r1;
  r1.set_tables({"A"});
  r1.set_capacity_ratio(0.1);

  GcRuleConfig r2;
  r2.set_tables({"A", "B"});
  r2.set_capacity_ratio(0.2);

  auto sim = simulateRuleEviction(blobs, 1000, {r1, r2}, 0.5, {"A", "B"}, {});

  ASSERT_EQ(sim.deletedKeys.size(), 2u);
  EXPECT_EQ(sim.deletedKeys[0], "B-50-6");
  EXPECT_EQ(sim.deletedKeys[1], "A-50-5");
  EXPECT_EQ(sim.retainedSize["A"], 100u);
  EXPECT_EQ(sim.retainedSize["B"], 100u);
}

TEST(GcRuleEviction, DefaultFallbackRuleWhenNoRulesConfigured) {
  // No rules → only watermark rule {tables=[A,B], ratio=0.5, budget=50}.
  // Blobs: A@30(1), B@20(2), A@30(3), B@20(4). Total=100. Budget=50.
  // Walk youngest-first: A@age=1(30) retain(50→20), B@age=2(20) retain(20→0),
  //   A@age=3(30) delete, B@age=4(20) delete.
  auto blobs = std::vector<BlobEntry>{
      makeBlob("A", 30, 1),
      makeBlob("B", 20, 2),
      makeBlob("A", 30, 3),
      makeBlob("B", 20, 4),
  };

  auto sim = simulateRuleEviction(blobs, 100, {}, 0.5, {"A", "B"}, {});
  ASSERT_EQ(sim.deletedKeys.size(), 2u);
  // deletedKeys reversed: oldest first
  EXPECT_EQ(sim.deletedKeys[0], "B-20-4");
  EXPECT_EQ(sim.deletedKeys[1], "A-30-3");
  EXPECT_EQ(sim.retainedSize["A"], 30u);
  EXPECT_EQ(sim.retainedSize["B"], 20u);
}

TEST(GcRuleEviction, TightRuleAlreadySufficientWideRuleNoOp) {
  // watermark: tables={A,B}, ratio=0.5, budget=500.
  // Rule 1: A <= 30% of 1000, budget=300.
  // Rule 2: A+B <= 50% of 1000, budget=500.
  // Blobs: A@100(1), B@100(2), A@100(3), B@100(4), A@100(5). Total=500.
  // Walk youngest-first: all 5 blobs (500 total) fit within all budgets → no eviction.
  auto blobs = std::vector<BlobEntry>{
      makeBlob("A", 100, 1),
      makeBlob("B", 100, 2),
      makeBlob("A", 100, 3),
      makeBlob("B", 100, 4),
      makeBlob("A", 100, 5),
  };

  GcRuleConfig r1;
  r1.set_tables({"A"});
  r1.set_capacity_ratio(0.3);

  GcRuleConfig r2;
  r2.set_tables({"A", "B"});
  r2.set_capacity_ratio(0.5);

  auto sim = simulateRuleEviction(blobs, 1000, {r1, r2}, 0.5, {"A", "B"}, {});

  ASSERT_EQ(sim.deletedKeys.size(), 0u);
  EXPECT_EQ(sim.retainedSize["A"], 300u);
  EXPECT_EQ(sim.retainedSize["B"], 200u);
}

TEST(GcRuleEviction, DisjointRulesEvictIndependently) {
  // watermark: tables={A,B}, ratio=0.5, budget=500.
  // Rule 1: A <= 10% of 1000, budget=100.
  // Rule 2: B <= 10% of 1000, budget=100.
  // Blobs: A@40(1), B@30(2), A@40(3), B@40(4), A@40(5), B@40(6). Total=230.
  // Walk youngest-first:
  //   A@age=1(40): w:500→460, r1:100→60. Retain.
  //   B@age=2(30): w:460→430, r2:100→70. Retain.
  //   A@age=3(40): w:430→390, r1:60→20. Retain.
  //   B@age=4(40): w:390→350, r2:70→30. Retain.
  //   A@age=5(40): r1:20<40 → delete.
  //   B@age=6(40): r2:30<40 → delete.
  auto blobs = std::vector<BlobEntry>{
      makeBlob("A", 40, 1),
      makeBlob("B", 30, 2),
      makeBlob("A", 40, 3),
      makeBlob("B", 40, 4),
      makeBlob("A", 40, 5),
      makeBlob("B", 40, 6),
  };

  GcRuleConfig r1;
  r1.set_tables({"A"});
  r1.set_capacity_ratio(0.1);

  GcRuleConfig r2;
  r2.set_tables({"B"});
  r2.set_capacity_ratio(0.1);

  auto sim = simulateRuleEviction(blobs, 1000, {r1, r2}, 0.5, {"A", "B"}, {});

  ASSERT_EQ(sim.deletedKeys.size(), 2u);
  EXPECT_EQ(sim.retainedSize["A"], 80u);
  EXPECT_EQ(sim.retainedSize["B"], 70u);
}

TEST(GcRuleEviction, NoBlobsFitsInBudget) {
  // watermark: tables={A,B}, ratio=0.5, budget=500.
  // Rule: tables={A,B}, ratio=1.0, budget=1000.
  // All blobs fit within all budgets. No eviction.
  auto blobs = std::vector<BlobEntry>{
      makeBlob("A", 10, 1),
      makeBlob("B", 10, 2),
  };

  GcRuleConfig rule;
  rule.set_tables({"A", "B"});
  rule.set_capacity_ratio(1.0);

  auto sim = simulateRuleEviction(blobs, 1000, {rule}, 0.5, {"A", "B"}, {});
  EXPECT_TRUE(sim.deletedKeys.empty());
  EXPECT_EQ(sim.retainedSize["A"], 10u);
  EXPECT_EQ(sim.retainedSize["B"], 10u);
}

// ===========================================================================
// GcChainSummary and getDiskStatus tests
// ===========================================================================

TEST(GcChainProcessor, GcChainSummaryFields) {
  GcChainSummary s;
  s.chainId = flat::ChainId(42);
  s.state = GcChainState::IDLE;
  s.totalBlobs = 100;
  s.totalSize = 1024000;
  s.capacityLimit = 2048000;
  s.evictedBlobs = 10;
  s.evictedSize = 102400;
  s.skippedBlobs = 2;
  s.lastGcTime = UtcTime::fromSeconds(2);
  s.lastError = "some error";
  s.lastErrorTime = UtcTime::fromSeconds(3);
  s.lastListDurationMs = 500;
  s.lastMergeDurationMs = 200;
  s.lastGcDurationMs = 1000;

  EXPECT_EQ(s.chainId, flat::ChainId(42));
  EXPECT_EQ(s.state, GcChainState::IDLE);
  EXPECT_EQ(s.totalBlobs, 100u);
  EXPECT_EQ(s.totalSize, 1024000u);
  EXPECT_EQ(s.capacityLimit, 2048000u);
  EXPECT_EQ(s.evictedBlobs, 10u);
  EXPECT_EQ(s.evictedSize, 102400u);
  EXPECT_EQ(s.skippedBlobs, 2u);
  EXPECT_EQ(s.lastGcTime, UtcTime::fromSeconds(2));
  EXPECT_EQ(s.lastError, "some error");
  EXPECT_EQ(s.lastErrorTime, UtcTime::fromSeconds(3));
  EXPECT_EQ(s.lastListDurationMs, 500);
  EXPECT_EQ(s.lastMergeDurationMs, 200);
  EXPECT_EQ(s.lastGcDurationMs, 1000);
}

TEST(GcChainProcessor, GcChainSummaryDefaultValues) {
  GcChainSummary s;
  EXPECT_EQ(s.chainId, flat::ChainId{});
  EXPECT_EQ(s.state, GcChainState::IDLE);
  EXPECT_EQ(s.totalBlobs, 0u);
  EXPECT_EQ(s.totalSize, 0u);
  EXPECT_EQ(s.capacityLimit, 0u);
  EXPECT_EQ(s.evictedBlobs, 0u);
  EXPECT_EQ(s.evictedSize, 0u);
  EXPECT_EQ(s.skippedBlobs, 0u);
  EXPECT_EQ(s.lastGcTime, UtcTime{});
  EXPECT_TRUE(s.lastError.empty());
  EXPECT_EQ(s.lastErrorTime, UtcTime{});
  EXPECT_EQ(s.lastListDurationMs, 0);
  EXPECT_EQ(s.lastMergeDurationMs, 0);
  EXPECT_EQ(s.lastGcDurationMs, 0);
}

// Layout of GcChainSummary before the delete-boost fields were appended at the
// tail.  Binary serde is append-only, so a payload written by a newer gc_worker
// must still decode into this older layout (the reader stops after the fields it
// knows), and a newer reader must accept a payload that predates the new fields.
struct LegacyGcChainSummary {
  SERDE_STRUCT_FIELD(chainId, flat::ChainId{});
  SERDE_STRUCT_FIELD(isLocalHead, bool{false});
  SERDE_STRUCT_FIELD(state, GcChainState{GcChainState::IDLE});
  SERDE_STRUCT_FIELD(scanStartTime, UtcTime{});
  SERDE_STRUCT_FIELD(totalBlobs, uint64_t{0});
  SERDE_STRUCT_FIELD(totalSize, uint64_t{0});
  SERDE_STRUCT_FIELD(tableStats, std::vector<gc_worker::GcTableStats>{});
  SERDE_STRUCT_FIELD(capacityLimit, uint64_t{0});
  SERDE_STRUCT_FIELD(lastListDurationMs, int64_t{0});
  SERDE_STRUCT_FIELD(lastMergeDurationMs, int64_t{0});
  SERDE_STRUCT_FIELD(lastGcStartTime, UtcTime{});
  SERDE_STRUCT_FIELD(lastGcDurationMs, int64_t{0});
  SERDE_STRUCT_FIELD(evictedBlobs, uint64_t{0});
  SERDE_STRUCT_FIELD(evictedSize, uint64_t{0});
  SERDE_STRUCT_FIELD(skippedBlobs, uint64_t{0});
  SERDE_STRUCT_FIELD(lastGcTime, UtcTime{});
  SERDE_STRUCT_FIELD(lastError, String{});
  SERDE_STRUCT_FIELD(lastErrorTime, UtcTime{});
};

TEST(GcChainSummarySerde, AppendedFieldsStayCompatible) {
  GcChainSummary current;
  current.chainId = flat::ChainId(42);
  current.isLocalHead = true;
  current.totalBlobs = 7;
  current.skippedBlobs = 3;
  current.lastGcTime = UtcTime::fromSeconds(5);
  current.lastError = "boom";
  current.deleteBoostActive = true;
  current.deleteBoostBatchSize = 64;
  current.deleteBoostConcurrency = 4;
  current.deleteBoostEvictSizeLimit = 1024;
  current.deleteBoostMaxBatchRatio = 1.5;

  // New writer -> old reader: the appended boost fields must be skipped.
  LegacyGcChainSummary legacy;
  auto legacyRes = serde::deserialize(legacy, serde::serialize(current));
  ASSERT_TRUE(legacyRes.hasValue()) << (legacyRes.hasError() ? legacyRes.error().describe() : "");
  EXPECT_EQ(legacy.chainId, flat::ChainId(42));
  EXPECT_TRUE(legacy.isLocalHead);
  EXPECT_EQ(legacy.totalBlobs, 7u);
  EXPECT_EQ(legacy.skippedBlobs, 3u);
  EXPECT_EQ(legacy.lastGcTime, UtcTime::fromSeconds(5));
  EXPECT_EQ(legacy.lastError, "boom");

  // Old writer -> new reader: fields absent from the payload keep the value the
  // target already had (a fresh response object therefore keeps the defaults).
  LegacyGcChainSummary old;
  old.chainId = flat::ChainId(7);
  old.skippedBlobs = 1;
  GcChainSummary decoded;
  auto decodedRes = serde::deserialize(decoded, serde::serialize(old));
  ASSERT_TRUE(decodedRes.hasValue()) << (decodedRes.hasError() ? decodedRes.error().describe() : "");
  EXPECT_EQ(decoded.chainId, flat::ChainId(7));
  EXPECT_EQ(decoded.skippedBlobs, 1u);
  EXPECT_FALSE(decoded.deleteBoostActive);
  EXPECT_EQ(decoded.deleteBoostBatchSize, 0u);
  EXPECT_EQ(decoded.deleteBoostConcurrency, 0u);
  EXPECT_EQ(decoded.deleteBoostEvictSizeLimit, 0u);
  EXPECT_EQ(decoded.deleteBoostMaxBatchRatio, 0.0);
}

TEST(GcChainProcessor, GetDiskStatusReqEmptyReturnsAll) {
  GetDiskStatusReq req;
  EXPECT_TRUE(req.nodeIds.empty());
}

TEST(GcChainProcessor, GcChainSummaryMapLookup) {
  robin_hood::unordered_map<flat::ChainId, GcChainSummary> map;
  for (uint32_t i = 1; i <= 3; i++) {
    GcChainSummary s;
    s.chainId = flat::ChainId(i);
    s.totalBlobs = i * 10;
    map[s.chainId] = s;
  }

  ASSERT_EQ(map.size(), 3u);
  EXPECT_EQ(map.at(flat::ChainId(1)).totalBlobs, 10u);
  EXPECT_EQ(map.at(flat::ChainId(2)).totalBlobs, 20u);
  EXPECT_EQ(map.at(flat::ChainId(3)).totalBlobs, 30u);
}

// ===========================================================================
// Root size penalty tests
//
// These tests verify the accumulated root size penalty logic added in
// GcChainProcessor::evictByRules().  The penalty adjusts evictAge so
// that blobs from larger trees are more likely to be evicted.
//
// Formula: effectiveAge = age × (1 + factor × accumRootSize / capacityLimit)
// where accumRootSize is accumulated in age-ascending (youngest-first) order.
// ===========================================================================

/// Helper: build a BlobEntry with explicit root (for root size penalty tests).
/// @param ageSec  The evictAge in seconds (not an absolute timestamp).
static BlobEntry makeBlobWithRoot(const std::string &table,
                                  const std::string &root,
                                  uint32_t depth,
                                  uint64_t size,
                                  int64_t ageSec) {
  BlobEntry e;
  e.table = table;
  e.physicalTable = table;
  e.blobKey = kvcache::KvBlobKey(fmt::format("{}-{}-d{}-{}-{}", table, root, depth, size, ageSec), root, depth);
  e.size = size;
  e.evictAge = ageSec;
  return e;
}

/// Apply root size penalty to blobs (replicates the logic in evictByRules).
/// Returns blobs sorted by effective evictAge ascending (youngest first),
/// ready for the single-pass eviction.
static void applyRootSizePenalty(std::vector<BlobEntry> &blobs, double factor, uint64_t capacityLimit) {
  if (factor <= 0.0 || capacityLimit == 0 || blobs.empty()) {
    return;
  }

  // Sort by evictAge ascending (youngest first); ties by depth ascending.
  std::sort(blobs.begin(), blobs.end(), [](const BlobEntry &a, const BlobEntry &b) {
    if (a.evictAge != b.evictAge) return a.evictAge < b.evictAge;
    return a.blobKey.depth < b.blobKey.depth;
  });

  robin_hood::unordered_map<std::string, uint64_t> rootAccum;
  for (auto &entry : blobs) {
    rootAccum[entry.blobKey.root] += entry.size;
    if (entry.evictAge > 0) {
      double ratio = static_cast<double>(rootAccum[entry.blobKey.root]) / capacityLimit;
      entry.evictAge = static_cast<int64_t>(entry.evictAge * (1.0 + factor * ratio));
    }
  }
}

TEST(RootSizePenalty, FactorZeroDoesNothing) {
  // factor=0 should leave evictAge unchanged.
  std::vector<BlobEntry> blobs = {
      makeBlobWithRoot("t", "rootA", 0, 500, 100),
      makeBlobWithRoot("t", "rootA", 1, 500, 200),
  };

  applyRootSizePenalty(blobs, 0.0, 10000);

  // No-op: ages unchanged (order may differ but values same).
  bool found100 = false, found200 = false;
  for (const auto &b : blobs) {
    if (b.evictAge == 100) found100 = true;
    if (b.evictAge == 200) found200 = true;
  }
  EXPECT_TRUE(found100);
  EXPECT_TRUE(found200);
}

TEST(RootSizePenalty, SingleRootAccumulatesCorrectly) {
  // One root with 2 blobs, capacityLimit=10000, factor=1.0.
  // Blob1: age=100s, after accum=500/10000=0.05 → effectiveAge=100*(1+0.05)=105
  // Blob2: age=200s, after accum=1000/10000=0.10 → effectiveAge=200*(1+0.10)=220
  std::vector<BlobEntry> blobs = {
      makeBlobWithRoot("t", "rootA", 0, 500, 100),
      makeBlobWithRoot("t", "rootA", 1, 500, 200),
  };

  applyRootSizePenalty(blobs, 1.0, 10000);

  // After penalty, sorted ascending. Blob1 (age=105) before Blob2 (age=220).
  EXPECT_EQ(blobs[0].evictAge, 105);
  EXPECT_EQ(blobs[1].evictAge, 220);
}

TEST(RootSizePenalty, BigTreePenalizedMoreThanSmallTree) {
  // Two roots: bigRoot has 5 blobs × 1000 = 5000 bytes, smallRoot has 1 blob × 500 bytes.
  // Both have a blob with age=1000s. The big root's blob should have a larger
  // effective age (more penalized).
  uint64_t cap = 10000;

  std::vector<BlobEntry> blobs = {
      // Big root blobs (youngest to oldest by age)
      makeBlobWithRoot("t", "bigRoot", 4, 1000, 200),
      makeBlobWithRoot("t", "bigRoot", 3, 1000, 400),
      makeBlobWithRoot("t", "bigRoot", 2, 1000, 600),
      makeBlobWithRoot("t", "bigRoot", 1, 1000, 800),
      makeBlobWithRoot("t", "bigRoot", 0, 1000, 1000),
      // Small root blob
      makeBlobWithRoot("t", "smallRoot", 0, 500, 1000),
  };

  applyRootSizePenalty(blobs, 1.0, cap);

  // Find the blobs with original age=1000s for each root.
  int64_t bigRootAge = 0, smallRootAge = 0;
  for (const auto &b : blobs) {
    if (b.blobKey.root == "bigRoot" && b.blobKey.depth == 0) bigRootAge = b.evictAge;
    if (b.blobKey.root == "smallRoot" && b.blobKey.depth == 0) smallRootAge = b.evictAge;
  }

  // bigRoot depth=0: accum=5000, ratio=0.5, effectiveAge=1000*(1+0.5)=1500
  // smallRoot depth=0: accum=500, ratio=0.05, effectiveAge=1000*(1+0.05)=1050
  EXPECT_EQ(bigRootAge, 1500);
  EXPECT_EQ(smallRootAge, 1050);
  EXPECT_GT(bigRootAge, smallRootAge);
}

TEST(RootSizePenalty, YoungestBlobOfBigTreeStillProtected) {
  // Even for a huge tree, the youngest blob should be minimally penalized
  // because accumRootSize is small when we first encounter it.
  uint64_t cap = 10000;

  std::vector<BlobEntry> blobs = {
      makeBlobWithRoot("t", "bigRoot", 0, 2000, 1),  // youngest, age=1s
      makeBlobWithRoot("t", "bigRoot", 1, 2000, 1000),
      makeBlobWithRoot("t", "bigRoot", 2, 2000, 2000),
      makeBlobWithRoot("t", "bigRoot", 3, 2000, 3000),
      makeBlobWithRoot("t", "bigRoot", 4, 2000, 4000),  // oldest, age=4000s
  };

  applyRootSizePenalty(blobs, 1.0, cap);

  int64_t youngestAge = 0, oldestAge = 0;
  for (const auto &b : blobs) {
    if (b.blobKey.depth == 0) youngestAge = b.evictAge;
    if (b.blobKey.depth == 4) oldestAge = b.evictAge;
  }

  // Youngest blob (age=1s): accum=2000, ratio=0.2, effectiveAge=1*(1+0.2)=1 (truncated)
  EXPECT_EQ(youngestAge, 1);
  // Oldest blob (age=4000s): accum=10000, ratio=1.0, effectiveAge=4000*(1+1.0)=8000s
  EXPECT_EQ(oldestAge, 8000);
  // The gap is much larger than the original 3999s.
  EXPECT_GT(oldestAge - youngestAge, 7000);
}

TEST(RootSizePenalty, FactorScalesLinearly) {
  // factor=2.0 should double the penalty compared to factor=1.0.
  uint64_t cap = 10000;

  auto makeBlobs = [&]() -> std::vector<BlobEntry> {
    return {
        makeBlobWithRoot("t", "root", 0, 5000, 100),
        makeBlobWithRoot("t", "root", 1, 5000, 200),
    };
  };

  auto blobs1 = makeBlobs();
  applyRootSizePenalty(blobs1, 1.0, cap);

  auto blobs2 = makeBlobs();
  applyRootSizePenalty(blobs2, 2.0, cap);

  // For the oldest blob (age=200s, accum=10000, ratio=1.0):
  // factor=1: effectiveAge = 200*(1+1*1.0) = 400
  // factor=2: effectiveAge = 200*(1+2*1.0) = 600
  // The penalty portion (effectiveAge - originalAge) should be 2x.
  auto age1 = blobs1.back().evictAge;  // oldest after penalty with factor=1
  auto age2 = blobs2.back().evictAge;  // oldest after penalty with factor=2

  auto penalty1 = age1 - 200;  // effectiveAge - originalAge
  auto penalty2 = age2 - 200;
  EXPECT_GT(penalty1, 0);
  EXPECT_GT(penalty2, 0);
  // factor=1: effectiveAge = 200*(1+1*1.0) = 400, penalty=200
  // factor=2: effectiveAge = 200*(1+2*1.0) = 600, penalty=400
  EXPECT_EQ(penalty2, penalty1 * 2);
}

TEST(RootSizePenalty, ZeroAgeNotPenalized) {
  // A blob with age=0 should not be penalized
  // regardless of root size, because effectiveAge = 0 * anything = 0.
  std::vector<BlobEntry> blobs = {
      makeBlobWithRoot("t", "root", 0, 10000, 0),  // age = 0
  };

  applyRootSizePenalty(blobs, 10.0, 10000);
  EXPECT_EQ(blobs[0].evictAge, 0);
}

TEST(RootSizePenalty, MultipleRootsIndependent) {
  // Two independent roots should accumulate separately.
  uint64_t cap = 10000;

  std::vector<BlobEntry> blobs = {
      makeBlobWithRoot("t", "A", 0, 3000, 200),  // A: age=200
      makeBlobWithRoot("t", "B", 0, 3000, 200),  // B: age=200
  };

  applyRootSizePenalty(blobs, 1.0, cap);

  // Both have the same age and same size, so they should get the same penalty.
  // Each root: accum=3000, ratio=0.3, effectiveAge=200*(1+0.3)=260
  for (const auto &b : blobs) {
    EXPECT_EQ(b.evictAge, 260);
  }
}

TEST(RootSizePenalty, EndToEndWithRuleEviction) {
  // Integration test: apply root size penalty, then feed into rule eviction.
  // Two roots: bigRoot (4×1000=4000) and smallRoot (1×1000=1000). All age=1000s.
  //
  // After penalty (factor=1.0, cap=10000), traversing youngest-first (all same age):
  //   depth order: bigRoot/0(accum=1000, eff=1100), bigRoot/1(accum=2000, eff=1200),
  //   bigRoot/2(accum=3000, eff=1300), bigRoot/3(accum=4000, eff=1400),
  //   smallRoot/0(accum=1000, eff=1100)
  //
  // Sorted ascending by evictAge: bigRoot/0(1100), smallRoot/0(1100),
  //   bigRoot/1(1200), bigRoot/2(1300), bigRoot/3(1400)
  // Budget=3000 retains 3 blobs from youngest. bigRoot/2 and bigRoot/3 deleted.
  uint64_t cap = 10000;
  double factor = 1.0;

  std::vector<BlobEntry> blobs = {
      makeBlobWithRoot("t", "bigRoot", 0, 1000, 1000),
      makeBlobWithRoot("t", "bigRoot", 1, 1000, 1000),
      makeBlobWithRoot("t", "bigRoot", 2, 1000, 1000),
      makeBlobWithRoot("t", "bigRoot", 3, 1000, 1000),
      makeBlobWithRoot("t", "smallRoot", 0, 1000, 1000),
  };

  applyRootSizePenalty(blobs, factor, cap);

  // Budget=3000 means we can retain 3 blobs of 1000 each.
  GcRuleConfig rule;
  rule.set_tables({"t"});
  rule.set_capacity_ratio(0.3);  // 0.3 * 10000 = 3000

  auto sim = simulateRuleEviction(blobs, cap, {rule}, 1.0, {"t"}, {});

  // 2 blobs should be deleted (the two with largest evictAge = most penalized).
  EXPECT_EQ(sim.deletedKeys.size(), 2u);

  // Count retained per root.
  uint64_t bigRetained = 0, smallRetained = 0;
  robin_hood::unordered_set<std::string> deletedSet(sim.deletedKeys.begin(), sim.deletedKeys.end());
  for (const auto &b : blobs) {
    if (deletedSet.find(b.blobKey.key) == deletedSet.end()) {
      if (b.blobKey.root == "bigRoot")
        bigRetained++;
      else
        smallRetained++;
    }
  }

  // smallRoot's only blob should be retained (same effective age as bigRoot/0).
  // bigRoot loses its two most-penalized blobs (depth 2 and 3).
  EXPECT_EQ(smallRetained, 1u);
  EXPECT_EQ(bigRetained, 2u);

  // Verify the deleted blobs are the bigRoot blobs with highest accumulated penalty.
  for (const auto &key : sim.deletedKeys) {
    EXPECT_NE(key.find("bigRoot"), std::string::npos);
  }
}

// ===========================================================================
// PriorityCalculator e2e: filter_never_reuse via priority + budget rules
//
// PriorityCalculator gives matching blobs priority=accessCount (low) and
// non-matching blobs priority=UINT32_MAX (high).  Since operator< sorts by
// priority DESCENDING (high priority retained first), matching "never reuse"
// blobs come last and are evicted first when budget runs out.
// ===========================================================================

TEST(GcRuleEviction, FilterNeverReusePriority) {
  // Reuse rules:
  //   API: access_count=1, depth>=10, evict_age>=5000 → priority=1 (low, evicted first)
  //   WEB: access_count=1, depth>=100, evict_age>=5000 → priority=1 (low, evicted first)
  // Budget rules:
  //   TableRule on {t1}, ratio=0.2 → budget=2000.
  //   Watermark on {t1}, ratio=0.5 → budget=5000.

  auto make = [](const std::string &key,
                 const std::string &table,
                 uint64_t size,
                 int64_t age,
                 UserType ut,
                 uint32_t cnt,
                 uint64_t depth) {
    BlobEntry e;
    e.blobKey = kvcache::KvBlobKey(key, "", 0);
    e.table = table;
    e.physicalTable = table;
    e.size = size;
    e.evictAge = age;
    e.userType = ut;
    e.blobType = BlobType::BLOCK;
    e.accessCount = cnt;
    e.depth = depth;
    return e;
  };

  // Test 1: verify PriorityCalculator return values with evict_age>=5000 threshold.
  {
    std::vector<ReuseRuleConfig> reuseRules;
    ReuseRuleConfig apiRule;
    apiRule.set_blob_type(BlobType::BLOCK);
    apiRule.set_user_type(UserType::API);
    apiRule.set_access_count(1);
    apiRule.set_depth_lower_bound(10);
    apiRule.set_evict_age_lower_bound(5000_s);
    reuseRules.push_back(apiRule);

    ReuseRuleConfig webRule;
    webRule.set_blob_type(BlobType::BLOCK);
    webRule.set_user_type(UserType::WEB);
    webRule.set_access_count(1);
    webRule.set_depth_lower_bound(100);
    webRule.set_evict_age_lower_bound(5000_s);
    reuseRules.push_back(webRule);

    PriorityCalculator calc(robin_hood::unordered_set<std::string>{"t1"}, reuseRules);

    // API, cnt=1, depth=20, age=6000 → matches → priority = accessCount = 1 (evicted first)
    EXPECT_EQ(calc.calculate(make("x", "t1", 100, 6000, UserType::API, 1, 20)), 1u);
    // WEB, cnt=1, depth=200, age=6000 → matches → priority = 1
    EXPECT_EQ(calc.calculate(make("x", "t1", 100, 6000, UserType::WEB, 1, 200)), 1u);
    // WEB, cnt=1, depth=50, age=100 → no match → UINT32_MAX
    EXPECT_EQ(calc.calculate(make("x", "t1", 100, 100, UserType::WEB, 1, 50)), UINT32_MAX);
    // Table not in scope → UINT32_MAX
    EXPECT_EQ(calc.calculate(make("x", "other", 100, 6000, UserType::API, 1, 20)), UINT32_MAX);
  }

  // Test 2: e2e with evict_age_lower_bound=0, demonstrating that even blobs
  // with age SMALLER than the retained blobs get evicted when they match the
  // never-reuse rule (accessCount=1, sufficient depth).
  //
  // Rules:
  //   API: access_count=1, depth>=10, evict_age>=0 → priority=1
  //   WEB: access_count=1, depth>=100, evict_age>=0 → priority=1
  //
  // Blobs sorted by operator< (priority high→low, then evictAge):
  //   key              | age | size | user | cnt | depth | priority       | result
  //  ————————————————— | ——— | ———— | ———— | —— | ————— | —————————————— | ——————
  //   keep-a           | 100 | 1000 | WEB  |  1 |    50 | UINT32_MAX     | retain (depth<100)
  //   keep-b           | 200 | 1000 | API  |  3 |    20 | UINT32_MAX     | retain (cnt!=1)
  //   evict-age50      |  50 | 1000 | API  |  1 |    20 | 1 (never reuse)| evict ← age < keep-a!
  //   evict-age80      |  80 | 1000 | WEB  |  1 |   200 | 1 (never reuse)| evict ← age < keep-b!

  std::vector<BlobEntry> blobs;
  blobs.push_back(make("keep-a", "t1", 1000, 100, UserType::WEB, 1, 50));  // depth<100, no match → pri=MAX
  blobs.push_back(make("keep-b", "t1", 1000, 200, UserType::API, 3, 20));  // cnt!=1, no match → pri=MAX
  blobs.push_back(
      make("evict-age50", "t1", 1000, 50, UserType::API, 1, 20));  // age=50 < keep-a(100), but matches → pri=1
  blobs.push_back(
      make("evict-age80", "t1", 1000, 80, UserType::WEB, 1, 200));  // age=80 < keep-b(200), but matches → pri=1

  GcPriorityCalcRuleConfig priorityCalc;
  {
    std::vector<String> tbls = {"t1"};
    priorityCalc.set_tables(tbls);
    std::vector<ReuseRuleConfig> reuseRules;
    ReuseRuleConfig apiRule;
    apiRule.set_blob_type(BlobType::BLOCK);
    apiRule.set_user_type(UserType::API);
    apiRule.set_access_count(1);
    apiRule.set_depth_lower_bound(10);
    apiRule.set_evict_age_lower_bound(0_s);  // threshold=0, so even age=50 matches
    reuseRules.push_back(apiRule);
    ReuseRuleConfig webRule;
    webRule.set_blob_type(BlobType::BLOCK);
    webRule.set_user_type(UserType::WEB);
    webRule.set_access_count(1);
    webRule.set_depth_lower_bound(100);
    webRule.set_evict_age_lower_bound(0_s);  // threshold=0, so even age=80 matches
    reuseRules.push_back(webRule);
    priorityCalc.set_reuse_rules(std::move(reuseRules));
  }

  GcRuleConfig budgetRule;
  budgetRule.set_tables({"t1"});
  budgetRule.set_capacity_ratio(0.2);

  auto sim = simulateRuleEviction(blobs, 10000, {budgetRule}, 0.5, {"t1"}, priorityCalc);

  // keep-a(pri=MAX,1000) + keep-b(pri=MAX,1000) = 2000 retained (budget exhausted).
  // evict-age50(pri=1) and evict-age80(pri=1) evicted despite having age (50, 80)
  // smaller than the retained blobs (age 100, 200).
  ASSERT_EQ(sim.deletedKeys.size(), 2u);
  // Reversed (oldest-first): evict-age80(80), evict-age50(50)
  EXPECT_EQ(sim.deletedKeys[0], "evict-age80");
  EXPECT_EQ(sim.deletedKeys[1], "evict-age50");
  EXPECT_EQ(sim.retainedSize["t1"], 2000u);
  EXPECT_EQ(sim.retainedCount["t1"], 2u);
}

// ===========================================================================
// Virtual table mapping tests
//
// Replicates the logic in GcChainProcessor::listBlobsFromHead() that maps
// blobs to virtual tables based on user_id_prefixes.
// ===========================================================================

struct TestVirtualTableMapping {
  std::string virtualTable;
  std::vector<String> userIdPrefixes;
  uint32_t rawUserIdBucketBegin = 0;
  uint32_t rawUserIdBucketEnd = 0;
  std::string userType = "";
};

static uint32_t rawUserIdBucket(const std::string &rawUserId) {
  std::array<unsigned char, MD5_DIGEST_LENGTH> digest{};
  MD5(reinterpret_cast<const unsigned char *>(rawUserId.data()), rawUserId.size(), digest.data());
  return ((uint32_t{digest[MD5_DIGEST_LENGTH - 2]} << 8) | uint32_t{digest[MD5_DIGEST_LENGTH - 1]}) % 8192;
}

static bool anyPrefixMatches(const std::vector<String> &prefixes, const std::string &user) {
  for (const auto &prefix : prefixes) {
    if (!prefix.empty() && user.starts_with(prefix)) {
      return true;
    }
  }
  return false;
}

static bool bucketRangeContains(uint32_t begin, uint32_t end, uint32_t bucket) {
  return begin < end && begin <= bucket && bucket < end;
}

/// Replicate the virtual table mapping logic from listBlobsFromHead().
static std::string applyVirtualTableMapping(const std::string &originalTable,
                                            const std::string &user,
                                            const std::string &rawUserId,
                                            const std::string &rawUserType,
                                            const std::string &userTypeAttr,
                                            UserType &outUserType,
                                            const std::vector<TestVirtualTableMapping> &virtualTableMappings) {
  if (userTypeAttr == "WEB") {
    outUserType = UserType::WEB;
  } else if (userTypeAttr == "API") {
    outUserType = UserType::API;
  } else {
    outUserType = UserType::UNKNOWN;
  }

  std::string mappedTable = originalTable;
  if (!user.empty() || !rawUserId.empty() || !rawUserType.empty()) {
    for (const auto &mapping : virtualTableMappings) {
      auto hasPrefixCondition = !mapping.userIdPrefixes.empty();
      auto hasBucketCondition = mapping.rawUserIdBucketBegin < mapping.rawUserIdBucketEnd;
      auto hasUserTypeCondition = !mapping.userType.empty();
      if (!hasPrefixCondition && !hasBucketCondition && !hasUserTypeCondition) {
        continue;
      }
      auto prefixMatched = !hasPrefixCondition || anyPrefixMatches(mapping.userIdPrefixes, user);
      auto bucketMatched =
          !hasBucketCondition ||
          (!rawUserId.empty() &&
           bucketRangeContains(mapping.rawUserIdBucketBegin, mapping.rawUserIdBucketEnd, rawUserIdBucket(rawUserId)));
      auto userTypeMatched = !hasUserTypeCondition || (mapping.userType == rawUserType);
      if (prefixMatched && bucketMatched && userTypeMatched) {
        mappedTable = mapping.virtualTable;
      }
    }
  }
  return mappedTable;
}

TEST(GcVirtualTableMapping, ApiUserKeepsOriginalTable) {
  std::vector<TestVirtualTableMapping> mappings{{"virtual_table", {"web_user_"}}};

  UserType ut = UserType::WEB;
  auto table = applyVirtualTableMapping("source_table",
                                        "api_user_123",
                                        "default raw user id",
                                        "default raw user type",
                                        "API",
                                        ut,
                                        mappings);

  EXPECT_EQ(table, "source_table");
  EXPECT_EQ(ut, UserType::API);
}

TEST(GcVirtualTableMapping, ApiUserCanMatchConfiguredPrefix) {
  std::vector<TestVirtualTableMapping> mappings{{"virtual_table", {"api_user_"}}};

  UserType ut = UserType::WEB;
  auto table = applyVirtualTableMapping("source_table",
                                        "api_user_123",
                                        "default raw user id",
                                        "default raw user type",
                                        "API",
                                        ut,
                                        mappings);

  EXPECT_EQ(table, "virtual_table");
  EXPECT_EQ(ut, UserType::API);
}

TEST(GcVirtualTableMapping, WebUserWithMatchingPrefixMappedToVirtualTable) {
  std::vector<TestVirtualTableMapping> mappings{{"vtable_a", {"web_user_"}}};

  UserType ut = UserType::API;
  auto table = applyVirtualTableMapping("source_table",
                                        "web_user_1",
                                        "default raw user id",
                                        "default raw user type",
                                        "WEB",
                                        ut,
                                        mappings);

  EXPECT_EQ(table, "vtable_a");
  EXPECT_EQ(ut, UserType::WEB);
}

TEST(GcVirtualTableMapping, WebUserWithUnknownPrefixKeepsOriginal) {
  std::vector<TestVirtualTableMapping> mappings{{"vtable_a", {"web_user_1"}}};

  UserType ut = UserType::API;
  auto table = applyVirtualTableMapping("source_table",
                                        "web_user_unknown",
                                        "default raw user id",
                                        "default raw user type",
                                        "WEB",
                                        ut,
                                        mappings);

  EXPECT_EQ(table, "source_table");
  EXPECT_EQ(ut, UserType::WEB);
}

TEST(GcVirtualTableMapping, LaterPrefixRuleWins) {
  std::vector<TestVirtualTableMapping> mappings{{"vtable_web", {"web_user_"}}, {"vtable_web_1", {"web_user_1"}}};

  UserType ut = UserType::API;
  auto table = applyVirtualTableMapping("source_table",
                                        "web_user_123",
                                        "default raw user id",
                                        "default raw user type",
                                        "WEB",
                                        ut,
                                        mappings);

  EXPECT_EQ(table, "vtable_web_1");
  EXPECT_EQ(ut, UserType::WEB);
}

TEST(GcVirtualTableMapping, RawUserIdBucketMapsToVirtualTable) {
  ASSERT_EQ(rawUserIdBucket("user6"), 147u);
  ASSERT_EQ(rawUserIdBucket("user37"), 401u);
  ASSERT_EQ(rawUserIdBucket("user3433"), 1762u);
  std::vector<TestVirtualTableMapping> mappings{{"bucket_0_208", {"api_user_"}, 0, 208},
                                                {"bucket_208_416", {"api_user_"}, 208, 416}};

  UserType ut = UserType::UNKNOWN;
  EXPECT_EQ(
      applyVirtualTableMapping("source_table", "api_user_123", "user6", "default raw user type", "API", ut, mappings),
      "bucket_0_208");
  EXPECT_EQ(ut, UserType::API);

  EXPECT_EQ(
      applyVirtualTableMapping("source_table", "api_user_123", "user37", "default raw user type", "API", ut, mappings),
      "bucket_208_416");
  EXPECT_EQ(ut, UserType::API);

  EXPECT_EQ(
      applyVirtualTableMapping("source_table", "other_user_123", "user6", "default raw user type", "API", ut, mappings),
      "source_table");
}

TEST(GcVirtualTableMapping, RawUserTypeMapsToTable) {
  std::vector<TestVirtualTableMapping> mappings{{"type_a_table", {"api_user_"}, 0, 0, "TYPE_A"},
                                                {"type_b_table", {"api_user_"}, 0, 0, "TYPE_B"}};

  UserType ut = UserType::UNKNOWN;
  EXPECT_EQ(applyVirtualTableMapping("source_table", "api_user_123", "default raw user", "TYPE_A", "API", ut, mappings),
            "type_a_table");
  EXPECT_EQ(ut, UserType::API);

  ut = UserType::UNKNOWN;
  EXPECT_EQ(applyVirtualTableMapping("source_table", "api_user_123", "default raw user", "TYPE_B", "API", ut, mappings),
            "type_b_table");
  EXPECT_EQ(ut, UserType::API);

  // not matched
  ut = UserType::UNKNOWN;
  EXPECT_EQ(applyVirtualTableMapping("source_table", "api_user_123", "default raw user", "WEB", "API", ut, mappings),
            "source_table");
  EXPECT_EQ(ut, UserType::API);
}

TEST(GcVirtualTableMapping, LaterRawUserIdBucketRuleWins) {
  std::vector<TestVirtualTableMapping> mappings{{"bucket_0_416", {"api_user_"}, 0, 416},
                                                {"bucket_0_208", {"api_user_"}, 0, 208}};

  UserType ut = UserType::UNKNOWN;
  auto table =
      applyVirtualTableMapping("source_table", "api_user_123", "user6", "default raw user type", "API", ut, mappings);

  EXPECT_EQ(table, "bucket_0_208");
  EXPECT_EQ(ut, UserType::API);
}

TEST(GcVirtualTableMapping, EndToEndWithEvictionRules) {
  // Virtual table mapping affects which GC budget rules apply.
  // Mapping: prefix "web_user_a" → vtable_a.
  // Rule on vtable_a (ratio=0.05, budget=500). Watermark on {"src", "vtable_a"} (budget=5000).
  // Blobs:
  //   api_user → src, API, 1000, age=100
  //   web_user_ → src, WEB, 1000, age=200
  //   web_user_a → vtable_a, WEB, 1000, age=300  (mapped!)
  // vtable_a budget=500 < 1000 for web_user_a → evicted.

  auto make = [](const std::string &key, const std::string &table, uint64_t size, int64_t age, UserType ut) {
    BlobEntry e;
    e.blobKey = kvcache::KvBlobKey(key, "", 0);
    e.table = table;
    e.physicalTable = table;
    e.size = size;
    e.evictAge = age;
    e.userType = ut;
    e.blobType = BlobType::BLOCK;
    return e;
  };

  std::vector<BlobEntry> blobs;
  blobs.push_back(make("api_user", "src", 1000, 100, UserType::API));
  blobs.push_back(make("web_no_suffix", "src", 1000, 200, UserType::WEB));
  blobs.push_back(make("web_mapped_A", "vtable_a", 1000, 300, UserType::WEB));

  GcRuleConfig vtableRule;
  vtableRule.set_tables({"vtable_a"});
  vtableRule.set_capacity_ratio(0.05);  // budget = 500 < 1000

  auto sim = simulateRuleEviction(blobs, 10000, {vtableRule}, 0.5, {"src", "vtable_a"});

  // vtable_a rule budget=500 < 1000 for web_mapped_A → evicted.
  ASSERT_EQ(sim.deletedKeys.size(), 1u);
  EXPECT_EQ(sim.deletedKeys[0], "web_mapped_A");
  EXPECT_EQ(sim.retainedSize["src"], 2000u);
}

// ===========================================================================
// dumpBlobChangesLog test — verify BlobChangeLog Parquet serialization
// ===========================================================================

TEST(TestBlobChangesLog, BasicSerialization) {
  const auto path = Path{"TestBlobChangesLog.BasicSerialization.parquet"};

  // Clean up any leftover from a previous run.
  boost::filesystem::remove(path);

  std::vector<BlobChangeLog> logs;

  // New blob.
  logs.push_back(BlobChangeLog{
      .blobKey = "key-new",
      .table = "aaa",
      .eventTime = UtcTime::fromMicroseconds(1'700'000'000'000'000),
      .size = 4096,
      .priority = 1,
      .accessCount = 3,
      .blobType = BlobType::BLOCK,
      .isEviction = false,
  });

  // Evicted blob.
  logs.push_back(BlobChangeLog{
      .blobKey = "key-evicted",
      .table = "aaa",
      .eventTime = UtcTime::fromMicroseconds(1'700'000'000'000'001),
      .size = 8192,
      .priority = 0,
      .accessCount = 1,
      .blobType = BlobType::STATE,
      .isEviction = true,
  });

  // Empty blob key (edge case).
  logs.push_back(BlobChangeLog{
      .blobKey = "",
      .table = "aaa",
      .eventTime = UtcTime{},
      .size = 0,
      .priority = 0,
      .accessCount = 2,
      .blobType = BlobType::BLOCK,
      .isEviction = false,
  });

  auto openRes = analytics::SerdeObjectWriter<BlobChangeLog>::open(path);
  ASSERT_NE(openRes, nullptr);

  auto writer = std::move(*openRes);
  for (const auto &log : logs) {
    writer << log;
    ASSERT_TRUE(writer) << "write failed for blobKey=" << log.blobKey;
  }

  writer.endRowGroup();
  ASSERT_TRUE(writer.ok());

  // Verify the file was created and is non-empty.
  EXPECT_TRUE(boost::filesystem::exists(path));
  EXPECT_GT(boost::filesystem::file_size(path), 0);

  // Cleanup.
  boost::filesystem::remove(path);
}

// ===========================================================================
// DeleteBoostPlan tests — backlog-proportional deletion throughput scaling
// ===========================================================================

TEST(DeleteBoostPlan, DisabledKeepsSerialDeletion) {
  GcDeleteBoostConfig config;
  config.set_enable(false);
  auto plan = DeleteBoostPlan::make(128, 200_GB, 100_GB, config);
  EXPECT_FALSE(plan.active);
  EXPECT_EQ(plan.batchSize, 128u);
  EXPECT_EQ(plan.concurrency, 1u);
}

TEST(DeleteBoostPlan, UnlimitedEvictBudgetNeverBoosts) {
  GcDeleteBoostConfig config;
  config.set_enable(true);
  auto plan = DeleteBoostPlan::make(128, 200_GB, 0, config);
  EXPECT_FALSE(plan.active);
  EXPECT_EQ(plan.concurrency, 1u);
}

TEST(DeleteBoostPlan, BacklogAtOrBelowLimitDoesNotBoost) {
  GcDeleteBoostConfig config;
  config.set_enable(true);
  EXPECT_FALSE(DeleteBoostPlan::make(128, 100_GB, 100_GB, config).active);
  EXPECT_FALSE(DeleteBoostPlan::make(128, 99_GB, 100_GB, config).active);
}

TEST(DeleteBoostPlan, BacklogAboveLimitScalesBatchAndConcurrency) {
  GcDeleteBoostConfig config;
  config.set_enable(true);
  config.set_max_concurrency(4);
  // 150GB of candidates against a 100GB budget is a 1.5x ratio, so the batch
  // grows by 1.5x instead of doubling.
  auto plan = DeleteBoostPlan::make(128, 150_GB, 100_GB, config);
  EXPECT_TRUE(plan.active);
  EXPECT_EQ(plan.batchSize, 192u);
  EXPECT_EQ(plan.concurrency, 4u);
  // Default evict_size_limit_multiplier doubles the per-round budget.
  EXPECT_EQ(plan.evictSizeLimitMultiplier, 2.0);
  EXPECT_EQ(plan.effectiveEvictSizeLimit(100_GB), 200_GB);
}

TEST(DeleteBoostPlan, BatchSizeGrowsGraduallyWithBacklog) {
  GcDeleteBoostConfig config;
  config.set_enable(true);
  // Batch size tracks the backlog ratio instead of doubling wave by wave.
  EXPECT_EQ(DeleteBoostPlan::make(100, 110_GB, 100_GB, config).batchSize, 110u);
  EXPECT_EQ(DeleteBoostPlan::make(100, 150_GB, 100_GB, config).batchSize, 150u);
  EXPECT_EQ(DeleteBoostPlan::make(100, 200_GB, 100_GB, config).batchSize, 200u);
  // Integer blobs floor the scaled size: a barely-over-budget backlog keeps the
  // base batch size rather than jumping to a doubled one.
  EXPECT_EQ(DeleteBoostPlan::make(20, 101_GB, 100_GB, config).batchSize, 20u);
}

TEST(DeleteBoostPlan, BatchRatioRespectsConfiguredCap) {
  GcDeleteBoostConfig config;
  config.set_enable(true);
  // Default cap: a 4x backlog deletes at most 2x the base batch size.
  EXPECT_DOUBLE_EQ(config.max_batch_ratio(), 2.0);
  auto plan = DeleteBoostPlan::make(100, 400_GB, 100_GB, config);
  EXPECT_TRUE(plan.active);
  EXPECT_DOUBLE_EQ(plan.maxBatchRatio, 2.0);
  EXPECT_EQ(plan.batchSize, 200u);

  // The cap is configurable and bounds the growth as well.
  ASSERT_TRUE(config.set_max_batch_ratio(1.5));
  auto cappedPlan = DeleteBoostPlan::make(100, 400_GB, 100_GB, config);
  EXPECT_TRUE(cappedPlan.active);
  EXPECT_DOUBLE_EQ(cappedPlan.maxBatchRatio, 1.5);
  EXPECT_EQ(cappedPlan.batchSize, 150u);
}

TEST(DeleteBoostPlan, EvictSizeLimitMultiplierScalesBudget) {
  GcDeleteBoostConfig config;
  config.set_enable(true);
  config.set_evict_size_limit_multiplier(3.5);
  auto plan = DeleteBoostPlan::make(128, 400_GB, 100_GB, config);
  EXPECT_TRUE(plan.active);
  EXPECT_EQ(plan.effectiveEvictSizeLimit(100_GB), 350_GB);
  // Unlimited budgets stay unlimited.
  EXPECT_EQ(plan.effectiveEvictSizeLimit(0), 0u);
}

TEST(DeleteBoostPlan, InactivePlanKeepsBaseEvictSizeLimit) {
  GcDeleteBoostConfig config;
  config.set_enable(true);
  auto plan = DeleteBoostPlan::make(128, 50_GB, 100_GB, config);
  EXPECT_FALSE(plan.active);
  EXPECT_EQ(plan.evictSizeLimitMultiplier, 1.0);
  EXPECT_EQ(plan.effectiveEvictSizeLimit(100_GB), 100_GB);
}

TEST(DeleteBoostPlan, EvictSizeLimitMultiplierOneKeepsBaseBudget) {
  GcDeleteBoostConfig config;
  config.set_enable(true);
  config.set_evict_size_limit_multiplier(1.0);
  auto plan = DeleteBoostPlan::make(128, 200_GB, 100_GB, config);
  EXPECT_TRUE(plan.active);
  EXPECT_EQ(plan.effectiveEvictSizeLimit(100_GB), 100_GB);
}

TEST(DeleteBoostPlan, ZeroBaseBatchSizeFloorsToOne) {
  GcDeleteBoostConfig config;
  config.set_enable(true);
  auto plan = DeleteBoostPlan::make(0, 200_GB, 100_GB, config);
  // The base floors to 1, then the capped 2x backlog ratio applies.
  EXPECT_EQ(plan.batchSize, 2u);
  EXPECT_TRUE(plan.active);
}

TEST(GcWorkerConfig, DeleteBoostSupportsHotUpdate) {
  GcWorkerConfig config;
  EXPECT_FALSE(config.gc_delete_boost().enable());

  auto update = config.update(std::string_view{R"(
[gc_delete_boost]
enable = true
max_batch_ratio = 1.5
max_concurrency = 8
evict_size_limit_multiplier = 3.0
)"},
                              /*isHotUpdate=*/true);
  ASSERT_TRUE(update.hasValue()) << (update.hasError() ? update.error().describe() : "");
  EXPECT_TRUE(config.gc_delete_boost().enable());
  EXPECT_DOUBLE_EQ(config.gc_delete_boost().max_batch_ratio(), 1.5);
  EXPECT_EQ(config.gc_delete_boost().max_concurrency(), 8u);
  EXPECT_EQ(config.gc_delete_boost().evict_size_limit_multiplier(), 3.0);

  // Non-positive bounds are rejected and must not change the accepted config.
  EXPECT_TRUE(
      config.update(std::string_view{"[gc_delete_boost]\nmax_concurrency = 0\n"}, /*isHotUpdate=*/true).hasError());
  EXPECT_EQ(config.gc_delete_boost().max_concurrency(), 8u);
  EXPECT_TRUE(
      config.update(std::string_view{"[gc_delete_boost]\nmax_batch_ratio = 0.5\n"}, /*isHotUpdate=*/true).hasError());
  EXPECT_DOUBLE_EQ(config.gc_delete_boost().max_batch_ratio(), 1.5);
  EXPECT_TRUE(config
                  .update(std::string_view{"[gc_delete_boost]\nevict_size_limit_multiplier = 0.5\n"},
                          /*isHotUpdate=*/true)
                  .hasError());
  EXPECT_EQ(config.gc_delete_boost().evict_size_limit_multiplier(), 3.0);
}

TEST(GcWorkerConfig, DeleteBatchWindowSupportsHotUpdate) {
  GcWorkerConfig config;
  EXPECT_TRUE(config.gc_delete_batch_window().enable());
  EXPECT_EQ(config.gc_delete_batch_window().start_time(), "00:00");
  EXPECT_EQ(config.gc_delete_batch_window().end_time(), "07:00");
  EXPECT_EQ(config.gc_delete_batch_window().multiplier(), 2u);

  auto update = config.update(std::string_view{R"(
[gc_delete_batch_window]
start_time = '22:30'
end_time = '24:00'
multiplier = 3
)"},
                              /*isHotUpdate=*/true);
  ASSERT_TRUE(update.hasValue()) << (update.hasError() ? update.error().describe() : "");
  EXPECT_EQ(config.gc_delete_batch_window().start_time(), "22:30");
  EXPECT_EQ(config.gc_delete_batch_window().end_time(), "24:00");
  EXPECT_EQ(config.gc_delete_batch_window().multiplier(), 3u);

  // Malformed or out-of-range clock times and a zero multiplier are rejected and
  // must not change the accepted config.
  for (const char *bad : {"[gc_delete_batch_window]\nstart_time = '24:00'\n",
                          "[gc_delete_batch_window]\nstart_time = '7:00'\n",
                          "[gc_delete_batch_window]\nstart_time = '07:60'\n",
                          "[gc_delete_batch_window]\nstart_time = ''\n",
                          "[gc_delete_batch_window]\nend_time = '25:00'\n",
                          "[gc_delete_batch_window]\nend_time = '24:01'\n",
                          "[gc_delete_batch_window]\nmultiplier = 0\n"}) {
    EXPECT_TRUE(config.update(std::string_view{bad}, /*isHotUpdate=*/true).hasError()) << bad;
  }
  EXPECT_EQ(config.gc_delete_batch_window().start_time(), "22:30");
  EXPECT_EQ(config.gc_delete_batch_window().end_time(), "24:00");
  EXPECT_EQ(config.gc_delete_batch_window().multiplier(), 3u);
}

// ===========================================================================
// DeleteBatchWindowPlan tests — time-of-day delete batch size
// ===========================================================================

/// Epoch of a local wall-clock time on 1970-01-01; the date only anchors the
/// conversion, so this maps hour/minute through the process's local time zone.
UtcTime localClock(uint32_t hour, uint32_t minute = 0) {
  std::tm tm{};
  tm.tm_year = 70;  // 1970
  tm.tm_mon = 0;
  tm.tm_mday = 1;
  tm.tm_hour = static_cast<int>(hour);
  tm.tm_min = static_cast<int>(minute);
  tm.tm_isdst = -1;
  return UtcTime::fromSeconds(static_cast<int64_t>(std::mktime(&tm)));
}

TEST(DeleteBatchWindowPlan, ClockTimeParsing) {
  EXPECT_EQ(parseClockMinute("00:00"), 0u);
  EXPECT_EQ(parseClockMinute("07:30"), 450u);
  EXPECT_EQ(parseClockMinute("23:59"), 1439u);
  EXPECT_EQ(parseClockMinute("24:00", /*allowEndOfDay=*/true), 1440u);
  EXPECT_FALSE(parseClockMinute("24:00").has_value());
  EXPECT_FALSE(parseClockMinute("24:01", /*allowEndOfDay=*/true).has_value());
  EXPECT_FALSE(parseClockMinute("7:00", /*allowEndOfDay=*/true).has_value());
  EXPECT_FALSE(parseClockMinute("07:60", /*allowEndOfDay=*/true).has_value());
  EXPECT_FALSE(parseClockMinute("07-00", /*allowEndOfDay=*/true).has_value());
  EXPECT_FALSE(parseClockMinute("", /*allowEndOfDay=*/true).has_value());
}

TEST(DeleteBatchWindowPlan, DisabledNeverApplies) {
  GcDeleteBatchWindowConfig config;
  config.set_enable(false);
  auto plan = DeleteBatchWindowPlan::make(localClock(3), config);
  EXPECT_FALSE(plan.active);
  EXPECT_EQ(plan.multiplier, 1u);
  EXPECT_EQ(plan.effectiveBatchSize(128), 128u);
}

TEST(DeleteBatchWindowPlan, DefaultWindowIsLocalMidnightToSeven) {
  GcDeleteBatchWindowConfig config;
  ASSERT_EQ(config.start_time(), "00:00");
  ASSERT_EQ(config.end_time(), "07:00");

  EXPECT_TRUE(DeleteBatchWindowPlan::make(localClock(0), config).active);  // inclusive start
  EXPECT_TRUE(DeleteBatchWindowPlan::make(localClock(0, 59), config).active);
  EXPECT_TRUE(DeleteBatchWindowPlan::make(localClock(6, 59), config).active);
  EXPECT_FALSE(DeleteBatchWindowPlan::make(localClock(7), config).active);  // exclusive end
  EXPECT_FALSE(DeleteBatchWindowPlan::make(localClock(7, 30), config).active);
  EXPECT_FALSE(DeleteBatchWindowPlan::make(localClock(12), config).active);
  EXPECT_FALSE(DeleteBatchWindowPlan::make(localClock(23, 59), config).active);
}

TEST(DeleteBatchWindowPlan, WindowIsConfigurableAndUsesLocalTime) {
  GcDeleteBatchWindowConfig config;
  config.set_start_time("22:30");
  config.set_end_time("23:15");
  EXPECT_FALSE(DeleteBatchWindowPlan::make(localClock(22, 29), config).active);
  EXPECT_TRUE(DeleteBatchWindowPlan::make(localClock(22, 30), config).active);
  EXPECT_TRUE(DeleteBatchWindowPlan::make(localClock(23, 14), config).active);
  EXPECT_FALSE(DeleteBatchWindowPlan::make(localClock(23, 15), config).active);
  // The rule must read the process's local clock: epoch 0 falls inside a window
  // that starts at its local hour, whatever the UTC offset happens to be.
  auto local = fmt::localtime(static_cast<std::time_t>(0));
  auto localHour = static_cast<uint32_t>(local.tm_hour);
  GcDeleteBatchWindowConfig epochZeroWindow;
  epochZeroWindow.set_start_time(fmt::format("{:02d}:00", localHour));
  epochZeroWindow.set_end_time(localHour == 23 ? std::string{"24:00"} : fmt::format("{:02d}:00", localHour + 1));
  EXPECT_TRUE(DeleteBatchWindowPlan::make(UtcTime::fromSeconds(0), epochZeroWindow).active);
}

TEST(DeleteBatchWindowPlan, WrapsOverMidnight) {
  GcDeleteBatchWindowConfig config;
  config.set_start_time("22:00");
  config.set_end_time("06:00");
  EXPECT_FALSE(DeleteBatchWindowPlan::make(localClock(21, 59), config).active);
  EXPECT_TRUE(DeleteBatchWindowPlan::make(localClock(22), config).active);
  EXPECT_TRUE(DeleteBatchWindowPlan::make(localClock(23, 59), config).active);
  EXPECT_TRUE(DeleteBatchWindowPlan::make(localClock(0), config).active);
  EXPECT_TRUE(DeleteBatchWindowPlan::make(localClock(5, 59), config).active);
  EXPECT_FALSE(DeleteBatchWindowPlan::make(localClock(6), config).active);
}

TEST(DeleteBatchWindowPlan, EndOfDayAndEmptyWindow) {
  GcDeleteBatchWindowConfig config;
  config.set_start_time("22:00");
  config.set_end_time("24:00");
  EXPECT_TRUE(DeleteBatchWindowPlan::make(localClock(23, 59), config).active);
  EXPECT_FALSE(DeleteBatchWindowPlan::make(localClock(0), config).active);

  // Equal start and end make an empty window that is never active.
  config.set_start_time("05:00");
  config.set_end_time("05:00");
  EXPECT_FALSE(DeleteBatchWindowPlan::make(localClock(5), config).active);
  EXPECT_FALSE(DeleteBatchWindowPlan::make(localClock(22), config).active);

  // "00:00" to "24:00" covers the whole day.
  config.set_start_time("00:00");
  config.set_end_time("24:00");
  EXPECT_TRUE(DeleteBatchWindowPlan::make(localClock(0), config).active);
  EXPECT_TRUE(DeleteBatchWindowPlan::make(localClock(12), config).active);
  EXPECT_TRUE(DeleteBatchWindowPlan::make(localClock(23, 59), config).active);
}

TEST(DeleteBatchWindowPlan, MultiplierScalesBaseBatchSize) {
  GcDeleteBatchWindowConfig config;
  config.set_multiplier(4);
  auto plan = DeleteBatchWindowPlan::make(localClock(3), config);
  ASSERT_TRUE(plan.active);
  EXPECT_EQ(plan.multiplier, 4u);
  EXPECT_EQ(plan.effectiveBatchSize(128), 512u);
  EXPECT_EQ(plan.effectiveBatchSize(0), 1u);  // a zero base is still floored to one
  EXPECT_EQ(plan.effectiveBatchSize(std::numeric_limits<uint32_t>::max()), std::numeric_limits<uint32_t>::max());

  auto outside = DeleteBatchWindowPlan::make(localClock(12), config);
  ASSERT_FALSE(outside.active);
  EXPECT_EQ(outside.effectiveBatchSize(128), 128u);
}

}  // namespace
}  // namespace hf3fs::gc_worker::server
