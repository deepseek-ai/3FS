#include <algorithm>
#include <folly/init/Init.h>
#include <gflags/gflags.h>
#include <thread>

#include "client/blob_kv/cli/CliSupport.h"
#include "common/utils/UtcTime.h"

DEFINE_string(config, "", "SDK service TOML path (references cluster_config)");
DEFINE_string(table, "", "Scan only this table name; empty enumerates all tables");
DEFINE_bool(once, false, "Run one pass and exit");
DEFINE_uint32(interval_seconds, 3600, "Delay between completed passes");
DEFINE_uint32(chain_concurrency, 8, "Maximum active chain scans across SSD and HDD");
DEFINE_uint32(page_size, 256, "Maximum records per scan page (up to 4096)");
DEFINE_uint32(timeout_seconds, 3600, "Maximum time for one table scan");
DEFINE_string(action,
              "stats",
              "stats, collect-pending, check-candidates, reclaim-candidates, compact, "
              "increase-max-value-size, set-max-inline-meta-chunk-size, increase-max-key-len, or a table lifecycle "
              "action: archive-table, unarchive-table, delete-table, undelete-table");
DEFINE_string(expected_table_uuid,
              "",
              "Required table UUID for increase-max-value-size, set-max-inline-meta-chunk-size, increase-max-key-len, "
              "and table lifecycle actions");
DEFINE_string(retention, "7day", "delete-table: how long the table can be undeleted before it can be purged; >= 1h");
DEFINE_string(max_value_size, "", "New table value limit, e.g. 1GB (1 GiB), for increase-max-value-size");
DEFINE_int64(max_inline_meta_chunk_size,
             -1,
             "New table max_inline_meta_chunk_size in bytes (0 disables new inline writes) for "
             "set-max-inline-meta-chunk-size");
DEFINE_bool(allow_external_meta_chunk,
            false,
            "With --action=set-max-inline-meta-chunk-size, allow values > 4096 bytes up to key_max_meta_chunk_size");
DEFINE_int64(max_key_len, -1, "New table max_key_len in bytes (in [128, 1024]) for increase-max-key-len");
DEFINE_bool(execute,
            false,
            "Apply increase-max-value-size, set-max-inline-meta-chunk-size, increase-max-key-len, or a table lifecycle "
            "action; without this flag only preview the change");
DEFINE_uint32(reclaim_grace_seconds, 600, "Reader grace after a complete zero-reference observation");
DEFINE_bool(scan_hdd, false, "Compact from explicit HDD inventory instead of Candidates");
DEFINE_bool(inventory_only, false, "With --action=compact --scan_hdd, only register Candidates; do not relocate");
DEFINE_bool(retire_unreferenced,
            false,
            "With --action=compact --scan_hdd --inventory_only, retire Footer entries no KeyRecord references");
DEFINE_uint32(compact_utilization_percent,
              50,
              "Compact chunks, and register closed published chunks when collecting Pending, below this percentage "
              "of both payload and Footer");
DEFINE_uint64(compact_window_bytes, 64 * 1024 * 1024, "Shared compaction packing window target in bytes");
DEFINE_uint64(compact_max_sources, 0, "Maximum live source chunks per pass; 0 means unlimited");
DEFINE_uint32(compact_min_age_seconds, 1200, "Minimum physical chunk age for HDD inventory");
DEFINE_uint32(
    sample_every,
    1,
    "stats: read only one SSD key chain in N and scale the key counts up (HDD chains are read in full); 1 reads all");
DEFINE_bool(start_journal,
            false,
            "stats: after a full scan, start the table's stats journal from the scan if it has none");
DEFINE_uint32(settle_unclosed_after_seconds,
              1800,
              "collect-pending: unclosed Allocation age at which unreferenced entries are retired");

