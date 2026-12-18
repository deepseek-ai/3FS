#pragma once
#include <algorithm>
#include <folly/experimental/coro/SharedMutex.h>
#include <folly/small_vector.h>
#include <mutex>
#include <utility>

#include "common/utils/Coroutine.h"
#include "fbs/meta/Common.h"

namespace hf3fs::fuse {
// Lock order: IO gate -> write buffer -> meta-client lease state.
// A writer owns a shared lock until storage completion and local hint publication.
class InodeIoGate {
 public:
  using WriteLock = folly::coro::SharedLock<folly::coro::SharedMutexFair>;
  using TruncateLock = std::unique_lock<folly::coro::SharedMutexFair>;
  using Gates = folly::small_vector<std::pair<meta::InodeId, InodeIoGate *>, 4>;
  using WriteLocks = folly::small_vector<WriteLock, 4>;
  folly::coro::SharedMutexFair mutex;
  // The caller supplies one gate per inode. Only this small, deduplicated list is sorted.
  static CoTask<WriteLocks> lockWrites(Gates gates) {
    std::sort(gates.begin(), gates.end(), [](const auto &lhs, const auto &rhs) { return lhs.first < rhs.first; });
    WriteLocks locks;
    locks.reserve(gates.size());
    // One lock per inode and a stable order avoid recursive reader acquisition
    // behind a waiting writer and cycles between multi-inode IO Ring batches.
    for (auto &[id, gate] : gates) locks.push_back(co_await gate->mutex.co_scoped_lock_shared());
    co_return locks;
  }
};
}  // namespace hf3fs::fuse
