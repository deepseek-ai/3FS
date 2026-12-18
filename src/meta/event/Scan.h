#pragma once

#include <fmt/core.h>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "common/kv/IKVEngine.h"
#include "common/kv/ITransaction.h"
#include "common/utils/Coroutine.h"
#include "common/utils/Duration.h"
#include "common/utils/Result.h"
#include "meta/store/DirEntry.h"
#include "meta/store/Inode.h"

namespace hf3fs::meta::server {

template <typename T>
class ScanCursor;

class MetaScan {
 public:
  struct Options {
    // passed through to snapshotGetRange as row limit; -1 means unlimited rows,
    // FDB still bounds each round by the streaming mode's byte target
    int items_per_getrange = -1;
    double backoff_min_wait = 0.1;   // 100ms
    double backoff_max_wait = 5;     // 5s
    double backoff_total_wait = 60;  // 60s
    // log level
    std::string logging;
    // create FDB client with given config path
    std::string fdb_cluster_file;
  };

  // the key space under each prefix is split into one shard per byte value
  static constexpr size_t kNumShards = 256;

  MetaScan(Options options,
           std::shared_ptr<kv::IKVEngine> kvEngine = {} /* create new fdb client if kvEngine is not set */);
  ~MetaScan();

  // Cursors reference the KV engine owned by this MetaScan and must not
  // outlive it: join all coroutines driving cursors before destroying it.
  ScanCursor<Inode> inodeCursor(size_t shard);
  ScanCursor<DirEntry> dirEntryCursor(size_t shard);

  kv::IKVEngine &kvEngine() { return *kvEngine_; }

 private:
  void createKVEngine();

  Options options_;
  std::optional<std::jthread> fdbNetwork_;
  std::shared_ptr<kv::IKVEngine> kvEngine_;
};

// Per-shard pull cursor.
// - next() returns one batch per call; an empty vector means the shard is
//   exhausted, errors are reported via Result.
// - Owns its read-only transaction: resets it every 3s and on kTooOld, retries
//   each round with exponential backoff (backoff_* options) before giving up.
// - Aborts the process if a key/value fails to deserialize.
// - Not thread-safe: drive one cursor from one coroutine, and keep it alive
//   across co_await (do not call next() on a temporary).
template <typename T>
class ScanCursor {
 public:
  struct Stats {
    uint64_t rounds = 0;   // successful getRange rounds
    uint64_t retries = 0;  // failed getRange rounds, retried with backoff
  };

  CoTryTask<std::vector<T>> next();

  const Stats &stats() const { return stats_; }

 private:
  friend class MetaScan;

  struct KeyRange {
    std::string begin;
    std::string end;
    bool hasMore = true;

    CoTryTask<kv::IReadOnlyTransaction::GetRangeResult> snapshotGetRange(kv::IReadOnlyTransaction &txn, int32_t limit);

    std::string describe() const {
      return fmt::format("[begin {:02x}, end {:02x}, hasMore {}]", fmt::join(begin, ""), fmt::join(end, ""), hasMore);
    }
  };

  ScanCursor(std::shared_ptr<kv::IKVEngine> kvEngine, MetaScan::Options options, std::string_view prefix, size_t shard);

  MetaScan::Options options_;
  std::shared_ptr<kv::IKVEngine> kvEngine_;
  size_t shard_;
  KeyRange range_;
  std::unique_ptr<kv::IReadOnlyTransaction> txn_;
  RelativeTime txnCreateTime_{};
  size_t total_ = 0;
  Stats stats_;
};

extern template class ScanCursor<Inode>;
extern template class ScanCursor<DirEntry>;

}  // namespace hf3fs::meta::server
