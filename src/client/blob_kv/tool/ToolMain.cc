#include <algorithm>
#include <folly/executors/CPUThreadPoolExecutor.h>
#include <folly/init/Init.h>
#include <gflags/gflags.h>
#include <vector>

#include "client/blob_kv/cli/CliSupport.h"
#include "client/blob_kv/tool/DumpKeys.h"
#include "common/utils/UtcTime.h"

DEFINE_string(config, "", "SDK service TOML path (references cluster_config)");
DEFINE_string(table, "", "describe-table, dump-keys, or optional list-events filter: table name");
DEFINE_string(table_uuid, "", "list-events: optional table UUID filter");
DEFINE_uint32(limit, 50, "list-events: maximum events returned; 0 returns all matching events");
DEFINE_string(state, "", "list-tables: only tables in this state (active, archived, deleted or purged)");
DEFINE_string(output_dir, "", "dump-keys: output root; the table writes <dir>/<table uuid>/chain-<id>.parquet");
DEFINE_uint32(shard_index, 0, "dump-keys: this process's shard, below --shard_count");
DEFINE_uint32(shard_count, 1, "dump-keys: number of processes splitting the SSD key chains");
DEFINE_bool(live_only, false, "dump-keys: skip tombstoned keys; undecodable records are still written");
DEFINE_bool(internal_columns,
            false,
            "dump-keys: also write storage-layer and layout columns; for troubleshooting, not a stable output");
DEFINE_uint32(page_size, 512, "dump-keys: maximum records per list page (up to 4096)");
DEFINE_uint32(chain_concurrency, 16, "dump-keys: maximum SSD key chains listed at once by this process (up to 32)");
DEFINE_uint32(timeout_seconds, 172800, "dump-keys: maximum time for the whole export");