namespace hf3fs::blob_kv::maintenance {
namespace {

using cli::kCatalogTimeoutUs;
using cli::stopRequested;

// Merges a pass's stats journal changes, also from a failed pass. The CLI has nowhere to keep them: a failed merge
// loses them, and the next scan corrects the counts.
void mergePassStats(internal::Runtime &runtime, const TableRecord &table, const TableStatsDelta &delta) {
  if (delta.empty()) {
    return;
  }
  TableCatalog catalog(runtime.client().keyStore());
  auto merged = runtime.run(catalog.mergeStats(table.id,
                                               table.features,
                                               delta,
                                               Client::makeUserInfo(),
                                               Deadline::fromTimeout(kCatalogTimeoutUs)));
  if (!merged) {
    fmt::print(stderr, "Stats journal merge failed, the next scan corrects the counts: {}\n", merged.error());
  }
}

// The source of --action=compact; main rejects the other flag combinations.
CompactionOptions::Source compactionSource() {
  using Source = CompactionOptions::Source;
  if (FLAGS_retire_unreferenced) return Source::kHddReconcile;
  if (FLAGS_inventory_only) return Source::kHddInventory;
  return FLAGS_scan_hdd ? Source::kHddRelocate : Source::kCandidates;
}

Result<Void> increaseTableLimit(internal::Runtime &runtime, Uuid expectedId, Size maxValueSize) {
  TableCatalog catalog(runtime.client().keyStore());
  const Deadline deadline = Deadline::fromTimeout(runtime.config().resolveTimeout(kCatalogTimeoutUs));
  auto table = runtime.run(catalog.open(FLAGS_table, Client::makeUserInfo(), deadline));
  RETURN_ON_ERROR(table);
  const uint64_t previousSize = table->maxValueSize;
  auto updated = prepareTableMaxValueSizeIncrease(std::move(*table),
                                                  expectedId,
                                                  maxValueSize,
                                                  runtime.client().keyStore().tableConfig().key_max_meta_chunk_size());
  RETURN_ON_ERROR(updated);
  // Both current runtime batch limits must cover the proposed table limit.
  RETURN_ON_ERROR(runtime.tableConfig(*updated));
  fmt::print("table={} uuid={} max_value_size={} -> {} mode={}\n",
             FLAGS_table,
             expectedId,
             Size(previousSize),
             maxValueSize,
             FLAGS_execute ? "execute" : "dry-run");
  if (FLAGS_execute) {
    RETURN_ON_ERROR(runtime.run(
        catalog.increaseMaxValueSize(FLAGS_table, expectedId, maxValueSize, Client::makeUserInfo(), deadline)));
    fmt::print(
        "Catalog limit is {}. Reopen client Tables, and before writing larger values wait for the maintenance "
        "service to log \"Table {} max_value_size ... -> ...\" and its loops to start their next pass, or restart "
        "it.\n",
        maxValueSize,
        FLAGS_table);
  }
  return Void{};
}

Result<Void> setTableInlineLimit(internal::Runtime &runtime,
                                 Uuid expectedId,
                                 uint32_t maxInlineMetaChunkSize,
                                 bool allowExternalMetaChunk) {
  TableCatalog catalog(runtime.client().keyStore());
  const Deadline deadline = Deadline::fromTimeout(runtime.config().resolveTimeout(kCatalogTimeoutUs));
  auto table = runtime.run(catalog.open(FLAGS_table, Client::makeUserInfo(), deadline));
  RETURN_ON_ERROR(table);
  const uint32_t previousSize = table->maxInlineMetaChunkSize;
  const TableFeatures previousFeatures = table->features;
  auto updated = prepareTableMaxInlineMetaChunkSize(std::move(*table),
                                                    expectedId,
                                                    maxInlineMetaChunkSize,
                                                    runtime.client().keyStore().tableConfig().key_max_meta_chunk_size(),
                                                    allowExternalMetaChunk);
  RETURN_ON_ERROR(updated);
  RETURN_ON_ERROR(runtime.tableConfig(*updated));
  fmt::print("table={} uuid={} max_inline_meta_chunk_size={} -> {} features={} -> {} mode={}\n",
             FLAGS_table,
             expectedId,
             previousSize,
             maxInlineMetaChunkSize,
             previousFeatures,
             updated->features,
             FLAGS_execute ? "execute" : "dry-run");
  if (FLAGS_execute) {
    RETURN_ON_ERROR(runtime.run(catalog.setMaxInlineMetaChunkSize(FLAGS_table,
                                                                  expectedId,
                                                                  maxInlineMetaChunkSize,
                                                                  allowExternalMetaChunk,
                                                                  Client::makeUserInfo(),
                                                                  deadline)));
    fmt::print("Catalog max_inline_meta_chunk_size is {}. Reopen client Tables to apply the new inline threshold.\n",
               maxInlineMetaChunkSize);
  }
  return Void{};
}

Result<Void> increaseTableKeyLimit(internal::Runtime &runtime, Uuid expectedId, uint32_t maxKeyLen) {
  TableCatalog catalog(runtime.client().keyStore());
  const Deadline deadline = Deadline::fromTimeout(runtime.config().resolveTimeout(kCatalogTimeoutUs));
  auto table = runtime.run(catalog.open(FLAGS_table, Client::makeUserInfo(), deadline));
  RETURN_ON_ERROR(table);
  const uint32_t previousLen = effectiveMaxKeyLen(*table);
  const TableFeatures previousFeatures = table->features;
  auto updated = prepareTableMaxKeyLenIncrease(std::move(*table), expectedId, maxKeyLen);
  RETURN_ON_ERROR(updated);
  RETURN_ON_ERROR(runtime.tableConfig(*updated));
  fmt::print("table={} uuid={} max_key_len={} -> {} features={} -> {} mode={}\n",
             FLAGS_table,
             expectedId,
             previousLen,
             maxKeyLen,
             previousFeatures,
             updated->features,
             FLAGS_execute ? "execute" : "dry-run");
  if (FLAGS_execute) {
    RETURN_ON_ERROR(
        runtime.run(catalog.increaseMaxKeyLen(FLAGS_table, expectedId, maxKeyLen, Client::makeUserInfo(), deadline)));
    if (maxKeyLen == previousLen) {
      fmt::print("Catalog max_key_len is already {} (unchanged).\n", maxKeyLen);
    } else {
      fmt::print("Catalog max_key_len is {}. Reopen client Tables before reading or writing longer keys.\n", maxKeyLen);
    }
  }
  return Void{};
}

void printTable(const TableRecord &table) {
  const auto time = [](uint64_t us) { return UtcTime::fromMicroseconds(static_cast<int64_t>(us)); };
  fmt::print("table={} uuid={} state={} created_at={}",
             table.name,
             table.id,
             tableStateName(table.lifecycle.state),
             time(table.createdAtUs));
  if (table.lifecycle.sinceUs != 0) {
    fmt::print(" since={}", time(table.lifecycle.sinceUs));
  }
  if (table.lifecycle.expireAtUs != 0) {
    fmt::print(" purge_after={}", time(table.lifecycle.expireAtUs));
  }
  fmt::print("\n");
}

Result<Void> validateTableActionFlags() {
  if (FLAGS_config.empty()) {
    return makeError(StatusCode::kInvalidArg, "Require --config");
  }
  const bool hasCustomRetention = !gflags::GetCommandLineFlagInfoOrDie("retention").is_default;
  if (!FLAGS_max_value_size.empty() || FLAGS_max_inline_meta_chunk_size >= 0 || FLAGS_allow_external_meta_chunk ||
      FLAGS_max_key_len >= 0 || FLAGS_scan_hdd || FLAGS_inventory_only || FLAGS_retire_unreferenced) {
    return makeError(StatusCode::kInvalidArg, "Unsupported flags for table lifecycle action");
  }
  auto id = Uuid::fromHexString(FLAGS_expected_table_uuid);
  if (FLAGS_table.empty() || !id || id->is_nil()) {
    return makeError(StatusCode::kInvalidArg, "Require --table and --expected_table_uuid");
  }
  if (FLAGS_action == "delete-table") {
    auto retention = Duration::from(FLAGS_retention);
    if (!retention || *retention < kMinDeleteRetention) {
      return makeError(StatusCode::kInvalidArg, fmt::format("Require --retention >= {}", kMinDeleteRetention));
    }
  } else if (hasCustomRetention) {
    return makeError(StatusCode::kInvalidArg, "--retention requires --action=delete-table");
  }
  return Void{};
}

// Table lifecycle actions. Changes are previewed unless --execute is given.
Result<Void> runTableAction(internal::Runtime &runtime) {
  TableCatalog catalog(runtime.client().keyStore());
  const auto user = Client::makeUserInfo();
  const auto deadline = [] { return Deadline::fromTimeout(kCatalogTimeoutUs); };
  const auto id = *Uuid::fromHexString(FLAGS_expected_table_uuid);
  auto table = runtime.run(catalog.open(FLAGS_table, user, deadline()));
  RETURN_ON_ERROR(table);
  RETURN_ON_ERROR(table->features.checkReadable(table->name));
  if (table->id != id) {
    return makeError(StatusCode::kInvalidArg, fmt::format("Table {} is {}, not {}", FLAGS_table, table->id, id));
  }
  printTable(*table);
  if (!FLAGS_execute) {
    return Void{};
  }
  const auto applyAndPrint = [&](CoTryTask<TableRecord> task) -> Result<Void> {
    auto updated = runtime.run(std::move(task));
    RETURN_ON_ERROR(updated);
    printTable(*updated);
    return Void{};
  };
  if (FLAGS_action == "archive-table") {
    return applyAndPrint(catalog.archive(FLAGS_table, id, user, deadline()));
  }
  if (FLAGS_action == "unarchive-table") {
    return applyAndPrint(catalog.unarchive(FLAGS_table, id, user, deadline()));
  }
  if (FLAGS_action == "delete-table") {
    return applyAndPrint(catalog.deleteTable(FLAGS_table, id, *Duration::from(FLAGS_retention), user, deadline()));
  }
  if (FLAGS_action == "undelete-table") {
    return applyAndPrint(catalog.undelete(FLAGS_table, id, user, deadline()));
  }
  return makeError(StatusCode::kInvalidArg, "Unknown table action");
}

Result<Void> runPass(internal::Runtime &runtime, const TableScanOptions &options) {
  TableCatalog catalog(runtime.client().keyStore());
  const auto scan = [&](const TableRecord &table) -> Result<Void> {
    if (stopRequested().load(std::memory_order_relaxed)) return makeError(StatusCode::kInterrupted);
    auto config = runtime.tableConfig(table);
    RETURN_ON_ERROR(config);
    TableStatsRecord snapshot{.startedAtUs = UtcTime::now().toMicroseconds()};
    if (FLAGS_action == "compact") {
      CompactionOptions compact{.scan = options,
                                .source = compactionSource(),
                                .sourceUtilizationThreshold = FLAGS_compact_utilization_percent / 100.0,
                                .minChunkAge = 1_s * FLAGS_compact_min_age_seconds,
                                .windowBytes = FLAGS_compact_window_bytes,
                                .maxSourceChunks = FLAGS_compact_max_sources,
                                .reclaimGrace = 1_s * FLAGS_reclaim_grace_seconds,
                                .reclaim = true};
      TableStatsDelta statsDelta;
      auto result =
          runtime.run(runtime.client().compactTable(table.id, *config, compact, stopRequested(), {}, statsDelta));
      mergePassStats(runtime, table, statsDelta);
      RETURN_ON_ERROR(result);
      fmt::print(
          "table={} action=compact scanned={} selected={} chunks_written={} keys_moved={} bytes_moved={} "
          "conflicts={} skipped={} errors={} blobs_removed={} candidates_removed={} candidates_updated={} "
          "entries_retired={}\n",
          table.name,
          result->scanned,
          result->selected,
          result->chunksWritten,
          result->keysMoved,
          result->bytesMoved,
          result->conflicts,
          result->skipped,
          result->errors,
          result->blobsRemoved,
          result->candidatesRemoved,
          result->candidatesUpdated,
          result->entriesRetired);
      fflush(stdout);
      if (result->errors) return makeError(StatusCode::kIOError, "Compaction had errors; see preceding logs");
      return Void{};
    }
    if (FLAGS_action != "stats") {
      CandidatePassOptions pass;
      pass.mode = FLAGS_action == "collect-pending"    ? CandidatePassOptions::Mode::kCollect
                  : FLAGS_action == "check-candidates" ? CandidatePassOptions::Mode::kCheck
                                                       : CandidatePassOptions::Mode::kReclaim;
      pass.scan = options;
      pass.pendingMinAge = 1_s * runtime.config().pending_timeout_s();
      pass.checkInterval = 1_s * runtime.config().gc_scan_interval_s();
      pass.reclaimGrace = 1_s * FLAGS_reclaim_grace_seconds;
      pass.compactUtilizationThreshold = FLAGS_compact_utilization_percent / 100.0;
      pass.removeUnpublished = true;  // Running collect-pending by hand is the opt-in.
      pass.settleUnclosedAfter = 1_s * FLAGS_settle_unclosed_after_seconds;
      TableStatsDelta statsDelta;
      auto result =
          runtime.run(runtime.client().maintainCandidates(table.id, *config, pass, stopRequested(), {}, statsDelta));
      mergePassStats(runtime, table, statsDelta);
      RETURN_ON_ERROR(result);
      fmt::print(
          "table={} action={} scanned={} updated={} pending_finished={} missing={} "
          "blobs_removed={} candidates_removed={} skipped={}\n",
          table.name,
          FLAGS_action,
          result->scanned,
          result->updated,
          result->pendingFinished,
          result->missing,
          result->blobsRemoved,
          result->candidatesRemoved,
          result->skipped);
      fflush(stdout);
      return Void{};
    }
    TableStatsScan progress{.sampleEvery = FLAGS_sample_every};
    auto stats = runtime.run(runtime.client().scanTableStats(table.id, *config, options, stopRequested(), progress));
    RETURN_ON_ERROR_MSG_WRAP(stats, "Scan table {} ({})", table.name, table.id);
    if (!stats->has_value()) return makeError(StatusCode::kFoundBug, "Incomplete full stats scan");
    snapshot.completedAtUs = UtcTime::now().toMicroseconds();
    snapshot.stats = **stats;
    snapshot.sampleEvery = progress.sampleEvery;
    // The journal adds what Pendings consumed after this scan bring, including Allocations the scan already counted:
    // counts run high after a scan by about pending_timeout_s of writes, as after any calibration.
    if (FLAGS_start_journal) {
      snapshot.journal =
          TableStatsJournal{.startedAtUs = snapshot.startedAtUs, .lastMergedAtUs = snapshot.completedAtUs};
    }
    RETURN_ON_ERROR(runtime.run(
        catalog.updateStats(table.id, snapshot, Client::makeUserInfo(), Deadline::fromTimeout(kCatalogTimeoutUs))));
    if (FLAGS_start_journal) {
      // A newer scan already saved wins the update; then this one started nothing.
      auto saved =
          runtime.run(catalog.readStats(table.id, Client::makeUserInfo(), Deadline::fromTimeout(kCatalogTimeoutUs)));
      RETURN_ON_ERROR(saved);
      if (!saved->journal) return makeError(StatusCode::kInvalidArg, "A newer scan was saved; rerun --start_journal");
      fmt::print("table={} journal_started_at_us={}\n", table.name, saved->journal->startedAtUs);
    }
    fmt::print(
        "table={} uuid={} live_keys={} logical_bytes={} inline_keys={} inline_bytes={} hdd_blobs={} "
        "sample_every={}\n",
        table.name,
        table.id,
        snapshot.stats.liveKeys,
        snapshot.stats.logicalBytes,
        snapshot.stats.inlineKeys,
        snapshot.stats.inlineBytes,
        snapshot.stats.hddBlobs,
        FLAGS_sample_every);
    fflush(stdout);
    return Void{};
  };
  if (stopRequested().load(std::memory_order_relaxed)) return makeError(StatusCode::kInterrupted);
  if (!FLAGS_table.empty()) {
    auto table = cli::openTable(runtime, FLAGS_table);
    RETURN_ON_ERROR(table);
    if (!isActive(*table)) return makeError(StatusCode::kInvalidArg, "Table is archived or deleted");
    return scan(*table);
  }
  bool failed = false;
  RETURN_ON_ERROR(cli::forEachTable(runtime, options.chainConcurrency, [&](const TableRecord &table) -> Result<Void> {
    if (!isActive(table)) return Void{};  // Archived and deleted tables are not maintained.
    auto result = scan(table);
    if (!result) {
      if (result.error().code() == StatusCode::kInterrupted) return result;
      XLOGF(ERR, "Table maintenance failed name={} uuid={}: {}", table.name, table.id, result.error());
      failed = true;
    }
    return Void{};
  }));
  if (failed) return makeError(StatusCode::kIOError, "Some table maintenance failed; see preceding errors");
  return Void{};
}

}  // namespace
}  // namespace hf3fs::blob_kv::maintenance

