#include <folly/experimental/coro/BlockingWait.h>
#include <gtest/gtest.h>

#include "client/blob_kv/BlobKVConfig.h"
#include "client/blob_kv/TableStats.h"
#include "client/blob_kv/maintenance/ReclaimQueue.h"
#include "client/blob_kv/maintenance/ServiceConfig.h"
#include "client/blob_kv/maintenance/ServiceSchedule.h"
#include "client/blob_kv/maintenance/StatsJournal.h"
#include "client/blob_kv/maintenance/TableDirectory.h"

namespace hf3fs::testing {

TEST(BlobKvMaintenanceConfig, LegacyKeysDoNotChangeActiveAgeLimits) {
  blob_kv::ClientConfig config;
  EXPECT_TRUE(config.atomicallyUpdate(std::string_view(R"(pending_scan_interval_s = 1
gc_grace_period_s = 1
)"),
                                      /*isHotUpdate=*/false));
  EXPECT_EQ(config.pending_timeout_s(), 600u);
  EXPECT_EQ(config.gc_scan_interval_s(), 1800u);
  EXPECT_EQ(config.max_timeout_us(), (5_min).asUs().count());
}

TEST(BlobKvMaintenanceConfig, BoundedBatchesAndHotScheduling) {
  blob_kv::maintenance::ServiceConfig config;
  EXPECT_EQ(config.pending().interval(), 10_s);
  EXPECT_EQ(config.candidate().interval(), 30_s);
  EXPECT_EQ(config.candidate().reclaim_sweep_interval(), 6_h);
  EXPECT_EQ(blob_kv::maintenance::loopSchedule(config, blob_kv::maintenance::MaintenanceLoop::kReclaim).interval, 6_h);
  EXPECT_EQ(config.compaction().interval(), 30_s);
  EXPECT_EQ(config.stats().interval(), 1_h);
  EXPECT_TRUE(config.reclaim());
  EXPECT_EQ(config.pending().concurrency(), 64u);
  EXPECT_EQ(config.candidate().concurrency(), 64u);
  EXPECT_EQ(config.compaction().concurrency(), 32u);
  EXPECT_EQ(config.stats().concurrency(), 16u);
  EXPECT_EQ(config.pages_per_chain(), 8u);
  EXPECT_EQ(config.candidate().pages_per_chain(), 1u);
  EXPECT_TRUE(config.atomicallyUpdate(std::string_view(R"(tables = ["bench"]
batch_timeout = "2min"
pages_per_chain = 4
[candidate]
pages_per_chain = 2
[compaction]
interval = "60s"
)"),
                                      /*isHotUpdate=*/false));
  EXPECT_EQ(config.pages_per_chain(), 4u);
  EXPECT_EQ(config.candidate().pages_per_chain(), 2u);
  EXPECT_EQ(config.compaction().interval(), 60_s);
  EXPECT_FALSE(config.atomicallyUpdate(std::string_view("batch_timeout = \"6min\""), /*isHotUpdate=*/false));
  EXPECT_FALSE(config.atomicallyUpdate(std::string_view("pages_per_chain = 0"), /*isHotUpdate=*/false));
  EXPECT_FALSE(config.atomicallyUpdate(std::string_view("candidate.pages_per_chain = 0"), /*isHotUpdate=*/false));
  EXPECT_FALSE(
      config.atomicallyUpdate(std::string_view("candidate.reclaim_sweep_interval = \"0s\""), /*isHotUpdate=*/true));
  EXPECT_TRUE(
      config.atomicallyUpdate(std::string_view("candidate.reclaim_sweep_interval = \"12h\""), /*isHotUpdate=*/true));
  EXPECT_EQ(blob_kv::maintenance::loopSchedule(config, blob_kv::maintenance::MaintenanceLoop::kReclaim).interval, 12_h);
  EXPECT_FALSE(config.atomicallyUpdate(std::string_view("pending.concurrency = 0"), /*isHotUpdate=*/false));
  EXPECT_FALSE(config.atomicallyUpdate(std::string_view("threads = 4"), /*isHotUpdate=*/true));
  // Loop settings live in their sections only.
  EXPECT_FALSE(config.atomicallyUpdate(std::string_view("candidate_interval = \"0s\""), /*isHotUpdate=*/false));
  EXPECT_TRUE(config.atomicallyUpdate(std::string_view(R"(reclaim = false
candidate.interval = "0s"
compaction.interval = "0s"
)"),
                                      /*isHotUpdate=*/false));
  EXPECT_EQ(config.candidate().interval(), 0_s);
  EXPECT_EQ(config.compaction().interval(), 0_s);
  EXPECT_FALSE(config.reclaim());
}

TEST(BlobKvMaintenanceConfig, LeakSweepIntervalFollowsMeasuredLeaks) {
  using namespace blob_kv::maintenance;
  ServiceConfig config;
  EXPECT_EQ(config.leak_sweep().interval(), 7_d);
  EXPECT_EQ(config.leak_sweep().min_age(), 1_d);
  EXPECT_EQ(config.pending().settle_unclosed_after(), 30_min);
  // At most 1 in 10000 entries retired: the wait doubles, up to 30 days; more halves it, down to a day.
  EXPECT_EQ(nextLeakSweepInterval(config.leak_sweep(), 7_d, 10'000, 1, 0), 14_d);
  EXPECT_EQ(nextLeakSweepInterval(config.leak_sweep(), 20_d, 10'000, 0, 0), 30_d);
  EXPECT_EQ(nextLeakSweepInterval(config.leak_sweep(), 7_d, 10'000, 2, 0), Duration(std::chrono::hours(84)));
  EXPECT_EQ(nextLeakSweepInterval(config.leak_sweep(), 36_h, 10'000, 2, 0), 1_d);
  // A sweep that checked nothing (a new table's chunks are too young) is no evidence: the wait stays.
  EXPECT_EQ(nextLeakSweepInterval(config.leak_sweep(), 7_d, 0, 0, 0), 7_d);
  // Unchecked chunks may hold leaks: a clean sweep with errors keeps the wait; a leaky one still halves it.
  EXPECT_EQ(nextLeakSweepInterval(config.leak_sweep(), 7_d, 10'000, 1, 3), 7_d);
  EXPECT_EQ(nextLeakSweepInterval(config.leak_sweep(), 7_d, 10'000, 2, 3), Duration(std::chrono::hours(84)));
  EXPECT_FALSE(config.atomicallyUpdate(std::string_view("leak_sweep.clean_ratio = 1.5"), /*isHotUpdate=*/true));
  EXPECT_FALSE(config.atomicallyUpdate(std::string_view("leak_sweep.concurrency = 0"), /*isHotUpdate=*/true));
}

TEST(BlobKvMaintenanceConfig, StatsScansFollowTableKindAgeAndPendings) {
  using namespace blob_kv;
  using namespace blob_kv::maintenance;
  ServiceConfig config;
  EXPECT_EQ(config.stats().slow_scan_threshold(), 5_min);
  EXPECT_EQ(config.stats().slow_scan_interval(), 2_h);
  EXPECT_EQ(config.stats().calibrate_interval(), 2_d);
  EXPECT_EQ(config.stats().max_interval(), 7_d);
  EXPECT_EQ(config.stats().first_scan_after(), 1_h);
  EXPECT_EQ(config.stats().sample_above_keys(), 5'000'000'000u);
  EXPECT_EQ(config.stats().sample_above_meta_bytes(), Size(64_GB));
  EXPECT_EQ(config.stats().sample_every(), 64u);
  EXPECT_TRUE(
      config.atomicallyUpdate(std::string_view("stats.sample_above_meta_bytes = \"128GB\""), /*isHotUpdate=*/true));
  EXPECT_EQ(config.stats().sample_above_meta_bytes(), Size(128_GB));
  EXPECT_FALSE(config.atomicallyUpdate(std::string_view("stats.sample_every = 0"), /*isHotUpdate=*/true));
  // The loop runs while either kind of table scans.
  EXPECT_EQ(loopSchedule(config, MaintenanceLoop::kStats).interval, 2_d);

  const int64_t hourUs = (1_h).asUs().count();
  const int64_t now = 1000 * hourUs;
  const uint64_t createdAt = 100 * hourUs;
  // A scan that completed `ago` before now and took `took`.
  const auto scanned = [&](Duration ago, Duration took) {
    const int64_t completed = now - ago.asUs().count();
    return std::optional<TableStatsRecord>(
        TableStatsRecord{.startedAtUs = completed - took.asUs().count(), .completedAtUs = completed});
  };
  const auto due = [&](bool journaled, const std::optional<TableStatsRecord> &stored, bool changed) {
    return shouldScanStats(config.stats(), journaled, stored, createdAt, changed, UtcTime::fromMicroseconds(now));
  };
  // No statistics record: scan at once.
  EXPECT_TRUE(due(false, std::nullopt, false));
  EXPECT_TRUE(due(true, std::nullopt, false));
  // A table without a journal: hourly while it sees Pendings, two-hourly once its scans are slow, weekly when idle.
  EXPECT_FALSE(due(false, scanned(59_min, 1_min), true));
  EXPECT_TRUE(due(false, scanned(1_h, 1_min), true));
  EXPECT_FALSE(due(false, scanned(1_h, 6_min), true));
  EXPECT_TRUE(due(false, scanned(2_h, 6_min), true));
  EXPECT_FALSE(due(false, scanned(6_d, 1_min), false));
  EXPECT_TRUE(due(false, scanned(7_d, 1_min), false));
  // A journaled table calibrates every two days while it sees Pendings, also weekly when idle; slowness does not
  // matter.
  EXPECT_FALSE(due(true, scanned(47_h, 1_h), true));
  EXPECT_TRUE(due(true, scanned(2_d, 1_h), true));
  EXPECT_FALSE(due(true, scanned(6_d, 1_min), false));
  EXPECT_TRUE(due(true, scanned(7_d, 1_min), false));
  // A journaled table still at its creation's zero counts calibrates first an hour after its creation.
  const TableStatsRecord creation{.startedAtUs = int64_t(createdAt), .completedAtUs = int64_t(createdAt)};
  const auto afterCreation = [&](int64_t us) { return UtcTime::fromMicroseconds(int64_t(createdAt) + us); };
  EXPECT_TRUE(shouldScanStats(config.stats(), true, creation, createdAt, false, afterCreation(hourUs)));
  EXPECT_FALSE(shouldScanStats(config.stats(), true, creation, createdAt, true, afterCreation(hourUs - 1)));
  // The idle limit applies on its own, also below a table's interval.
  ASSERT_TRUE(config.atomicallyUpdate(std::string_view("stats.max_interval = \"1day\""), /*isHotUpdate=*/true));
  EXPECT_TRUE(due(true, scanned(36_h, 1_min), false));
  // Zero disables scans of that kind of table, even without a record.
  ASSERT_TRUE(config.atomicallyUpdate(std::string_view("stats.interval = \"0s\""), /*isHotUpdate=*/true));
  EXPECT_FALSE(due(false, std::nullopt, true));
  EXPECT_TRUE(due(true, std::nullopt, true));
}

TEST(BlobKvMaintenanceConfig, IdleTablesSkipUntilActivityOrMaxSkip) {
  using namespace blob_kv::maintenance;
  ServiceConfig config;
  EXPECT_EQ(config.pending().idle_interval(), 1_min);
  EXPECT_EQ(config.idle_table_max_skip(), 1_d);
  EXPECT_FALSE(config.atomicallyUpdate(std::string_view("pending.idle_interval = \"-1s\""), /*isHotUpdate=*/true));
  EXPECT_FALSE(config.atomicallyUpdate(std::string_view("idle_table_max_skip = \"-1s\""), /*isHotUpdate=*/true));

  // A table whose last Pending round listed nothing waits a minute, or pending.interval if that is longer.
  EXPECT_EQ(pendingRoundInterval(config.pending(), false), 10_s);
  EXPECT_EQ(pendingRoundInterval(config.pending(), true), 1_min);
  ASSERT_TRUE(config.atomicallyUpdate(std::string_view("pending.interval = \"2min\""), /*isHotUpdate=*/true));
  EXPECT_EQ(pendingRoundInterval(config.pending(), true), 2_min);
  ASSERT_TRUE(config.atomicallyUpdate(std::string_view("pending.interval = \"0s\""), /*isHotUpdate=*/true));
  EXPECT_EQ(pendingRoundInterval(config.pending(), true), 0_s);  // Still disabled.

  const auto hour = std::chrono::hours(1);
  const auto tick = std::chrono::microseconds(1);
  const SteadyClock::time_point now{1000 * hour};
  const EmptyRound empty{.startedAt = now - 2 * hour, .completedAt = now - hour};
  // Without a Pending loop nothing is watched: every table runs.
  EXPECT_FALSE(skipIdleTable(config, empty, std::nullopt, now));
  ASSERT_TRUE(config.atomicallyUpdate(std::string_view("pending.interval = \"10s\""), /*isHotUpdate=*/true));
  // The last round listed Candidates, or none completed since the start: run.
  EXPECT_FALSE(skipIdleTable(config, std::nullopt, std::nullopt, now));
  // An empty round with nothing seen since it started: skip.
  EXPECT_TRUE(skipIdleTable(config, empty, std::nullopt, now));
  EXPECT_TRUE(skipIdleTable(config, empty, empty.startedAt - tick, now));
  // Pendings seen or Candidates written since it started, even while it ran: run.
  EXPECT_FALSE(skipIdleTable(config, empty, empty.startedAt, now));
  EXPECT_FALSE(skipIdleTable(config, empty, now, now));
  // A day after the empty round completed the table runs anyway.
  EXPECT_TRUE(skipIdleTable(config, empty, std::nullopt, empty.completedAt + 24 * hour - tick));
  EXPECT_FALSE(skipIdleTable(config, empty, std::nullopt, empty.completedAt + 24 * hour));
  ASSERT_TRUE(config.atomicallyUpdate(std::string_view("idle_table_max_skip = \"0s\""), /*isHotUpdate=*/true));
  EXPECT_FALSE(skipIdleTable(config, empty, std::nullopt, now));

  // A non-empty round that deferred every Candidate skips the table until `dueUs`, a Candidate write since that round
  // started, or `idle_table_max_skip`.
  ASSERT_TRUE(config.atomicallyUpdate(std::string_view("idle_table_max_skip = \"1day\""), /*isHotUpdate=*/true));
  const uint64_t nowUs = 5'000'000'000;
  const DeferredRound deferred{.startedAt = empty.startedAt, .completedAt = empty.completedAt, .dueUs = nowUs + 1};
  EXPECT_FALSE(skipUntilDue(config, std::nullopt, std::nullopt, now, nowUs));
  EXPECT_TRUE(skipUntilDue(config, deferred, std::nullopt, now, nowUs));
  EXPECT_TRUE(skipUntilDue(config, deferred, deferred.startedAt - tick, now, nowUs));
  EXPECT_FALSE(skipUntilDue(config, deferred, deferred.startedAt, now, nowUs));
  EXPECT_FALSE(skipUntilDue(config, deferred, std::nullopt, now, nowUs + 1));  // Earliest Candidate is now due.
  DeferredRound onWriteOnly = deferred;
  onWriteOnly.dueUs.reset();
  EXPECT_TRUE(skipUntilDue(config, onWriteOnly, std::nullopt, now, nowUs + 1'000'000'000));
  EXPECT_FALSE(skipUntilDue(config, onWriteOnly, std::nullopt, onWriteOnly.completedAt + 24 * hour, nowUs));
  ASSERT_TRUE(config.atomicallyUpdate(std::string_view("idle_table_max_skip = \"0s\""), /*isHotUpdate=*/true));
  EXPECT_FALSE(skipUntilDue(config, onWriteOnly, std::nullopt, now, nowUs));

  // Listing Pendings wakes empty-table skipping (`lastActivity`) without waking `skipUntilDue`
  // (`lastCandidatesWritten`).
  TableActivity activity;
  const Uuid table = Uuid::random();
  EXPECT_FALSE(activity.lastActivity(table).has_value());
  EXPECT_FALSE(activity.lastCandidatesWritten(table).has_value());
  activity.notePending(table);
  EXPECT_TRUE(activity.lastActivity(table).has_value());
  EXPECT_FALSE(activity.lastCandidatesWritten(table).has_value());
  activity.noteCandidates(table);
  EXPECT_TRUE(activity.lastCandidatesWritten(table).has_value());
}

TEST(BlobKvMaintenanceConfig, ReclaimQueueOrdersCapsAndRetains) {
  using namespace blob_kv;
  using namespace blob_kv::maintenance;
  const Uuid tableA = Uuid::random(), tableB = Uuid::random();
  const auto idA1 = makeCandidateChunkId(tableA, Uuid::random());
  const auto idA2 = makeCandidateChunkId(tableA, Uuid::random());
  const auto idB1 = makeCandidateChunkId(tableB, Uuid::random());
  const auto idOverflow = makeCandidateChunkId(tableA, Uuid::random());
  ReclaimQueue queue(/*maxEntries=*/3);
  const uint64_t t0 = 1'000'000'000;
  const uint64_t graceUs = static_cast<uint64_t>((10_min).asUs().count());

  const std::array batchA{ReclaimCandidateHint{idA1, t0}, ReclaimCandidateHint{idA2, t0 + 100}};
  const std::array batchB{ReclaimCandidateHint{idB1, t0 + 50}};
  const std::array overflow{ReclaimCandidateHint{idOverflow, t0 + 200}};
  queue.push(tableA, batchA, 10_min);
  queue.push(tableB, batchB, 10_min);
  queue.push(tableA, overflow, 10_min);
  EXPECT_EQ(queue.size(), 3u);
  EXPECT_EQ(queue.droppedCount(), 1u);

  EXPECT_FALSE(queue.popDue(t0 + graceUs - 1, 10).has_value());
  auto due1 = queue.popDue(t0 + graceUs, 10);
  ASSERT_TRUE(due1.has_value());
  EXPECT_EQ(due1->table, tableA);
  ASSERT_EQ(due1->candidateIds.size(), 1u);
  EXPECT_EQ(due1->candidateIds[0], idA1);

  // tableA's next entry (t0+100) is not due yet, but tableB's (t0+50) is not blocked by tableA.
  auto dueB = queue.popDue(t0 + 50 + graceUs, 10);
  ASSERT_TRUE(dueB.has_value());
  EXPECT_EQ(dueB->table, tableB);
  ASSERT_EQ(dueB->candidateIds.size(), 1u);
  EXPECT_EQ(dueB->candidateIds[0], idB1);

  // Push another entry for tableB and verify retain drops unmaintained tables in O(num_tables).
  queue.push(tableB, batchB, 10_min);
  EXPECT_EQ(queue.size(), 2u);
  queue.retain(folly::F14FastSet<Uuid>{tableA});
  EXPECT_EQ(queue.size(), 1u);

  auto due2 = queue.popDue(t0 + 100 + graceUs, 10);
  ASSERT_TRUE(due2.has_value());
  EXPECT_EQ(due2->table, tableA);
  ASSERT_EQ(due2->candidateIds.size(), 1u);
  EXPECT_EQ(due2->candidateIds[0], idA2);
  EXPECT_EQ(queue.size(), 0u);
}

TEST(BlobKvMaintenanceConfig, StatsJournalKeepsFailedMergesForTheNext) {
  using namespace blob_kv;
  using namespace blob_kv::maintenance;
  const TableRecord hot{.id = Uuid::random(), .name = "hot", .features = TableFeatures::defaultForNewTable()};
  TableRecord cold{.id = Uuid::random(), .name = "cold", .features = TableFeatures::defaultForNewTable()};
  cold.features.add(TableFeatures::kInlineValues);
  folly::F14FastMap<Uuid, TableStatsDelta> stored;
  folly::F14FastMap<Uuid, TableFeatures> mergedFeatures;
  size_t merges = 0;
  bool conflict = true;
  StatsJournalBuffer journal(
      [&](Uuid table, const TableFeatures &features, const TableStatsDelta &delta) -> CoTryTask<void> {
        ++merges;
        if (table == hot.id && conflict) co_return makeError(StorageClientCode::kChunkETagMismatch);
        mergedFeatures[table] = features;
        stored[table] += delta;
        co_return Void{};
      });
  const auto mergeAll = [&] {
    merges = 0;
    return folly::coro::blockingWait(journal.mergeAll());
  };
  journal.add(hot, {.liveKeys = 2, .logicalBytes = 10});
  journal.add(hot, {.liveKeys = -1});
  journal.add(cold, {.hddBlobs = 1});
  journal.add(cold, {});
  // The busy table's merge conflicts: it keeps its changes, the other table's are merged.
  EXPECT_EQ(mergeAll(), 1);
  EXPECT_EQ(merges, 2);
  EXPECT_EQ(stored[cold.id].hddBlobs, 1);
  EXPECT_TRUE(mergedFeatures[cold.id].has(TableFeatures::kInlineValues));
  EXPECT_FALSE(stored.contains(hot.id));
  // Changes added meanwhile join the kept ones; the next merge takes them all, once, and nothing of the merged table.
  journal.add(hot, {.liveKeys = 5});
  conflict = false;
  EXPECT_EQ(mergeAll(), 0);
  EXPECT_EQ(merges, 1);
  EXPECT_EQ(stored[hot.id].liveKeys, 6);
  EXPECT_EQ(stored[hot.id].logicalBytes, 10);
  EXPECT_FALSE(mergedFeatures[hot.id].has(TableFeatures::kInlineValues));
  EXPECT_EQ(stored[cold.id].hddBlobs, 1);
  // Nothing is held any more.
  EXPECT_EQ(mergeAll(), 0);
  EXPECT_EQ(merges, 0);
  // A scan replaced the counts: the held changes are already in them, and are not merged.
  journal.add(hot, {.liveKeys = 1});
  journal.discard(hot.id);
  EXPECT_EQ(mergeAll(), 0);
  EXPECT_EQ(merges, 0);
  EXPECT_EQ(stored[hot.id].liveKeys, 6);
}

TEST(BlobKvMaintenanceConfig, TableModeFollowsTheStatsRecord) {
  using namespace blob_kv;
  using namespace blob_kv::maintenance;
  const TableRecord table{.id = Uuid::random(), .name = "t"};
  const TableStatsRecord scanned{.startedAtUs = 1, .completedAtUs = 2};
  TableStatsRecord journaled = scanned;
  journaled.journal = TableStatsJournal{};
  const auto error = [](auto code) { return Result<TableStatsRecord>(makeError(code)); };

  // A record with a journal, one without, or none at all.
  auto classified = classifyTable(table, nullptr, journaled);
  EXPECT_EQ(classified.table.mode, TableMode::kJournaled);
  ASSERT_TRUE(classified.table.stats);
  EXPECT_FALSE(classified.undecodable || classified.readFailed || classified.journalLost);
  const MaintainedTable wasJournaled = classified.table;
  classified = classifyTable(table, nullptr, scanned);
  EXPECT_EQ(classified.table.mode, TableMode::kScanned);
  EXPECT_FALSE(classified.undecodable || classified.readFailed || classified.journalLost);
  classified = classifyTable(table, nullptr, error(StorageClientCode::kChunkNotFound));
  EXPECT_EQ(classified.table.mode, TableMode::kScanned);
  EXPECT_FALSE(classified.table.stats);
  EXPECT_FALSE(classified.undecodable || classified.readFailed || classified.journalLost);

  // An undecodable record: scanned, so the Stats scan replaces it.
  classified = classifyTable(table, nullptr, error(StatusCode::kDataCorruption));
  EXPECT_EQ(classified.table.mode, TableMode::kScanned);
  EXPECT_TRUE(classified.undecodable);
  EXPECT_FALSE(classified.readFailed);

  // A failed read keeps the previous classification, or leaves the mode unknown without one.
  classified = classifyTable(table, nullptr, error(StorageClientCode::kTimeout));
  EXPECT_EQ(classified.table.mode, TableMode::kUnknown);
  EXPECT_TRUE(classified.readFailed);
  const MaintainedTable unknown = classified.table;
  classified = classifyTable(table, &unknown, error(StorageClientCode::kTimeout));
  EXPECT_EQ(classified.table.mode, TableMode::kUnknown);
  classified = classifyTable(table, &wasJournaled, error(StorageClientCode::kTimeout));
  EXPECT_EQ(classified.table.mode, TableMode::kJournaled);
  ASSERT_TRUE(classified.table.stats);
  EXPECT_TRUE(classified.table.stats->journal);
  EXPECT_TRUE(classified.readFailed);
  EXPECT_FALSE(classified.journalLost);

  // A journal that disappears, written back without one or undecodable, is reported; the table runs scanned.
  classified = classifyTable(table, &wasJournaled, scanned);
  EXPECT_EQ(classified.table.mode, TableMode::kScanned);
  EXPECT_TRUE(classified.journalLost);
  classified = classifyTable(table, &wasJournaled, error(StatusCode::kDataCorruption));
  EXPECT_EQ(classified.table.mode, TableMode::kScanned);
  EXPECT_TRUE(classified.undecodable);
  EXPECT_TRUE(classified.journalLost);
  classified = classifyTable(table, &wasJournaled, journaled);
  EXPECT_FALSE(classified.journalLost);

  // A Catalog snapshot expires well within kMinDeleteRetention so prolonged discovery outages cannot keep scheduling
  // steps on a deleted table into its purge window.
  ServiceConfig config;
  EXPECT_LT(Duration(kMaxCatalogSnapshotAge) + config.batch_timeout(), kMinDeleteRetention);
  const auto discoveredAt = SteadyClock::now();
  DiscoveredTables snapshot{.discoveredAt = discoveredAt};
  EXPECT_TRUE(snapshot.fresh(discoveredAt + kMaxCatalogSnapshotAge));
  EXPECT_FALSE(snapshot.fresh(discoveredAt + kMaxCatalogSnapshotAge + std::chrono::microseconds(1)));
}

TEST(BlobKvMaintenanceConfig, HotUpdateAppliesToNextStepSnapshot) {
  using namespace blob_kv::maintenance;
  ServiceConfig config;
  const auto oldStep = config.clone();
  ASSERT_TRUE(config.atomicallyUpdate(std::string_view(R"(tables = ["bench"]
page_size = 128
pages_per_chain = 4
batch_timeout = "2min"
compact_utilization_percent = 75
reclaim = false
[pending]
interval = "20s"
concurrency = 128
[candidate]
interval = "40s"
concurrency = 768
pages_per_chain = 2
[compaction]
interval = "1min"
concurrency = 512
window_bytes = "128MB"
[stats]
interval = "2h"
calibrate_interval = "1h"
concurrency = 32
)"),
                                      /*isHotUpdate=*/true));
  const auto newStep = config.clone();
  EXPECT_EQ(loopSchedule(oldStep, MaintenanceLoop::kCompaction).concurrency, 32u);
  EXPECT_EQ(loopSchedule(newStep, MaintenanceLoop::kCompaction).concurrency, 512u);
  EXPECT_EQ(loopSchedule(newStep, MaintenanceLoop::kCompaction).interval, 1_min);
  EXPECT_EQ(newStep.tables(), (std::vector<std::string>{"bench"}));
  EXPECT_EQ(newStep.page_size(), 128u);
  EXPECT_EQ(newStep.pages_per_chain(), 4u);
  EXPECT_EQ(newStep.candidate().pages_per_chain(), 2u);
  EXPECT_EQ(newStep.batch_timeout(), 2_min);
  EXPECT_EQ(newStep.compact_utilization_percent(), 75u);
  EXPECT_EQ(newStep.compaction().window_bytes(), 128_MB);
  EXPECT_EQ(loopSchedule(newStep, MaintenanceLoop::kPending).concurrency, 128u);
  EXPECT_EQ(loopSchedule(newStep, MaintenanceLoop::kStats).interval, 2_h);
  EXPECT_FALSE(loopSchedule(newStep, MaintenanceLoop::kReclaim).enabled());
  EXPECT_TRUE(oldStep.reclaim());
  EXPECT_FALSE(newStep.reclaim());
  EXPECT_FALSE(config.atomicallyUpdate(std::string_view("compaction.concurrency = 0"), true));
  EXPECT_EQ(config.compaction().concurrency(), 512u);
  EXPECT_FALSE(config.atomicallyUpdate(std::string_view("threads = 4"), true));
}

TEST(BlobKvMaintenanceConfig, HotPauseAndResumeAllLoops) {
  using namespace blob_kv::maintenance;
  ServiceConfig config;
  ASSERT_TRUE(config.atomicallyUpdate(std::string_view(R"(pending.interval = "0s"
candidate.interval = "0s"
compaction.interval = "0s"
stats.interval = "0s"
stats.calibrate_interval = "0s"
leak_sweep.interval = "0s"
purge.interval = "0s"
)"),
                                      true));
  using enum MaintenanceLoop;
  for (MaintenanceLoop loop : {kPending, kCandidate, kReclaim, kCompaction, kStats, kLeakSweep, kPurge}) {
    EXPECT_FALSE(loopSchedule(config, loop).enabled());
  }
  ASSERT_TRUE(config.atomicallyUpdate(std::string_view(R"(candidate.interval = "30s"
candidate.concurrency = 1
compaction.interval = "10s"
)"),
                                      true));
  EXPECT_TRUE(loopSchedule(config, kCandidate).enabled());
  EXPECT_FALSE(loopSchedule(config, kReclaim).enabled());
  EXPECT_TRUE(loopSchedule(config, kCompaction).enabled());
  ASSERT_TRUE(config.atomicallyUpdate(std::string_view("candidate.concurrency = 768"), true));
  EXPECT_EQ(loopSchedule(config, kCandidate).concurrency, 192u);
  EXPECT_EQ(loopSchedule(config, kReclaim).concurrency, 144u);
  EXPECT_EQ(fastReclaimConcurrency(config), 432u);
  ASSERT_TRUE(config.atomicallyUpdate(std::string_view("candidate.interval = \"0s\""), true));
  EXPECT_FALSE(loopSchedule(config, kCandidate).enabled());
  EXPECT_FALSE(loopSchedule(config, kReclaim).enabled());
  EXPECT_EQ(fastReclaimConcurrency(config), 0u);
  EXPECT_TRUE(config.reclaimInCompaction());
}

TEST(BlobKvMaintenanceConfig, HotIntervalsRespectSweepAndRetryBoundaries) {
  using namespace blob_kv::maintenance;
  const auto now = SteadyClock::now();
  TableWaits waits;
  EXPECT_TRUE(waits.ready(now, 1_h));
  EXPECT_TRUE(waits.ready(now, 0_s));
  waits.roundFinishedAt = now;
  EXPECT_FALSE(waits.ready(now + std::chrono::minutes(2), 1_h));
  EXPECT_TRUE(waits.ready(now + std::chrono::minutes(2), 1_min));
  // A zero interval waits for nothing: the maintainer decides alone.
  EXPECT_TRUE(waits.ready(now, 0_s));
  waits.startStep();
  // A round under way does not wait between steps, whatever its interval became; resuming after a pause does not add
  // another full interval.
  EXPECT_TRUE(waits.ready(now + std::chrono::minutes(2), 1_h));
  EXPECT_TRUE(waits.ready(now + std::chrono::minutes(3), 1_h));
  waits.retryAfter = now + std::chrono::minutes(4);
  EXPECT_FALSE(waits.ready(now + std::chrono::minutes(3), 1_s));
  EXPECT_TRUE(waits.ready(now + std::chrono::minutes(4), 1_s));
  waits.startStep();
  EXPECT_EQ(waits.retryAfter, SteadyClock::time_point{});
}

TEST(BlobKvMaintenanceConfig, ScanSelectionPrioritizesUntouchedChains) {
  std::vector<blob_kv::ChainScanCursor> cursors(5);
  cursors[0].retryAfter = SteadyClock::now() - std::chrono::seconds(1);
  cursors[2].done = true;
  cursors[3].retryAfter = SteadyClock::time_point::max();
  blob_kv::TableScanOptions options{.chainConcurrency = 2, .pagesPerChain = 1};
  EXPECT_EQ(blob_kv::selectScanChains(cursors, options, std::identity{}), (std::vector<size_t>{1, 4}));
  std::vector<blob_kv::TableStatsScan::Range> ranges;
  for (const auto &cursor : cursors) ranges.push_back({.cursor = cursor});
  EXPECT_EQ(blob_kv::selectScanChains(ranges, options, &blob_kv::TableStatsScan::Range::cursor),
            (std::vector<size_t>{1, 4}));
  options.pagesPerChain = 0;
  EXPECT_EQ(blob_kv::selectScanChains(cursors, options, std::identity{}), (std::vector<size_t>{1, 4, 0}));
  for (auto &cursor : cursors) cursor.done = true;
  EXPECT_TRUE(blob_kv::selectScanChains(cursors, options, std::identity{}).empty());
}

TEST(BlobKvMaintenanceConfig, OnlyOneLoopReclaims) {
  blob_kv::maintenance::ServiceConfig config;
  EXPECT_FALSE(config.reclaimInCompaction());
  config.candidate().set_interval(0_s);
  EXPECT_TRUE(config.reclaimInCompaction());
  config.set_reclaim(false);
  EXPECT_FALSE(config.reclaimInCompaction());
  config.candidate().set_interval(30_s);
  EXPECT_FALSE(config.reclaimInCompaction());
}

TEST(BlobKvMaintenanceConfig, SplitCandidateBudgetRemainsBounded) {
  blob_kv::maintenance::ServiceConfig config;
  for (uint32_t concurrency : {1u, 2u, 3u, 4u, 64u, 512u}) {
    config.candidate().set_concurrency(concurrency);
    for (bool reclaim : {false, true}) {
      config.set_reclaim(reclaim);
      EXPECT_GT(config.candidateCheckConcurrency(), 0u);
      EXPECT_EQ(config.candidateCheckConcurrency() + config.candidateReclaimConcurrency(), concurrency);
      EXPECT_EQ(config.candidateFastReclaimConcurrency() + config.candidateReclaimSweepConcurrency(),
                config.candidateReclaimConcurrency());
      EXPECT_EQ(config.candidateReclaimConcurrency() > 0, reclaim && concurrency > 1);
      EXPECT_EQ(config.candidateFastReclaimConcurrency() > 0, reclaim && config.candidateReclaimConcurrency() >= 2);
    }
  }
  EXPECT_EQ(config.candidateCheckConcurrency(), 128u);
  EXPECT_EQ(config.candidateReclaimConcurrency(), 384u);
  EXPECT_EQ(config.candidateFastReclaimConcurrency(), 288u);
  EXPECT_EQ(config.candidateReclaimSweepConcurrency(), 96u);
  EXPECT_EQ(blob_kv::maintenance::loopSchedule(config, blob_kv::maintenance::MaintenanceLoop::kReclaim).interval, 6_h);
  // When concurrency is too small to run FastReclaim, kReclaim stays at candidate.interval instead of 6h.
  config.candidate().set_concurrency(2u);
  EXPECT_EQ(blob_kv::maintenance::fastReclaimConcurrency(config), 0u);
  EXPECT_EQ(blob_kv::maintenance::loopSchedule(config, blob_kv::maintenance::MaintenanceLoop::kReclaim).interval, 30_s);
}

TEST(BlobKvMaintenanceConfig, ScanLimits) {
  using blob_kv::TableScanOptions;
  EXPECT_TRUE(TableScanOptions{}.validate());
  EXPECT_TRUE((TableScanOptions{.pageSize = blob_kv::kMaxTableScanPageSize, .timeoutUs = 1}).validate());
  for (const auto &options : {TableScanOptions{.pageSize = 0},
                              TableScanOptions{.pageSize = blob_kv::kMaxTableScanPageSize + 1},
                              TableScanOptions{.chainConcurrency = 0},
                              TableScanOptions{.timeoutUs = 0}}) {
    auto result = options.validate();
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().code(), StatusCode::kInvalidArg);
  }
}

TEST(BlobKvMaintenanceConfig, ScanCursorBounds) {
  blob_kv::TableScanOptions options;
  EXPECT_TRUE(options.validateCursors(0, 2));
  EXPECT_TRUE(options.validateCursors(2, 2));
  EXPECT_FALSE(options.validateCursors(1, 2));
  options.pagesPerChain = 1;
  EXPECT_FALSE(options.validateCursors(0, 2));
  EXPECT_TRUE(options.validateCursors(2, 2));

  const storage::ChunkId begin(std::string("a")), end(std::string("c"));
  blob_kv::ChainScanCursor cursor;
  EXPECT_TRUE(cursor.validateRange(begin, end));
  for (const std::string id : {"", "a", "b", "c", "d"}) {
    cursor.end = storage::ChunkId(id);
    EXPECT_EQ(bool(cursor.validateRange(begin, end)), id == "b" || id == "c");
  }
}

TEST(BlobKvMaintenanceConfig, ScanPageBoundsAndOrder) {
  const storage::ChunkId begin(std::string("a")), end(std::string("d"));
  EXPECT_TRUE(blob_kv::validateScanPage({}, false, begin, end));
  EXPECT_FALSE(blob_kv::validateScanPage({}, true, begin, end));
  for (const std::string ids : {"cba", "c", "a", "cc", "bc", "d", "0"}) {
    std::vector<storage::ChunkMeta> entries;
    for (char id : ids) {
      storage::ChunkMeta entry;
      entry.chunkId = storage::ChunkId(std::string(1, id));
      entries.push_back(std::move(entry));
    }
    for (bool more : {false, true}) {
      EXPECT_EQ(bool(blob_kv::validateScanPage(entries, more, begin, end)), ids == "cba" || ids == "c" || ids == "a")
          << ids;
    }
  }
}

TEST(BlobKvMaintenanceConfig, PurgeLoopScheduleAndExpiry) {
  using namespace blob_kv;
  using namespace blob_kv::maintenance;
  ServiceConfig config;
  EXPECT_EQ(config.purge().interval(), 1_min);
  EXPECT_EQ(config.purge().concurrency(), 8u);
  const auto schedule = loopSchedule(config, MaintenanceLoop::kPurge);
  EXPECT_EQ(schedule.name, "Purge");
  EXPECT_EQ(schedule.metric, "purge");
  EXPECT_EQ(schedule.interval, 1_min);
  EXPECT_EQ(schedule.concurrency, 8u);
  EXPECT_TRUE(schedule.enabled());
  EXPECT_FALSE(config.atomicallyUpdate(std::string_view("purge.concurrency = 0"), true));
  EXPECT_FALSE(config.atomicallyUpdate(std::string_view("purge.interval = \"-1s\""), true));
  ASSERT_TRUE(config.atomicallyUpdate(std::string_view("purge.interval = \"0s\""), true));
  EXPECT_FALSE(loopSchedule(config, MaintenanceLoop::kPurge).enabled());

  TableRecord record{.id = Uuid::random(), .name = "t"};
  const auto at = [](int64_t us) { return UtcTime::fromMicroseconds(us); };
  EXPECT_FALSE(shouldPurgeTable(record, at(1'000)));
  record.lifecycle = {.state = TableState::kArchived, .sinceUs = 100};
  EXPECT_FALSE(shouldPurgeTable(record, at(1'000)));
  record.lifecycle = {.state = TableState::kDeleted, .sinceUs = 100, .expireAtUs = 0};
  EXPECT_FALSE(shouldPurgeTable(record, at(1'000)));
  record.lifecycle = {.state = TableState::kDeleted, .sinceUs = 100, .expireAtUs = 1'000};
  EXPECT_FALSE(shouldPurgeTable(record, at(999)));
  EXPECT_TRUE(shouldPurgeTable(record, at(1'000)));
  EXPECT_TRUE(shouldPurgeTable(record, at(2'000)));
  record.lifecycle = {.state = TableState::kPurged, .sinceUs = 1'000, .expireAtUs = 1'000};
  EXPECT_TRUE(shouldPurgeTable(record, at(0)));
}

}  // namespace hf3fs::testing