namespace hf3fs::blob_kv::tool {
namespace {

constexpr std::string_view kUsage =
    "BlobKV read-only tool: blob_kv_tool <list-tables|list-events|describe-table|dump-keys> --config=service.toml "
    "[flags]";
constexpr uint32_t kListConcurrency = 8;
constexpr std::string_view kStates[] = {"", "active", "archived", "deleted", "purged"};
constexpr std::string_view kDumpFlags[] = {"output_dir",
                                           "shard_index",
                                           "shard_count",
                                           "live_only",
                                           "internal_columns",
                                           "page_size",
                                           "chain_concurrency",
                                           "timeout_seconds"};

UtcTime fromUs(int64_t us) { return UtcTime::fromMicroseconds(us); }
// Lifecycle times are 0 where a state has none.
std::string timeOrDash(uint64_t us) { return us ? fmt::to_string(fromUs(static_cast<int64_t>(us))) : "-"; }

Result<Void> listTables(internal::Runtime &runtime) {
  std::vector<TableRecord> tables;
  RETURN_ON_ERROR(cli::forEachTable(runtime, kListConcurrency, [&](const TableRecord &table) -> Result<Void> {
    if (FLAGS_state.empty() || tableStateName(table.lifecycle.state) == FLAGS_state) {
      tables.push_back(table);
    }
    return Void{};
  }));
  std::sort(tables.begin(), tables.end(), [](const auto &a, const auto &b) { return a.name < b.name; });
  fmt::print("name\tuuid\tstate\tcreated_at\tstate_since\tpurge_after\tkey_cluster\tchunk_cluster\tmax_value_size\n");
  for (const TableRecord &table : tables) {
    fmt::print("{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\n",
               table.name,
               table.id,
               tableStateName(table.lifecycle.state),
               fromUs(static_cast<int64_t>(table.createdAtUs)),
               timeOrDash(table.lifecycle.sinceUs),
               timeOrDash(table.lifecycle.expireAtUs),
               table.keyCluster,
               table.chunkCluster,
               Size(table.maxValueSize));
  }
  return Void{};
}

Result<Void> listEvents(internal::Runtime &runtime) {
  std::optional<Uuid> tableId;
  if (!FLAGS_table_uuid.empty()) {
    auto parsed = Uuid::fromHexString(FLAGS_table_uuid);
    if (!parsed || parsed->is_nil()) {
      return makeError(StatusCode::kInvalidArg, "Invalid --table_uuid");
    }
    tableId = *parsed;
  }
  TableEventLog eventLog(runtime.client().keyStore());
  auto events = runtime.run(eventLog.list(
      {.tableName = FLAGS_table, .tableId = tableId, .limit = FLAGS_limit, .concurrency = kListConcurrency},
      Client::makeUserInfo(),
      Deadline::fromTimeout(cli::kCatalogTimeoutUs)));
  RETURN_ON_ERROR_MSG_WRAP(events, "List table events");
  fmt::print("time\tevent\tname\tuuid\tuid\tactor\tdetail\n");
  for (const TableEventRecord &event : *events) {
    fmt::print("{}\t{}\t{}\t{}\t{}\t{}\t{}\n",
               fromUs(static_cast<int64_t>(event.timestampUs)),
               tableEventKindName(event.kind),
               event.tableName,
               event.tableId,
               event.uid,
               event.actor.empty() ? std::string_view("-") : std::string_view(event.actor),
               event.detail.empty() ? std::string_view("-") : std::string_view(event.detail));
  }
  return Void{};
}

Result<Void> describeTable(internal::Runtime &runtime) {
  auto table = cli::openTable(runtime, FLAGS_table);
  RETURN_ON_ERROR_MSG_WRAP(table, "Open table {}", FLAGS_table);
  fmt::print("name={}\nuuid={}\ncreated_at={}\nstate={} state_since={} purge_after={}\n",
             table->name,
             table->id,
             fromUs(static_cast<int64_t>(table->createdAtUs)),
             tableStateName(table->lifecycle.state),
             timeOrDash(table->lifecycle.sinceUs),
             timeOrDash(table->lifecycle.expireAtUs));
  fmt::print("key_cluster={} key_chain_table={}@{}\nchunk_cluster={} chunk_chain_table={}@{}\n",
             table->keyCluster,
             table->keyChainTableId,
             table->keyChainTableVersion,
             table->chunkCluster,
             table->chunkChainTableId,
             table->chunkChainTableVersion);
  const size_t noTagKeyRecordBytes = keyRecordMaxSerdeSize({}, /*numLocations=*/0);
  const uint64_t maxInlineValueNoTags =
      table->maxInlineMetaChunkSize > noTagKeyRecordBytes ? table->maxInlineMetaChunkSize - noTagKeyRecordBytes : 0;
  fmt::print(
      "chunk_size={} footer_reserved={} max_value_size={} max_key_len={} max_inline_meta_chunk_size={} "
      "(max_inline_value_no_tags={})\n",
      Size(table->chunkSize),
      Size(table->footerReserved),
      Size(table->maxValueSize),
      effectiveMaxKeyLen(*table),
      table->maxInlineMetaChunkSize,
      maxInlineValueNoTags);
  fmt::print("features={}\n", table->features);
  TableCatalog catalog(runtime.client().keyStore());
  auto record =
      runtime.run(catalog.readStats(table->id, Client::makeUserInfo(), Deadline::fromTimeout(cli::kCatalogTimeoutUs)));
  if (!record && record.error().code() == StorageClientCode::kChunkNotFound) {
    fmt::print("stats=none\n");
    return Void{};
  }
  RETURN_ON_ERROR_MSG_WRAP(record, "Read statistics of table {}", table->name);
  const TableStats &stats = record->stats;
  // A scan replaces every count; with a journal, keys, bytes and Blobs also follow maintenance between scans.
  const bool unscanned = isCreationRecord(*record, table->createdAtUs);
  fmt::print("scan_completed_at={} scan_sample_every={}\n",
             unscanned ? std::string("never") : fmt::to_string(fromUs(record->completedAtUs)),
             unscanned             ? std::string("none")
             : record->sampleEvery ? fmt::to_string(record->sampleEvery)
                                   : std::string("unknown"));
  fmt::print("journal_merged_at={}\n",
             record->journal ? fmt::to_string(fromUs(record->journal->lastMergedAtUs)) : std::string("none"));
  fmt::print("live_keys={} tombstones={} empty_values={} logical_bytes={}\n",
             stats.liveKeys,
             stats.tombstones,
             stats.emptyValues,
             stats.logicalBytes);
  fmt::print("inline_keys={} inline_bytes={} meta_bytes={}\n", stats.inlineKeys, stats.inlineBytes, stats.metaBytes);
  fmt::print("hdd_blobs={} hdd_capacity_bytes={} pending_records={} candidate_records={}\n",
             stats.hddBlobs,
             stats.hddCapacityBytes,
             stats.pendingRecords,
             stats.candidateRecords);
  return Void{};
}

Result<Void> dumpKeys(internal::Runtime &runtime, DumpKeysOptions options) {
  auto table = cli::openTable(runtime, FLAGS_table);
  RETURN_ON_ERROR_MSG_WRAP(table, "Open table {}", FLAGS_table);
  if (table->lifecycle.state == TableState::kDeleted || table->lifecycle.state == TableState::kPurged) {
    return makeError(StorageClientCode::kChunkNotFound, fmt::format("Table {} is deleted", FLAGS_table));
  }
  auto config = runtime.tableConfig(*table);
  RETURN_ON_ERROR(config);
  options.outputDir /= fmt::to_string(table->id);
  folly::CPUThreadPoolExecutor writeExecutor(options.chainConcurrency);
  auto result = runtime.run(dumpTableKeys(runtime.client().keyStore(),
                                          table->id,
                                          *config,
                                          options,
                                          folly::getKeepAliveToken(&writeExecutor)));
  RETURN_ON_ERROR_MSG_WRAP(result, "Dump keys of table {} ({})", table->name, table->id);
  fmt::print("table={} uuid={} chains_written={} chains_skipped={} keys={} dir={}\n",
             table->name,
             table->id,
             result->chainsWritten,
             result->chainsSkipped,
             result->keys,
             options.outputDir.string());
  return Void{};
}

bool anyDumpFlagSet() {
  return std::any_of(std::begin(kDumpFlags), std::end(kDumpFlags), [](std::string_view name) {
    return !gflags::GetCommandLineFlagInfoOrDie(std::string(name).c_str()).is_default;
  });
}

}  // namespace
}  // namespace hf3fs::blob_kv::tool