int main(int argc, char **argv) {
  gflags::SetUsageMessage("BlobKV maintenance: --config=service.toml [--action=stats] [--once]");
  folly::init(&argc, &argv);
  using namespace hf3fs;
  using namespace hf3fs::blob_kv;
  using namespace hf3fs::blob_kv::maintenance;
  const bool hasCustomRetention = !gflags::GetCommandLineFlagInfoOrDie("retention").is_default;
  if (FLAGS_action == "increase-max-value-size") {
    auto id = Uuid::fromHexString(FLAGS_expected_table_uuid);
    auto size = Size::from(FLAGS_max_value_size);
    if (FLAGS_config.empty() || FLAGS_table.empty() || !FLAGS_once || !id || id->is_nil() || !size ||
        size->toInt() == 0 || FLAGS_max_inline_meta_chunk_size >= 0 || FLAGS_allow_external_meta_chunk ||
        FLAGS_max_key_len >= 0 || FLAGS_scan_hdd || FLAGS_inventory_only || FLAGS_retire_unreferenced ||
        hasCustomRetention) {
      fmt::print(stderr,
                 "Increase requires --config, --table, --once, --expected_table_uuid and --max_value_size=1GB; "
                 "add --execute to apply. HDD scan, inline, key-len, and lifecycle options are not supported.\n");
      return EXIT_FAILURE;
    }
    internal::Runtime runtime(FLAGS_config);
    auto result = increaseTableLimit(runtime, *id, *size);
    if (!result) fmt::print(stderr, "Table limit update failed: {}\n", result.error());
    return result ? EXIT_SUCCESS : EXIT_FAILURE;
  }
  if (FLAGS_action == "set-max-inline-meta-chunk-size") {
    auto id = Uuid::fromHexString(FLAGS_expected_table_uuid);
    if (FLAGS_config.empty() || FLAGS_table.empty() || !FLAGS_once || !id || id->is_nil() ||
        FLAGS_max_inline_meta_chunk_size < 0 ||
        FLAGS_max_inline_meta_chunk_size > static_cast<int64_t>(std::numeric_limits<uint32_t>::max()) ||
        !FLAGS_max_value_size.empty() || FLAGS_max_key_len >= 0 || FLAGS_scan_hdd || FLAGS_inventory_only ||
        FLAGS_retire_unreferenced || hasCustomRetention) {
      fmt::print(stderr,
                 "set-max-inline-meta-chunk-size requires --config, --table, --once, --expected_table_uuid and "
                 "--max_inline_meta_chunk_size=<bytes> (0 disables); add --execute to apply.\n");
      return EXIT_FAILURE;
    }
    internal::Runtime runtime(FLAGS_config);
    auto result = setTableInlineLimit(runtime,
                                      *id,
                                      static_cast<uint32_t>(FLAGS_max_inline_meta_chunk_size),
                                      FLAGS_allow_external_meta_chunk);
    if (!result) {
      fmt::print(stderr, "Table inline threshold update failed: {}\n", result.error());
    }
    return result ? EXIT_SUCCESS : EXIT_FAILURE;
  }
  if (FLAGS_action == "increase-max-key-len") {
    auto id = Uuid::fromHexString(FLAGS_expected_table_uuid);
    if (FLAGS_config.empty() || FLAGS_table.empty() || !FLAGS_once || !id || id->is_nil() || FLAGS_max_key_len < 0 ||
        FLAGS_max_key_len > static_cast<int64_t>(std::numeric_limits<uint32_t>::max()) ||
        !FLAGS_max_value_size.empty() || FLAGS_max_inline_meta_chunk_size >= 0 || FLAGS_allow_external_meta_chunk ||
        FLAGS_scan_hdd || FLAGS_inventory_only || FLAGS_retire_unreferenced || hasCustomRetention) {
      fmt::print(stderr,
                 "increase-max-key-len requires --config, --table, --once, --expected_table_uuid and "
                 "--max_key_len=<bytes> (in [128, 1024]); add --execute to apply.\n");
      return EXIT_FAILURE;
    }
    internal::Runtime runtime(FLAGS_config);
    auto result = increaseTableKeyLimit(runtime, *id, static_cast<uint32_t>(FLAGS_max_key_len));
    if (!result) {
      fmt::print(stderr, "Table max_key_len update failed: {}\n", result.error());
    }
    return result ? EXIT_SUCCESS : EXIT_FAILURE;
  }
  constexpr std::string_view kTableActions[] = {"archive-table", "unarchive-table", "delete-table", "undelete-table"};
  if (std::find(std::begin(kTableActions), std::end(kTableActions), FLAGS_action) != std::end(kTableActions)) {
    if (auto valid = validateTableActionFlags(); !valid) {
      fmt::print(stderr, "{} failed: {}\n", FLAGS_action, valid.error());
      return EXIT_FAILURE;
    }
    internal::Runtime runtime(FLAGS_config);
    auto result = runTableAction(runtime);
    if (!result) {
      fmt::print(stderr, "{} failed: {}\n", FLAGS_action, result.error());
    }
    return result ? EXIT_SUCCESS : EXIT_FAILURE;
  }
  if (FLAGS_execute || !FLAGS_expected_table_uuid.empty() || hasCustomRetention || !FLAGS_max_value_size.empty() ||
      FLAGS_max_inline_meta_chunk_size >= 0 || FLAGS_allow_external_meta_chunk || FLAGS_max_key_len >= 0) {
    fmt::print(stderr,
               "--execute, --expected_table_uuid, --retention, --max_value_size, --max_inline_meta_chunk_size, "
               "--allow_external_meta_chunk and --max_key_len require increase-max-value-size, "
               "set-max-inline-meta-chunk-size, increase-max-key-len or a table lifecycle action\n");
    return EXIT_FAILURE;
  }
  TableScanOptions options{
      .pageSize = FLAGS_page_size,
      .chainConcurrency = FLAGS_chain_concurrency,
      .timeoutUs = static_cast<uint64_t>(FLAGS_timeout_seconds) * 1'000'000,
  };
  if (FLAGS_config.empty() || !options.validate() || (!FLAGS_once && !FLAGS_interval_seconds)) {
    fmt::print(stderr, "Require --config and positive scan limits\n");
    return EXIT_FAILURE;
  }
  if (FLAGS_action != "stats" && FLAGS_action != "collect-pending" && FLAGS_action != "check-candidates" &&
      FLAGS_action != "reclaim-candidates" && FLAGS_action != "compact") {
    fmt::print(stderr, "Unknown --action\n");
    return EXIT_FAILURE;
  }
  if (FLAGS_action == "compact" && (FLAGS_table.empty() || !FLAGS_once)) {
    fmt::print(stderr, "Compact requires --table and --once\n");
    return EXIT_FAILURE;
  }
  if (FLAGS_inventory_only && (FLAGS_action != "compact" || !FLAGS_scan_hdd)) {
    fmt::print(stderr, "Inventory-only requires --action=compact --scan_hdd\n");
    return EXIT_FAILURE;
  }
  if (FLAGS_retire_unreferenced && (FLAGS_action != "compact" || !FLAGS_scan_hdd || !FLAGS_inventory_only)) {
    fmt::print(stderr, "Retire-unreferenced requires --action=compact --scan_hdd --inventory_only\n");
    return EXIT_FAILURE;
  }
  if ((FLAGS_sample_every != 1 || FLAGS_start_journal) && FLAGS_action != "stats") {
    fmt::print(stderr, "Sampling and starting a journal require --action=stats\n");
    return EXIT_FAILURE;
  }
  if (!FLAGS_sample_every || (FLAGS_start_journal && (FLAGS_sample_every != 1 || FLAGS_table.empty()))) {
    fmt::print(stderr, "Require --sample_every >= 1; --start_journal needs a full scan of one --table\n");
    return EXIT_FAILURE;
  }
  if (FLAGS_action == "reclaim-candidates" &&
      (FLAGS_table.empty() || !FLAGS_once || !validateReclaimGrace(1_s * FLAGS_reclaim_grace_seconds))) {
    fmt::print(stderr, "Reclaim requires --table, --once and grace >= 600 seconds\n");
    return EXIT_FAILURE;
  }
  internal::Runtime runtime(FLAGS_config);
  // Reconciliation sets bits that the full-bitmap path reclaims without checking references, so the age cutoff
  // must exclude chunks a late publication could still reference.
  if (FLAGS_retire_unreferenced && FLAGS_compact_min_age_seconds < runtime.config().pending_timeout_s()) {
    fmt::print(stderr,
               "Retire-unreferenced requires --compact_min_age_seconds {} >= pending_timeout_s {}\n",
               FLAGS_compact_min_age_seconds,
               runtime.config().pending_timeout_s());
    return EXIT_FAILURE;
  }
  cli::installStopHandlers();
  do {
    auto result = runPass(runtime, options);
    if (!result && result.error().code() == StatusCode::kInterrupted) {
      if (FLAGS_once) return EXIT_FAILURE;
      break;
    }
    if (!result) {
      XLOGF(ERR, "Maintenance pass failed: {}", result.error());
      if (FLAGS_once) fmt::print(stderr, "Maintenance pass failed: {}\n", result.error());
    }
    if (FLAGS_once) return result ? EXIT_SUCCESS : EXIT_FAILURE;
    for (uint32_t elapsed = 0; elapsed < FLAGS_interval_seconds && !stopRequested().load(std::memory_order_relaxed);
         ++elapsed) {
      std::this_thread::sleep_for(std::chrono::seconds(1));
    }
  } while (!stopRequested().load(std::memory_order_relaxed));
  return EXIT_SUCCESS;
}
