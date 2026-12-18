#pragma once

#include <folly/Try.h>
#include <folly/experimental/coro/Baton.h>
#include <folly/experimental/coro/Mutex.h>
#include <list>
#include <memory>
#include <vector>

#include "common/utils/Coroutine.h"

namespace hf3fs::storage::client {

// Pending batches stay mutable until their sender has both concurrency permits.
// Each entry is one indivisible batch produced by the caller.
template <typename Params, typename Value>
class PendingReadQueue {
 public:
  explicit PendingReadQueue(uint32_t node)
      : node_(node) {}

  struct Batch {
    Batch(const Params &params, uint32_t node, size_t maxOps, size_t maxBytes)
        : params(params),
          node(node),
          maxOps(maxOps),
          maxBytes(maxBytes) {}

    Params params;
    uint32_t node;
    size_t maxOps;
    size_t maxBytes;
    void append(Value value, size_t numOps, size_t numBytes) {
      entries.push_back(std::move(value));
      ops += numOps;
      bytes += numBytes;
    }

    std::vector<Value> entries{};
    size_t ops = 0;
    size_t bytes = 0;
    folly::coro::Baton done{};
    folly::Try<bool> result{};
    bool bypassSemaphores = false;
  };

  struct EnqueueResult {
    std::shared_ptr<Batch> batch;
    bool sender;
  };

  // Join only if the entire caller batch fits; never split a contribution.
  CoTask<EnqueueResult> enqueue(const Params &params,
                                Value value,
                                size_t ops,
                                size_t bytes,
                                size_t maxOps,
                                size_t maxBytes) {
    auto lock = co_await mutex_.co_scoped_lock();
    std::shared_ptr<Batch> selected;
    for (const auto &batch : pending_) {
      // Subtraction avoids overflow and keeps oversized atomic batches alone.
      if (batch->maxOps == maxOps && batch->maxBytes == maxBytes && batch->params == params && batch->ops <= maxOps &&
          batch->bytes <= maxBytes && ops <= maxOps - batch->ops && bytes <= maxBytes - batch->bytes) {
        selected = batch;
        break;
      }
    }
    bool sender = !selected;
    if (sender) {
      selected = std::make_shared<Batch>(params, node_, maxOps, maxBytes);
    }
    selected->append(std::move(value), ops, bytes);
    if (sender) {
      pending_.push_back(selected);
    }
    co_return EnqueueResult{std::move(selected), sender};
  }

  CoTask<void> seal(std::shared_ptr<Batch> batch) {
    auto lock = co_await mutex_.co_scoped_lock();
    pending_.remove(batch);
  }

 private:
  const uint32_t node_;
  folly::coro::Mutex mutex_;
  std::list<std::shared_ptr<Batch>> pending_;
};

}  // namespace hf3fs::storage::client