int main(int argc, char **argv) {
  gflags::SetUsageMessage(std::string(hf3fs::blob_kv::tool::kUsage));
  folly::init(&argc, &argv);
  using namespace hf3fs;
  using namespace hf3fs::blob_kv;
  using namespace hf3fs::blob_kv::tool;
  const std::string_view command = argc == 2 ? argv[1] : "";
  const bool dump = command == "dump-keys";
  const bool events = command == "list-events";
  if (command != "list-tables" && !events && command != "describe-table" && !dump) {
    fmt::print(stderr, "{}\n", kUsage);
    return EXIT_FAILURE;
  }
  const bool hasEventFlags = !FLAGS_table_uuid.empty() || !gflags::GetCommandLineFlagInfoOrDie("limit").is_default;
  const bool badTableFlag = (command == "list-tables" && !FLAGS_table.empty()) ||
                            ((command == "describe-table" || dump) && FLAGS_table.empty());
  if (FLAGS_config.empty() || badTableFlag || (!dump && anyDumpFlagSet()) || (!events && hasEventFlags) ||
      (!FLAGS_state.empty() && command != "list-tables") ||
      std::find(std::begin(kStates), std::end(kStates), FLAGS_state) == std::end(kStates)) {
    fmt::print(stderr,
               "Require --config; --table only with describe-table, dump-keys or list-events; "
               "--table_uuid and --limit only with list-events; export flags only with dump-keys; "
               "--state (active, archived, deleted or purged) only with list-tables\n");
    return EXIT_FAILURE;
  }
  const DumpKeysOptions options{.outputDir = FLAGS_output_dir,
                                .pageSize = FLAGS_page_size,
                                .chainConcurrency = FLAGS_chain_concurrency,
                                .timeoutUs = static_cast<uint64_t>(FLAGS_timeout_seconds) * 1'000'000,
                                .shardIndex = FLAGS_shard_index,
                                .shardCount = FLAGS_shard_count,
                                .liveOnly = FLAGS_live_only,
                                .internalColumns = FLAGS_internal_columns};
  if (auto valid = options.validate(); dump && !valid) {
    fmt::print(stderr, "{}\n", valid.error().message());
    return EXIT_FAILURE;
  }
  internal::Runtime runtime(FLAGS_config);
  Result<Void> result = command == "list-tables"      ? listTables(runtime)
                        : events                      ? listEvents(runtime)
                        : command == "describe-table" ? describeTable(runtime)
                                                      : dumpKeys(runtime, options);
  fflush(stdout);
  if (!result) {
    XLOGF(ERR, "blob_kv_tool {} failed: {}", command, result.error());
    fmt::print(stderr, "{} failed: {}\n", command, result.error());
    return EXIT_FAILURE;
  }
  return EXIT_SUCCESS;
}
