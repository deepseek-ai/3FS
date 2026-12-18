#include "DumpChunkMeta.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <ctime>
#include <folly/ScopeGuard.h>
#include <folly/executors/CPUThreadPoolExecutor.h>
#include <folly/experimental/coro/Collect.h>
#include <folly/experimental/coro/Sleep.h>
#include <folly/logging/xlog.h>
#include <fstream>
#include <numeric>
#include <optional>
#include <random>
#include <set>
#include <string_view>
#include <vector>

#include "AdminEnv.h"
#include "DumpParquetOptions.h"
#include "client/cli/common/Dispatcher.h"
#include "client/cli/common/IEnv.h"
#include "client/cli/common/Utils.h"
#include "client/storage/StorageClient.h"
#include "client/storage/blob/Blob.h"
#include "common/serde/Serde.h"
#include "common/utils/UtcTime.h"
#include "fbs/meta/Common.h"
#include "fbs/meta/Schema.h"
#include "fbs/storage/Common.h"

namespace hf3fs::client::cli {
namespace {

std::string defaultOutputDir() {
  time_t now = ::time(nullptr);
  struct tm tmbuf;
  ::localtime_r(&now, &tmbuf);
  char buf[32] = {0};
  ::strftime(buf, sizeof(buf), "%Y%m%d-%H%M%S", &tmbuf);
  return fmt::format("chunkmeta-{}", buf);
}

auto getParser() {
  argparse::ArgumentParser parser("dump-chunkmeta");
  parser.add_argument("-t", "--table-id").scan<'u', uint32_t>();
  // omitted: union of all versions of --table-id; 0: latest version
  parser.add_argument("-v", "--table-version").scan<'u', uint32_t>();
  parser.add_argument("-c", "--chain-ids").nargs(argparse::nargs_pattern::any).scan<'u', uint32_t>();
  parser.add_argument("-a", "--all-chains").default_value(false).implicit_value(true);
  // all chains except those in the EC chain tables of any CR-EC mapping
  parser.add_argument("--all-cr-chains").default_value(false).implicit_value(true);
  parser.add_argument("-o", "--output-dir", "-m", "--chunkmeta-dir").default_value(defaultOutputDir());
  // deprecated no-op: parquet is the only output format now
  parser.add_argument("-q", "--parquet-format").default_value(false).implicit_value(true);
  parser.add_argument("-p", "--parallel").default_value(uint32_t{16}).scan<'u', uint32_t>();
  parser.add_argument("-b", "--batch-size")
      .default_value(uint32_t{1048576})
      .scan<'u', uint32_t>()
      .help(
          "maximum chunks per metadata page (0 requests the full target; older servers always return the full target)");
  parser.add_argument("--end").help(
      "start each target's scan at this inclusive chunk ID and continue to the end in storage scan order "
      "(hex bytes, e.g. 0F; requires pagination)");
  parser.add_argument("--num-shards").default_value(uint32_t{1}).scan<'u', uint32_t>();
  parser.add_argument("--shard-id").default_value(uint32_t{0}).scan<'u', uint32_t>();
  parser.add_argument("--no-shuffle").default_value(false).implicit_value(true);
  parser.add_argument("--shuffle-seed").default_value(uint64_t{42}).scan<'u', uint64_t>();
  parser.add_argument("--max-retries").default_value(uint32_t{5}).scan<'u', uint32_t>();
  parser.add_argument("--retry-wait").default_value(uint32_t{30}).scan<'u', uint32_t>();  // seconds
  parser.add_argument("--all-targets").default_value(false).implicit_value(true);
  parser.add_argument("--skip-no-serving").default_value(false).implicit_value(true);
  parser.add_argument("--mode").default_value(std::string{"compact"});
  return parser;
}

struct ChainDumpSuccess {
  SERDE_STRUCT_FIELD(chainId, flat::ChainId{});
  SERDE_STRUCT_FIELD(targetId, flat::TargetId{});
  SERDE_STRUCT_FIELD(file, std::string{});
  SERDE_STRUCT_FIELD(fileBytes, uint64_t{});
  SERDE_STRUCT_FIELD(numChunks, uint64_t{});
  SERDE_STRUCT_FIELD(getMetaMs, uint64_t{});
  SERDE_STRUCT_FIELD(writeParquetMs, uint64_t{});
  SERDE_STRUCT_FIELD(writeIoMs, uint64_t{});  // io share of writeParquetMs, the rest is cpu
};

struct ChainDumpFailure {
  SERDE_STRUCT_FIELD(chainId, flat::ChainId{});
  SERDE_STRUCT_FIELD(targetId, flat::TargetId{});  // 0 if no serving target was resolved
  SERDE_STRUCT_FIELD(error, std::string{});
};

struct DumpStatus {
  SERDE_STRUCT_FIELD(timestamp, std::time_t{});
  SERDE_STRUCT_FIELD(routingInfoVersion, flat::RoutingInfoVersion{});
  SERDE_STRUCT_FIELD(tableId, uint32_t{});  // 0 if dumping all chains
  SERDE_STRUCT_FIELD(tableVersion, uint32_t{});
  SERDE_STRUCT_FIELD(numShards, uint32_t{});
  SERDE_STRUCT_FIELD(shardId, uint32_t{});
  SERDE_STRUCT_FIELD(shuffled, bool{});
  SERDE_STRUCT_FIELD(shuffleSeed, uint64_t{});
  SERDE_STRUCT_FIELD(allTargets, bool{});
  SERDE_STRUCT_FIELD(skipNoServing, bool{});
  SERDE_STRUCT_FIELD(maxRetries, uint32_t{});
  SERDE_STRUCT_FIELD(retryWaitSeconds, uint32_t{});
  SERDE_STRUCT_FIELD(totalChains, uint64_t{});  // over all shards, after filtering
  SERDE_STRUCT_FIELD(wallTimeMs, uint64_t{});
  SERDE_STRUCT_FIELD(sumGetMetaMs, uint64_t{});
  SERDE_STRUCT_FIELD(sumWriteParquetMs, uint64_t{});
  SERDE_STRUCT_FIELD(sumWriteIoMs, uint64_t{});
  SERDE_STRUCT_FIELD(sumFileBytes, uint64_t{});
  SERDE_STRUCT_FIELD(succeeded, std::vector<ChainDumpSuccess>{});
  SERDE_STRUCT_FIELD(failed, std::vector<ChainDumpFailure>{});
  SERDE_STRUCT_FIELD(skippedChains, std::vector<flat::ChainId>{});  // no serving target
  SERDE_STRUCT_FIELD(mode, std::string{"compact"});
  SERDE_STRUCT_FIELD(allCrChains, bool{});
  SERDE_STRUCT_FIELD(allTableVersions, bool{});                     // --table-id without --table-version
  SERDE_STRUCT_FIELD(missingChains, std::vector<flat::ChainId>{});  // in the chain table, not in routing info
  SERDE_STRUCT_FIELD(end, std::optional<storage::ChunkId>{});       // initial cursor for each target
};

struct TargetDumpRecord {
  flat::TargetId targetId{0};
  std::string file;
  uint64_t fileBytes{0};
  uint64_t numChunks{0};
  uint64_t getMetaMs{0};
  uint64_t writeParquetMs{0};
  uint64_t writeIoMs{0};
};

struct ChainTaskResult {
  bool ok{false};
  bool skipped{false};               // no serving target and --skip-no-serving is set
  flat::TargetId failedTargetId{0};  // target of the last error, 0 if failed before target resolution
  std::string error;
  std::vector<TargetDumpRecord> targets;  // targets dumped successfully in the last attempt
};

uint64_t elapsedMs(std::chrono::steady_clock::time_point since) {
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - since).count();
}

struct ChunkMetaRow {
  SERDE_STRUCT_FIELD(timestamp, std::time_t{});
  SERDE_STRUCT_FIELD(chainId, uint32_t{});
  SERDE_STRUCT_FIELD(targetId, uint64_t{});
  SERDE_STRUCT_FIELD(chunkType, std::optional<std::string>{});
  SERDE_STRUCT_FIELD(inodeId, std::optional<meta::InodeId>{});
  SERDE_STRUCT_FIELD(track, std::optional<uint32_t>{});
  SERDE_STRUCT_FIELD(chunkIndex, std::optional<uint32_t>{});
  SERDE_STRUCT_FIELD(chunkmeta, storage::ChunkMeta{});
};

/* Writes the chunk metadata of one storage target as a parquet file, one row per chunk.

   Output schema (generated by SerdeObjectWriter<ChunkMetaRow>):

     column                    physical    logical  notes
     timestamp                 INT64       -        dump time of this target (UTC seconds), constant
     chainId                   INT32       UINT32   constant per file
     targetId                  INT64       UINT64   constant per file
     chunkType                 BYTE_ARRAY  STRING   'Data' | 'Meta' | 'GC' | 'EC' (*)
     inodeId                   BYTE_ARRAY  STRING   '0x' + 16 hex digits (*)
     track                     INT32       UINT32   layout version (*)
     chunkIndex                INT32       UINT32   (*) (+)
     chunkmeta_chunkId         BYTE_ARRAY  STRING   uppercase hex, '-' every 4 bytes
     chunkmeta_updateVer       INT32       UINT32
     chunkmeta_commitVer       INT32       UINT32
     chunkmeta_chainVer        INT32       UINT32   (+)
     chunkmeta_chunkState      INT32       -
     chunkmeta_checksum_type   INT32       -        (+)
     chunkmeta_checksum_value  INT32       UINT32   (+)
     chunkmeta_length          INT32       UINT32
     chunkmeta_etag            BYTE_ARRAY  STRING   blob optimistic-concurrency tag, empty for
                                                    file chunks (+)
     chunkmeta_timestamp       INT64       TIMESTAMP
     chunkmeta_inlineData      BYTE_ARRAY  STRING   always empty: the dump omits inline contents
     chunkmeta_accessTimestamp_primaryTs    INT64 TIMESTAMP  last read / last check time; 0
     chunkmeta_accessTimestamp_secondaryTs  INT64 TIMESTAMP  (1970-01-01) means never accessed
     chunkmeta_accessCount     INT32       UINT32

   (+) omitted by the default --mode compact, written only by --mode full. These are the
   columns whose per-row entropy makes them dominate the file size: etag is 16 random bytes
   on every blob chunk and does not compress at all, and the checksums are one crc32c per
   chunk. Comparing a blob's CR etag with its EC fragments' etags requires a --mode full dump.

   (*) chunkType/inodeId/track/chunkIndex are unpacked from the chunk id and are null
   together for any id outside the blob namespace. A blob chunk id is 16 bytes laid out as
   [ChunkType:1][reserved:1][inode:8][layoutVer:2][chunkIdx:4] (storage::client::blob::ChunkType):
   it shares the file chunk id layout and only repurposes the first byte as a type tag, so
   the tag is normalized away before unpacking and all four types resolve their inode.
   Null therefore means the id belongs to a foreign namespace (KvCache 0x10~0x13 with its
   variable-length [prefix][table:key] form, GC ids, ...), is not 16 bytes, or has a
   non-zero reserved byte.

   Two things chunkType does NOT tell you:
     - 'Data' is simply "first byte is 0x00", which is also every plain 3FS file chunk:
       a CR-state blob DataChunk and a file chunk are byte-identical, so this column
       cannot distinguish a blob cluster's CR data from ordinary file data.
     - On an 'EC' row, chunkIndex is the *blob's* own chunk index, not the fragment index.
       Which fragment a chunk holds is determined by the EC chain it lives on (the order of
       BlobMeta::ecChains() plus shuffleSeed) and is not encoded in the chunk id at all.

   The chunkmeta_* column names, the hex encoding of chunkmeta_chunkId and the hex string
   encoding of inodeId are identical to the legacy SerdeObjectWriter<ChunkMetaRow> dumps
   (and to the inode_id column of dump-inodes), so downstream SQL written against old
   dumps (e.g. tools/check_chunks.py) keeps working unchanged. The only difference is
   that unparseable chunk ids yield null instead of the legacy '0xffffffffffffffff'. */
bool writeChunkMetaRows(analytics::SerdeObjectWriter<ChunkMetaRow> &writer,
                        ChunkMetaRow &row,
                        storage::ChunkMetaVector &metas) {
  for (auto &chunkmeta : metas) {
    // A blob chunk id only differs from a file chunk id in its first byte, which carries the
    // ChunkType tag, so normalize the tag back to DataChunk before unpacking: otherwise
    // meta::ChunkId::unpack rejects Meta/GC/EC chunks as a foreign namespace and every
    // EC-state blob loses its inode. blob::getBlobId() is the canonical form of this
    // normalization, but it is FATAL on an empty id (a dump must tolerate any garbage on
    // disk) and allocates a ChunkId per call, which this loop runs tens of millions of times.
    const auto &idData = chunkmeta.chunkId.data();
    std::string_view typeName;
    if (idData.size() == sizeof(meta::ChunkId)) {
      typeName = storage::blobChunkTypeName(uint8_t(idData[0]));
    }

    std::optional<meta::ChunkId> blobChunkId;
    if (!typeName.empty()) {
      std::array<char, sizeof(meta::ChunkId)> normalized;
      std::memcpy(normalized.data(), idData.data(), normalized.size());
      normalized[0] = char(storage::client::blob::ChunkType::DataChunk);
      if (auto unpacked = meta::ChunkId::unpack(std::string_view{normalized.data(), normalized.size()})) {
        blobChunkId = *unpacked;
      }
    }

    if (blobChunkId) {
      row.chunkType = std::string{typeName};
      row.inodeId = blobChunkId->inode();
      row.track = blobChunkId->track();
      row.chunkIndex = uint32_t(blobChunkId->chunk());
    } else {
      // foreign namespace (KvCache, GC, ...), wrong length, or a non-zero reserved byte
      row.chunkType = std::nullopt;
      row.inodeId = std::nullopt;
      row.track = std::nullopt;
      row.chunkIndex = std::nullopt;
    }
    row.chunkmeta = std::move(chunkmeta);
    writer << row;
    if (!writer.ok()) return false;
  }
  return true;
}

CoTryTask<TargetDumpRecord> dumpTarget(storage::client::StorageClient &client,
                                       const Path &outputDir,
                                       flat::ChainId chainId,
                                       flat::TargetId targetId,
                                       storage::ChunkId begin,
                                       uint32_t pageSize,
                                       bool full) {
  TargetDumpRecord record;
  record.targetId = targetId;
  record.file = fmt::format("{}-{}.parquet", chainId.toUnderType(), targetId.toUnderType());
  const auto filePath = outputDir / record.file;
  boost::system::error_code ec;
  const auto tempPath = outputDir / boost::filesystem::unique_path(record.file + ".%%%%-%%%%.partial", ec);
  if (ec) co_return MAKE_ERROR_F(StatusCode::kIOError, "temporary file for {}: {}", filePath, ec.message());
  auto cleanup = folly::makeGuard([&] { boost::filesystem::remove(tempPath, ec); });

  auto options = dumpWriterOptions();
  if (!full) {
    options.columnFilter = analytics::excludeColumns(
        {"chunkmeta_checksum_type", "chunkmeta_checksum_value", "chunkmeta_chainVer", "chunkIndex", "chunkmeta_etag"});
  }
  auto writer = analytics::SerdeObjectWriter<ChunkMetaRow>::open(tempPath, options);
  if (!writer) co_return MAKE_ERROR_F(StatusCode::kIOError, "failed to open {}", tempPath);

  ChunkMetaRow row;
  row.timestamp = UtcClock::secondsSinceEpoch();
  row.chainId = chainId.toUnderType();
  row.targetId = targetId.toUnderType();

  const auto writeBegin = std::chrono::steady_clock::now();
  auto getMetaTime = std::chrono::steady_clock::duration::zero();
  while (true) {
    const auto getBegin = std::chrono::steady_clock::now();
    std::optional<storage::ChunkId> nextBegin;
    auto page = co_await client.getAllChunkMetadata(chainId, targetId, std::move(begin), pageSize, &nextBegin);
    getMetaTime += std::chrono::steady_clock::now() - getBegin;
    CO_RETURN_ON_ERROR(page);
    if (!writeChunkMetaRows(*writer, row, *page)) {
      co_return MAKE_ERROR_F(StatusCode::kIOError, "failed to write {}", tempPath);
    }
    if (!nextBegin) break;
    begin = std::move(*nextBegin);
  }

  if (!writer->close()) co_return MAKE_ERROR_F(StatusCode::kIOError, "failed to close {}", tempPath);
  record.getMetaMs = std::chrono::duration_cast<std::chrono::milliseconds>(getMetaTime).count();
  record.writeParquetMs = elapsedMs(writeBegin) - record.getMetaMs;
  record.writeIoMs = writer->stats().ioNanos / 1'000'000;
  record.numChunks = writer->stats().rowsWritten;
  record.fileBytes = boost::filesystem::file_size(tempPath, ec);
  if (ec) co_return MAKE_ERROR_F(StatusCode::kIOError, "failed to stat {}: {}", tempPath, ec.message());
  boost::filesystem::rename(tempPath, filePath, ec);
  if (ec) co_return MAKE_ERROR_F(StatusCode::kIOError, "failed to publish {}: {}", filePath, ec.message());
  cleanup.dismiss();
  co_return record;
}

CoTryTask<Dispatcher::OutputTable> dumpChunkMeta(IEnv &ienv,
                                                 const argparse::ArgumentParser &parser,
                                                 const Dispatcher::Args &args) {
  auto &env = dynamic_cast<AdminEnv &>(ienv);
  ENSURE_USAGE(args.empty());
  Dispatcher::OutputTable table;

  const auto commandBegin = std::chrono::steady_clock::now();
  const auto tableId = parser.present<uint32_t>("table-id");
  const auto tableVersion = parser.present<uint32_t>("table-version");
  const auto &selectedChainIds = parser.get<std::vector<uint32_t>>("chain-ids");
  const auto &outputDir = parser.get<std::string>("output-dir");
  const auto parallel = std::max(parser.get<uint32_t>("parallel"), 1U);
  const auto batchSize = parser.get<uint32_t>("batch-size");
  ENSURE_USAGE(batchSize <= storage::kMaxChunkMetadataPageSize,
               fmt::format("--batch-size must be in [0, {}]", storage::kMaxChunkMetadataPageSize));
  storage::ChunkId initialBegin;
  if (auto end = parser.present<std::string>("--end")) {
    if (batchSize == 0) co_return makeError(CliCode::kWrongUsage, "--end requires a positive --batch-size");
    std::string_view hex = *end;
    if (hex.starts_with("0x") || hex.starts_with("0X")) hex.remove_prefix(2);
    const auto digits = hex.size() - std::count(hex.begin(), hex.end(), '-');
    auto id = storage::ChunkId::fromString(hex);
    if (!id || digits == 0 || digits % 2 != 0) {
      co_return makeError(CliCode::kWrongUsage, "--end requires a chunk ID in whole hexadecimal bytes, e.g. 0F");
    }
    initialBegin = std::move(*id);
  }
  const auto numShards = parser.get<uint32_t>("num-shards");
  const auto shardId = parser.get<uint32_t>("shard-id");
  const auto noShuffle = parser.get<bool>("no-shuffle");
  const auto shuffleSeed = parser.get<uint64_t>("shuffle-seed");
  const auto maxRetries = parser.get<uint32_t>("max-retries");
  const auto retryWait = parser.get<uint32_t>("retry-wait");
  const auto allTargets = parser.get<bool>("all-targets");
  const auto skipNoServing = parser.get<bool>("skip-no-serving");
  const auto &mode = parser.get<std::string>("mode");
  ENSURE_USAGE(mode == "compact" || mode == "full", fmt::format("--mode must be 'compact' or 'full', got '{}'", mode));
  const bool full = mode == "full";

  const auto allChains = parser.get<bool>("all-chains");
  const auto allCrChains = parser.get<bool>("all-cr-chains");
  ENSURE_USAGE(tableId.has_value() || !selectedChainIds.empty() || allChains || allCrChains,
               "specify the dump scope: --table-id, --chain-ids, --all-chains or --all-cr-chains");
  ENSURE_USAGE(int(tableId.has_value()) + int(allChains) + int(allCrChains) <= 1,
               "--table-id, --all-chains and --all-cr-chains are mutually exclusive");
  ENSURE_USAGE(tableId.has_value() || !tableVersion.has_value(), "--table-version requires --table-id");
  ENSURE_USAGE(numShards >= 1, "--num-shards must be >= 1");
  ENSURE_USAGE(shardId < numShards, "--shard-id must be in range [0, num-shards)");

  XLOGF_IF(WARN,
           parser.get<bool>("parquet-format"),
           "-q/--parquet-format is deprecated and ignored: parquet is the only output format now");

  // shard processes share one output directory: the directory may already exist in that
  // case, but a duplicated run of the same shard is rejected by the status file check below
  if (numShards == 1 && boost::filesystem::exists(outputDir)) {
    co_return makeError(StatusCode::kInvalidArg, fmt::format("Output directory already exists: {}", outputDir));
  }

  auto statusFilePath = Path(outputDir) / fmt::format("dump-status-{}-of-{}.json", shardId, numShards);
  if (boost::filesystem::exists(statusFilePath)) {
    co_return makeError(StatusCode::kInvalidArg, fmt::format("Dump status file already exists: {}", statusFilePath));
  }

  boost::system::error_code err{};
  boost::filesystem::create_directories(outputDir, err);
  if (UNLIKELY(err.failed())) {
    XLOGF(ERR, "Failed to create directory {}, error: {}", outputDir, err.message());
    co_return makeError(StatusCode::kIOError);
  }

  CO_RETURN_AND_LOG_ON_ERROR(co_await env.mgmtdClientGetter()->refreshRoutingInfo(/*force=*/true));
  auto routingInfo = env.mgmtdClientGetter()->getRoutingInfo();

  std::vector<flat::ChainId> chainIds;
  if (tableId.has_value() && tableVersion.has_value()) {
    // 0 means the latest version
    auto *chainTable =
        routingInfo->raw()->getChainTable(flat::ChainTableId(*tableId), flat::ChainTableVersion(*tableVersion));
    if (!chainTable) {
      co_return makeError(StatusCode::kInvalidArg, fmt::format("Chain table {}@{} not found", *tableId, *tableVersion));
    }
    chainIds = chainTable->chains;
  } else if (tableId.has_value()) {
    // files stay on the table version they were created with, so chains dropped by a later
    // version may still hold chunks: dump the union over all versions
    const auto &chainTables = routingInfo->raw()->chainTables;
    auto it = chainTables.find(flat::ChainTableId(*tableId));
    if (it == chainTables.end() || it->second.empty()) {
      co_return makeError(StatusCode::kInvalidArg, fmt::format("Chain table {} not found", *tableId));
    }
    for (const auto &[version, chainTable] : it->second) {
      chainIds.insert(chainIds.end(), chainTable.chains.begin(), chainTable.chains.end());
    }
  } else {
    for (const auto &[chainId, chainInfo] : routingInfo->raw()->chains) chainIds.push_back(chainId);
  }

  if (allCrChains) {
    // same CR/EC split as GcChainLocator::buildGcChainSet
    std::set<flat::ChainId> ecChainIds;
    for (const auto &[mappingId, mapping] : routingInfo->raw()->crEcMappings) {
      auto *ecTable = routingInfo->raw()->getChainTable(mapping.ecChainTableId, mapping.ecChainTableVersion);
      if (ecTable) ecChainIds.insert(ecTable->chains.begin(), ecTable->chains.end());
    }
    std::erase_if(chainIds, [&](flat::ChainId chainId) { return ecChainIds.count(chainId); });
  }

  std::sort(chainIds.begin(), chainIds.end());
  chainIds.erase(std::unique(chainIds.begin(), chainIds.end()), chainIds.end());

  if (!selectedChainIds.empty()) {
    std::set<uint32_t> selected(selectedChainIds.begin(), selectedChainIds.end());
    std::erase_if(chainIds, [&](flat::ChainId chainId) { return !selected.count(chainId.toUnderType()); });
  }

  // a chain table version may still list chains that have since been removed from the
  // routing info; they have no targets to dump, so skip them instead of failing every retry
  std::vector<flat::ChainId> missingChains;
  if (tableId.has_value()) {
    std::erase_if(chainIds, [&](flat::ChainId chainId) {
      if (routingInfo->raw()->getChain(chainId)) return false;
      missingChains.push_back(chainId);
      return true;
    });
    XLOGF_IF(WARN,
             !missingChains.empty(),
             "Skip {} chains of table {} not in routing info: {}",
             missingChains.size(),
             *tableId,
             fmt::join(missingChains, ","));
  }

  const auto numTotalChains = chainIds.size();

  // chains with adjacent ids tend to live on the same storage node; shuffle with a fixed
  // seed so concurrent tasks spread across nodes while all shard processes still agree
  // on the same permutation (use the same --shuffle-seed for every shard)
  if (!noShuffle) {
    std::mt19937_64 rng(shuffleSeed);
    std::shuffle(chainIds.begin(), chainIds.end(), rng);
  }

  if (numShards > 1) {
    std::vector<flat::ChainId> shardChainIds;
    for (size_t i = shardId; i < chainIds.size(); i += numShards) shardChainIds.push_back(chainIds[i]);
    chainIds.swap(shardChainIds);
  }

  DumpStatus status;
  status.routingInfoVersion = routingInfo->raw()->routingInfoVersion;
  status.tableId = tableId.value_or(0);
  status.tableVersion = tableVersion.value_or(0);
  status.allTableVersions = tableId.has_value() && !tableVersion.has_value();
  status.missingChains = missingChains;
  status.numShards = numShards;
  status.shardId = shardId;
  status.shuffled = !noShuffle;
  status.shuffleSeed = shuffleSeed;
  status.allTargets = allTargets;
  status.skipNoServing = skipNoServing;
  status.maxRetries = maxRetries;
  status.retryWaitSeconds = retryWait;
  status.totalChains = numTotalChains;
  status.mode = mode;
  status.allCrChains = allCrChains;
  if (!initialBegin.data().empty()) status.end = initialBegin;

  const auto numChains = chainIds.size();

  auto dumpOneChain = [env, outputDir, allTargets, skipNoServing, numChains, full, batchSize, initialBegin](
                          const size_t chainIndex,
                          const flat::ChainId chainId) -> CoTask<ChainTaskResult> {
    ChainTaskResult result;

    // the dump may run for a long time, so re-read the routing info before every attempt
    // to pick the targets that are serving right now; the cached snapshot is fresh enough
    // since the mgmtd client refreshes it in the background (every 1s in admin_cli), and
    // an explicit refresh per chain would overload the mgmtd work queue
    auto routingInfo = env.mgmtdClientGetter()->getRoutingInfo();
    auto *chainInfo = routingInfo->raw()->getChain(chainId);
    if (!chainInfo) {
      result.error = "chain not found in routing info";
      co_return result;
    }

    std::vector<flat::TargetId> servingTargets;
    for (const auto &target : chainInfo->targets) {
      if (target.publicState == flat::PublicTargetState::SERVING) {
        servingTargets.push_back(target.targetId);
        if (!allTargets) break;
      }
    }

    if (servingTargets.empty()) {
      if (skipNoServing) {
        XLOGF(WARN, "#{}/{} Skip chain {} without serving target", chainIndex, numChains, chainId);
        result.ok = true;
        result.skipped = true;
      } else {
        result.error = "no serving target";
      }
      co_return result;
    }

    const auto client = env.storageClientGetter();
    for (const auto targetId : servingTargets) {
      XLOGF(INFO, "#{}/{} Getting chunk metadata from target {}@{}", chainIndex, numChains, targetId, chainId);
      auto dumped = co_await dumpTarget(*client, outputDir, chainId, targetId, initialBegin, batchSize, full);
      if (!dumped) {
        result.failedTargetId = targetId;
        result.error = fmt::format("failed to dump target {}@{}: {}", targetId, chainId, dumped.error());
        co_return result;
      }
      auto &record = *dumped;
      XLOGF(INFO,
            "#{}/{} Metadata of {} chunks on target {}@{} saved to file: {} "
            "(getmeta {}ms, write {}ms, io {}ms)",
            chainIndex,
            numChains,
            record.numChunks,
            targetId,
            chainId,
            Path(outputDir) / record.file,
            record.getMetaMs,
            record.writeParquetMs,
            record.writeIoMs);

      result.targets.push_back(std::move(record));
    }

    result.ok = true;
    co_return result;
  };

  auto executor = std::make_unique<folly::CPUThreadPoolExecutor>(
      std::min(parallel, std::max(std::thread::hardware_concurrency(), 1U)));

  // retry in rounds: failed chains are collected and retried together after all other
  // chains of the current round are done, so waiting never blocks a concurrency slot
  std::vector<ChainTaskResult> finalResults(chainIds.size());
  std::vector<size_t> pendingIdx(chainIds.size());
  std::iota(pendingIdx.begin(), pendingIdx.end(), size_t(0));

  for (uint32_t round = 0; round <= maxRetries && !pendingIdx.empty(); round++) {
    if (round > 0) {
      XLOGF(WARN,
            "Retry round {}/{}: {} chains left, waiting {}s before retrying",
            round,
            maxRetries,
            pendingIdx.size(),
            retryWait);
      co_await folly::coro::sleep(std::chrono::seconds(retryWait));
    }

    std::vector<folly::coro::TaskWithExecutor<ChainTaskResult>> tasks;
    tasks.reserve(pendingIdx.size());
    for (const auto idx : pendingIdx) {
      tasks.push_back(dumpOneChain(idx + 1, chainIds[idx]).scheduleOn(folly::Executor::getKeepAliveToken(*executor)));
    }

    auto results = co_await folly::coro::collectAllWindowed(std::move(tasks), parallel);

    std::vector<size_t> stillFailed;
    for (size_t i = 0; i < results.size(); i++) {
      const auto idx = pendingIdx[i];
      if (!results[i].ok) {
        XLOGF(WARN,
              "Chain {} dump attempt {}/{} failed: {}",
              chainIds[idx],
              round + 1,
              maxRetries + 1,
              results[i].error);
        stillFailed.push_back(idx);
      }
      finalResults[idx] = std::move(results[i]);
    }
    pendingIdx.swap(stillFailed);
  }

  uint64_t numChunksSaved = 0;
  uint64_t numTargetsSaved = 0;
  for (size_t i = 0; i < finalResults.size(); i++) {
    auto &result = finalResults[i];

    // targets dumped in the last attempt have valid files on disk even if the chain failed
    for (auto &record : result.targets) {
      status.succeeded.push_back({chainIds[i],
                                  record.targetId,
                                  std::move(record.file),
                                  record.fileBytes,
                                  record.numChunks,
                                  record.getMetaMs,
                                  record.writeParquetMs,
                                  record.writeIoMs});
      status.sumGetMetaMs += record.getMetaMs;
      status.sumWriteParquetMs += record.writeParquetMs;
      status.sumWriteIoMs += record.writeIoMs;
      status.sumFileBytes += record.fileBytes;
      numChunksSaved += record.numChunks;
      numTargetsSaved++;
    }

    if (result.skipped) {
      status.skippedChains.push_back(chainIds[i]);
    } else if (!result.ok) {
      status.failed.push_back({chainIds[i],
                               result.failedTargetId,
                               fmt::format("failed after {} attempts, last error: {}", maxRetries + 1, result.error)});
    }
  }

  status.timestamp = UtcClock::secondsSinceEpoch();
  status.wallTimeMs = elapsedMs(commandBegin);

  std::ofstream statusFile{statusFilePath};
  if (statusFile) statusFile << serde::toJsonString(status, false /*sortKeys*/, true /*prettyFormatting*/);
  if (UNLIKELY(!statusFile)) {
    XLOGF(ERR, "Failed to write dump status file: {}", statusFilePath);
    co_return makeError(StatusCode::kIOError, fmt::format("Failed to write dump status file: {}", statusFilePath));
  }

  if (!status.failed.empty()) {
    co_return makeError(StatusCode::kIOError,
                        fmt::format("{} of {} chains failed, see {}", status.failed.size(), numChains, statusFilePath));
  }

  table.push_back({fmt::format("Shard {}/{} dumped {} of {} total chains ({} skipped without serving target)",
                               shardId,
                               numShards,
                               numChains - status.skippedChains.size(),
                               numTotalChains,
                               status.skippedChains.size())});
  if (!missingChains.empty()) {
    table.push_back({fmt::format("Skipped {} chains of table {} not in routing info", missingChains.size(), *tableId)});
  }
  table.push_back({fmt::format("Metadata of {} chunks on {} targets saved to directory: {}",
                               numChunksSaved,
                               numTargetsSaved,
                               outputDir)});
  table.push_back({fmt::format("Dump status saved to file: {}", statusFilePath)});
  co_return table;
}

}  // namespace

CoTryTask<void> registerDumpChunkMetaHandler(Dispatcher &dispatcher) {
  co_return co_await dispatcher.registerHandler(getParser, dumpChunkMeta);
}

}  // namespace hf3fs::client::cli
