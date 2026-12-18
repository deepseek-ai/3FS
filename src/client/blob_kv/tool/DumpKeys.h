#pragma once

#include <filesystem>
#include <folly/Executor.h>

#include "client/blob_kv/KeyStore.h"
#include "client/blob_kv/TableScan.h"

namespace hf3fs::blob_kv::tool {

// Each process lists at most this many SSD key chains at once; total load scales with the process count.
constexpr uint32_t kMaxDumpChainConcurrency = 32;

struct DumpKeysOptions {
  std::filesystem::path outputDir;  // Receives chain-<id>.parquet per selected SSD key chain.
  uint32_t pageSize = 512;
  uint32_t chainConcurrency = 16;
  uint64_t timeoutUs = (48_h).asUs().count();
  // Shard i of n owns the chains at positions i, i+n, ... of the sorted key chain list.
  uint32_t shardIndex = 0;
  uint32_t shardCount = 1;
  // Skip tombstones. Undecodable records are still written: their liveness is unknown.
  bool liveOnly = false;
  // Also write storage-layer and layout columns (chain, versions, ETag, HDD locations). They follow the on-disk
  // format and are for troubleshooting only, not a stable output.
  bool internalColumns = false;

  Result<Void> validate() const;
};

struct DumpKeysResult {
  uint64_t chainsWritten = 0;
  uint64_t chainsSkipped = 0;  // Output file already present from an earlier run.
  uint64_t keys = 0;           // Rows written; includes tombstones unless liveOnly.
};

// Writes one row per listed MetaChunk (tombstones included) to one Parquet file per
// SSD key chain: the key and the decoded KeyRecord's public fields (tombstone, value
// size, CRC, create time, tags), plus listing and layout fields with internalColumns.
// Records above the inline threshold are read per page; keys removed after listing are
// skipped. Undecodable records keep their key, with null KeyRecord columns and
// decode_error set. HDD data is never read.
// This is an observation, not a snapshot. Files are renamed into place only after a
// complete chain, and existing files are skipped, so rerunning resumes failed chains.
// The directory records the options that shaped its files (_dump_options); shards and
// reruns with other options fail before writing.
// Parquet encoding and file IO run on writeExecutor, away from RPC threads.
CoTryTask<DumpKeysResult> dumpTableKeys(KeyStore &keyStore,
                                        Uuid table,
                                        TableConfig config,
                                        DumpKeysOptions options,
                                        folly::Executor::KeepAlive<> writeExecutor);

}  // namespace hf3fs::blob_kv::tool
