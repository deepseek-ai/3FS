#include <folly/logging/xlog.h>
#include <fstream>
#include <iterator>
#include <numeric>
#include <set>
#include <unordered_set>
#include <vector>

#include "AdminEnv.h"
#include "client/cli/common/Dispatcher.h"
#include "client/cli/common/IEnv.h"
#include "client/cli/common/Utils.h"
#include "client/storage/StorageClient.h"
#include "client/storage/blob/StorageClientBlobImpl.h"
#include "common/serde/Serde.h"
#include "common/utils/UtcTime.h"
#include "fbs/meta/Common.h"
#include "fbs/storage/Common.h"

namespace hf3fs::client::cli {
namespace {

std::vector<Path> listFilesFromPath(const Path &path) {
  std::vector<Path> filePaths;

  if (boost::filesystem::is_directory(path)) {
    for (boost::filesystem::directory_iterator iter{path}; iter != boost::filesystem::directory_iterator(); iter++) {
      if (boost::filesystem::is_regular_file(iter->path())) {
        filePaths.push_back(iter->path());
      }
    }
  } else {
    filePaths.push_back(path);
  }

  return filePaths;
}

auto getParser() {
  argparse::ArgumentParser parser("remove-chunks");
  parser.add_argument("-o", "--orphaned-path").default_value(std::string{"orphaned"});
  parser.add_argument("-r", "--do-remove").default_value(false).implicit_value(true);
  parser.add_argument("-b", "--batch-size").default_value(uint32_t{8192}).scan<'u', uint32_t>();
  parser.add_argument("--remove-unreadable").default_value(false).implicit_value(true);
  parser.add_argument("--raw").default_value(false).implicit_value(true).help(
      "bypass the blob layer and operate on raw chunks");
  return parser;
}

/* One file of orphaned chunks on a single chain-target, produced by
   tools/find_orphaned_chunks.py as JSON:

     {"timestamp": <chunkmeta dump time>, "chainId": ..., "targetId": ...,
      "chunks": [{"chunkId": "<hex, '-' separators optional>", "length": ...}, ...]}

   chunkId round-trips through ChunkId::fromString / describe(). */
struct OrphanedChunk {
  SERDE_STRUCT_FIELD(chunkId, storage::ChunkId{});
  SERDE_STRUCT_FIELD(length, uint32_t{});
};

struct OrphanedChunkTable {
  SERDE_STRUCT_FIELD(timestamp, std::time_t{});
  SERDE_STRUCT_FIELD(chainId, storage::ChainId{});
  SERDE_STRUCT_FIELD(targetId, storage::TargetId{});
  SERDE_STRUCT_FIELD(chunks, std::vector<OrphanedChunk>{});
};

bool loadOrphanedFile(const Path &filePath, OrphanedChunkTable &table) {
  std::ifstream inputFile{filePath, std::ios_base::binary};
  if (UNLIKELY(!inputFile)) {
    XLOGF(ERR, "Failed to open file: {}", filePath);
    return false;
  }

  std::string buffer(std::istreambuf_iterator<char>(inputFile), std::istreambuf_iterator<char>{});
  if (UNLIKELY(!inputFile && !inputFile.eof())) {
    XLOGF(ERR, "Failed to read file: {}", filePath);
    return false;
  }

  auto result = serde::fromJsonString(table, buffer);
  if (!result) XLOGF(ERR, "Failed to parse orphaned file {}, error: {}", filePath, result.error());
  return bool(result);
}

/* Removes the orphaned chunks listed by tools/find_orphaned_chunks.py, in three phases:

   1. load and validate all orphaned files: header sanity, file name must match its
      chainId/targetId, no duplicated ids, every chunk id must unpack as a file chunk
      id; then collect the owning inode of every chunk
   2. stat every owning inode against the meta service; the whole command aborts before
      removing anything unless every single inode is confirmed missing (kNotFound)
   3. probe each chunk with a 1-byte read and remove the ones that still exist, in
      batches of --batch-size (dry run by default, pass --do-remove to actually delete)

   Every chain must also exist in this cluster, which rejects orphaned files taken from
   another cluster. Chunks whose read probe fails are skipped unless --remove-unreadable
   is set. */
CoTryTask<Dispatcher::OutputTable> removeChunks(IEnv &ienv,
                                                const argparse::ArgumentParser &parser,
                                                const Dispatcher::Args &args) {
  auto &env = dynamic_cast<AdminEnv &>(ienv);
  ENSURE_USAGE(args.empty());
  ENSURE_USAGE(env.mgmtdClientGetter);
  ENSURE_USAGE(env.metaClientGetter);
  Dispatcher::OutputTable table;

  const auto &orphanedPath = parser.get<std::string>("orphaned-path");
  const auto doRemove = parser.get<bool>("do-remove");
  const auto batchSize = parser.get<uint32_t>("batch-size");
  const auto removeUnreadable = parser.get<bool>("remove-unreadable");
  ENSURE_USAGE(batchSize > 0, "--batch-size must be > 0");

  auto baseClient = env.storageClientGetter();
  storage::client::StorageClient *client = baseClient.get();
  if (parser.get<bool>("--raw")) {
    if (auto *blob = dynamic_cast<storage::client::blob::StorageClientBlobImpl *>(baseClient.get())) {
      client = &blob->getRawClient();
    }
  } else {
    fmt::println(stderr,
                 "Note: running through blob layer (no --raw). Only blob-format chunks "
                 "(Data/Meta/GC/EC prefix) will be removed. Use --raw to operate on raw chunks directly.");
  }

  // phase 1: load and validate orphaned files, collect owning inodes

  const auto now = UtcClock::secondsSinceEpoch();
  std::vector<std::pair<Path, OrphanedChunkTable>> orphanedFiles;
  std::set<meta::InodeId> inodeIds;
  size_t totalOrphanedChunks = 0;

  for (const auto &orphanedFilePath : listFilesFromPath(orphanedPath)) {
    OrphanedChunkTable orphanedTable;
    if (!loadOrphanedFile(orphanedFilePath, orphanedTable)) {
      co_return makeError(StatusCode::kIOError,
                          fmt::format("failed to load orphaned chunks in file: {}", orphanedFilePath));
    }

    if (orphanedTable.chainId == storage::ChainId{} || orphanedTable.targetId == storage::TargetId{} ||
        orphanedTable.timestamp <= 0 || orphanedTable.timestamp > now) {
      co_return makeError(StatusCode::kInvalidArg,
                          fmt::format("invalid header (chainId {}, targetId {}, timestamp {}) in file: {}",
                                      orphanedTable.chainId,
                                      orphanedTable.targetId,
                                      orphanedTable.timestamp,
                                      orphanedFilePath));
    }

    // the producer names files {chainId}-{targetId}.json; a mismatch means the files
    // were renamed or mixed up with another dump
    auto expectedFileName =
        fmt::format("{}-{}.json", orphanedTable.chainId.toUnderType(), orphanedTable.targetId.toUnderType());
    if (orphanedFilePath.filename().string() != expectedFileName) {
      co_return makeError(
          StatusCode::kInvalidArg,
          fmt::format("file name {} does not match its content (expected {})", orphanedFilePath, expectedFileName));
    }

    if (orphanedTable.chunks.empty()) {
      XLOGF(WARN, "Skip orphaned file without chunks: {}", orphanedFilePath);
      continue;
    }

    std::unordered_set<std::string> seenChunkIds;
    seenChunkIds.reserve(orphanedTable.chunks.size());

    for (const auto &chunk : orphanedTable.chunks) {
      // unpack rejects malformed ids and foreign namespaces (e.g. GC): chunks whose
      // owning inode cannot be verified are never ours to delete
      auto metaChunkId = meta::ChunkId::unpack(chunk.chunkId.data());
      if (!metaChunkId) {
        co_return makeError(StatusCode::kInvalidArg,
                            fmt::format("chunk id {} in file {} is not a file chunk id: {}",
                                        chunk.chunkId.describe(),
                                        orphanedFilePath,
                                        metaChunkId.error()));
      }
      if (!seenChunkIds.insert(chunk.chunkId.data()).second) {
        co_return makeError(
            StatusCode::kInvalidArg,
            fmt::format("duplicated chunk id {} in file {}", chunk.chunkId.describe(), orphanedFilePath));
      }
      inodeIds.insert(metaChunkId->inode());
    }

    totalOrphanedChunks += orphanedTable.chunks.size();
    orphanedFiles.emplace_back(orphanedFilePath, std::move(orphanedTable));
  }

  XLOGF(CRITICAL,
        "Loaded {} orphaned chunks owned by {} inodes from {} files in path: {}",
        totalOrphanedChunks,
        inodeIds.size(),
        orphanedFiles.size(),
        orphanedPath);

  // every chain must exist in this cluster: orphaned files from another cluster or from
  // before a chain table rebuild must not be applied here
  CO_RETURN_AND_LOG_ON_ERROR(co_await env.mgmtdClientGetter()->refreshRoutingInfo(/*force=*/true));
  auto routingInfo = env.mgmtdClientGetter()->getRoutingInfo();
  for (const auto &orphanedFile : orphanedFiles) {
    if (!routingInfo->raw()->getChain(orphanedFile.second.chainId)) {
      co_return makeError(
          StatusCode::kInvalidArg,
          fmt::format("chain {} not found in this cluster, file: {}", orphanedFile.second.chainId, orphanedFile.first));
    }
  }

  // phase 2: nothing is removed unless every owning inode is confirmed missing;
  // an inode that is unlinked but not garbage-collected yet still counts as existing

  size_t numCheckedInodes = 0;
  for (const auto inodeId : inodeIds) {
    auto res = co_await env.metaClientGetter()->stat(env.userInfo, inodeId, std::nullopt, false);
    if (res) {
      XLOGF(CRITICAL, "Stop removing since inode {} of orphaned chunks still exists", inodeId);
      co_return makeError(StatusCode::kInvalidArg, fmt::format("inode {} still exists", inodeId));
    }
    if (res.error().code() != MetaCode::kNotFound) {
      // any other error is not a proof of absence
      co_return makeError(res.error().code(), fmt::format("cannot verify inode {}, error: {}", inodeId, res.error()));
    }
    if (++numCheckedInodes % 10'000 == 0) {
      XLOGF(CRITICAL, "Verified {}/{} inodes are removed", numCheckedInodes, inodeIds.size());
    }
  }

  XLOGF(CRITICAL, "All {} owning inodes are confirmed removed", inodeIds.size());

  // phase 3: probe the chunks and remove the ones that still exist, in bounded batches
  // so a huge orphaned file never turns into one oversized RPC

  size_t totalRemainingOrphanedChunks = 0;
  size_t totalRemovedOrphanedChunks = 0;
  size_t totalUnreadableChunks = 0;

  std::vector<uint8_t> readBuffer(batchSize);
  auto ioBuffer = client->registerIOBuffer(&readBuffer[0], readBuffer.size());
  if (!ioBuffer) co_return makeError(ioBuffer.error());

  for (size_t fileIndex = 0; fileIndex < orphanedFiles.size(); fileIndex++) {
    const auto &orphanedFilePath = orphanedFiles[fileIndex].first;
    const auto &orphanedTable = orphanedFiles[fileIndex].second;
    const auto &chunks = orphanedTable.chunks;

    size_t fileRemainingChunks = 0;
    size_t fileRemovedChunks = 0;
    size_t fileUnreadableChunks = 0;

    for (size_t begin = 0; begin < chunks.size(); begin += batchSize) {
      const auto numChunks = std::min(size_t(batchSize), chunks.size() - begin);

      std::vector<storage::client::ReadIO> readIOs;
      readIOs.reserve(numChunks);
      for (size_t i = 0; i < numChunks; i++) {
        readIOs.push_back(client->createReadIO(orphanedTable.chainId,
                                               chunks[begin + i].chunkId,
                                               0 /*offset*/,
                                               1 /*length*/,
                                               &readBuffer[i],
                                               &(*ioBuffer)));
      }

      // send batch read request to check if the orphaned chunks are still there
      co_await client->batchRead(readIOs, flat::UserInfo{});

      std::vector<storage::client::RemoveChunksOp> removeOps;
      removeOps.reserve(numChunks);

      for (const auto &readIO : readIOs) {
        if (readIO.statusCode() == StorageClientCode::kChunkNotFound) {
          XLOGF(DBG, "Orphaned chunk {} on {} does not exist, skipping", readIO.chunkId, readIO.routingTarget.chainId);
        } else if (readIO.statusCode() == StatusCode::kOK || removeUnreadable) {
          removeOps.push_back(client->createRemoveOp(readIO.routingTarget.chainId,
                                                     storage::ChunkId(readIO.chunkId),
                                                     storage::ChunkId(readIO.chunkId, 1),
                                                     1 /*maxNumChunkIdsToProcess*/));

          XLOGF_IF(WARN,
                   readIO.statusCode() != StatusCode::kOK,
                   "Failed to read orphaned chunk {} on {} with error {}, removing it anyway",
                   readIO.chunkId,
                   readIO.routingTarget.chainId,
                   readIO.status());
        } else {
          // a failed probe proves nothing: leave the chunk alone and re-run later, or
          // pass --remove-unreadable after ruling out transient errors
          fileUnreadableChunks++;
          XLOGF(WARN,
                "Failed to read orphaned chunk {} on {} with error {}, skip removing it",
                readIO.chunkId,
                readIO.routingTarget.chainId,
                readIO.status());
        }
      }

      fileRemainingChunks += removeOps.size();

      if (doRemove && !removeOps.empty()) {
        // send batch remove request
        co_await client->removeChunks(removeOps, flat::UserInfo{});

        fileRemovedChunks +=
            std::accumulate(removeOps.begin(), removeOps.end(), size_t{0}, [](size_t s, const auto &op) {
              return s + op.numProcessedChunks();
            });
      }
    }

    totalRemainingOrphanedChunks += fileRemainingChunks;
    totalRemovedOrphanedChunks += fileRemovedChunks;
    totalUnreadableChunks += fileUnreadableChunks;

    if (doRemove) {
      XLOGF(WARN,
            "#{}/{} Removed {}/{} orphaned chunks on {}, file: {}",
            fileIndex + 1,
            orphanedFiles.size(),
            fileRemovedChunks,
            fileRemainingChunks,
            orphanedTable.chainId,
            orphanedFilePath);
    } else {
      XLOGF(WARN,
            "#{}/{} Skip removing {} orphaned chunks in dry run mode, file: {}",
            fileIndex + 1,
            orphanedFiles.size(),
            fileRemainingChunks,
            orphanedFilePath);
    }
  }

  XLOGF(CRITICAL,
        "In total removed {} of {} remaining orphaned chunks among {} chunks found in directory: {}",
        totalRemovedOrphanedChunks,
        totalRemainingOrphanedChunks,
        totalOrphanedChunks,
        orphanedPath);
  XLOGF_IF(CRITICAL,
           totalUnreadableChunks > 0,
           "{} chunks were not removed because the read probe failed; re-run when the cluster is healthy "
           "or pass --remove-unreadable",
           totalUnreadableChunks);

  table.push_back({fmt::format("{} {} of {} remaining orphaned chunks among {} chunks found in directory: {}",
                               doRemove ? "Removed" : "Would remove (dry run)",
                               doRemove ? totalRemovedOrphanedChunks : totalRemainingOrphanedChunks,
                               totalRemainingOrphanedChunks,
                               totalOrphanedChunks,
                               orphanedPath)});
  if (totalUnreadableChunks > 0) {
    table.push_back({fmt::format("{} chunks skipped due to failed read probes", totalUnreadableChunks)});
  }
  co_return table;
}

}  // namespace

CoTryTask<void> registerRemoveChunksHandler(Dispatcher &dispatcher) {
  co_return co_await dispatcher.registerHandler(getParser, removeChunks);
}

}  // namespace hf3fs::client::cli
