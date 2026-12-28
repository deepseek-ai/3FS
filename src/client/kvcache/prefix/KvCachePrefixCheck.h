#pragma once

#include <array>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>

#include "client/kvcache/KvCachePrefixIndex.h"

namespace hf3fs::kvcache {

/// A table-local CHECK service for root-to-leaf requests. Its client and
/// buffers must outlive outstanding calls. Do not share a table across
/// incompatible reuse domains unless the domain is encoded in each key.
class KvCachePrefixCheck {
 public:
  struct Options {
    std::string traceDir;
    std::chrono::milliseconds pollInterval{1000};
    std::chrono::milliseconds missTtl{1000};
    size_t maxBlocks = 1 << 20;
  };

  using Batch = std::span<KvBlobReadReq>;
  using Timeout = std::optional<uint64_t>;
  using ReadFn = std::function<CoTask<std::vector<KvCachePrefixIndex::ReadResult>>(Batch, bool, Timeout)>;

  static Result<std::unique_ptr<KvCachePrefixCheck>> open(KvCacheClient &client, std::string table, Options options);
  static Result<std::unique_ptr<KvCachePrefixCheck>> open(ReadFn read, std::string table, Options options);
  ~KvCachePrefixCheck();

  /// Routing hint only. Unlike a per-key CHECK this does not touch storage on hits.
  CoTryTask<size_t> check(Batch path, Timeout timeout = std::nullopt);
  /// Populate the supplied buffers and return just the verified, contiguous run.
  CoTryTask<size_t> read(Batch path, Timeout timeout = std::nullopt);

  /// Scan now in addition to the background poll. Returns the number of
  /// matching invalidations (not the number of rows in the input).
  Result<size_t> poll();

 private:
  using Clock = std::chrono::steady_clock;
  using Id = storage::ChunkId;
  using Plan = std::vector<KvCachePrefixIndex::Block>;
  KvCachePrefixCheck(ReadFn read, std::string table, Options options);
  Id id(const KvBlobReadReq &req) const;
  std::shared_ptr<const Plan> readPlan(Batch path);
  void rememberMiss(const Id &key);
  void watch(std::stop_token stop);

  ReadFn read_;
  const std::string idPrefix_;
  const Options options_;
  std::mutex mutex_;
  KvCachePrefixIndex index_;
  // Two recent paths, owned independently of request buffers and index nodes.
  std::array<std::shared_ptr<const Plan>, 2> plans_;
  std::unordered_map<Id, Clock::time_point> missing_;
  // Only cold lookups own tickets. A newer request for the same block
  // supersedes older completions without blocking other tables or roots.
  struct Pending {
    uint64_t ticket;
    storage::ETag deleted;
  };
  std::unordered_map<Id, Pending> pending_;
  uint64_t nextTicket_ = 0;
  void fence(const Id &key, const storage::ETag &etag);

  std::mutex pollMutex_;
  using Stamp = std::pair<std::filesystem::file_time_type, uintmax_t>;
  std::unordered_map<std::filesystem::path, Stamp> processed_;
  std::condition_variable_any wake_;
  std::jthread watcher_;
};

}  // namespace hf3fs::kvcache
