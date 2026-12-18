#include "StatCoalescer.h"

#include <exception>
#include <folly/hash/Hash.h>
#include <folly/logging/xlog.h>
#include <string_view>
#include <utility>

#include "common/monitor/Recorder.h"

namespace hf3fs::meta::client {
namespace {
monitor::CountRecorder requests("meta_client.stat_coalesce.requests");
monitor::CountRecorder queries("meta_client.stat_coalesce.queries");
monitor::CountRecorder merged("meta_client.stat_coalesce.merged");

// Count on completion, when the returned inode type is known. These operation
// labels describe query shape, not the caller: by-path maps to FUSE LOOKUP and
// by-inode maps to GETATTR, but non-FUSE MetaClient callers are included too.
void recordCompletion(bool byPath, bool leader, const folly::Try<Result<Inode>> &result) {
  std::string type = "unknown";
  if (result.hasValue() && result.value().hasValue()) {
    const auto &inode = result.value().value();
    if (inode.isDirectory())
      type = "dir";
    else if (inode.isFile())
      type = "file";
    else if (inode.isSymlink())
      type = "symlink";
    else if (inode.isSpecial())
      type = "special";
  }
  const monitor::TagSet tags{{monitor::TagKey::kIo, byPath ? "lookup" : "getattr"}, {monitor::TagKey::kTag, type}};
  requests.addSample(1, tags);
  // The first pending reader leads a fresh query: waiting alone saves no RPC.
  (leader ? queries : merged).addSample(1, tags);
}
}  // namespace

size_t StatCoalescer::Hash::operator()(const Key &key) const {
  // Spread same-path traffic across users/flags without hashing variable-sized
  // tokens/groups. Full credential equality still determines whether keys match.
  return folly::hash::hash_combine(key.user.uid.toUnderType(),
                                   key.user.gid.toUnderType(),
                                   key.flags.toUnderType(),
                                   key.path.parent.u64(),
                                   key.path.path.has_value(),
                                   key.path.path ? std::string_view(key.path.path->native()) : std::string_view{});
}

CoTryTask<Inode> StatCoalescer::stat(StatReq request, Read read) {
  // A leader's cancellation must not cancel the shared read for other callers.
  // Deliberately ignore caller cancellation; every caller waits for its batch.
  // Read exceptions still publish a terminal result and wake all waiters.
  co_return co_await folly::coro::co_withCancellation(CancellationToken{}, run(std::move(request), std::move(read)));
}

CoTryTask<Inode> StatCoalescer::run(StatReq request, Read read) {
  const Key key{request.user, request.path, request.flags};
  const auto shard = shards_.position(Hash{}(key));
  std::shared_ptr<Batch> batch;
  std::shared_ptr<Batch> previous;
  bool leader = false;
  shards_.withLockAt(
      [&](Map &map) {
        auto it = map.find(key);
        if (it == map.end()) {
          batch = std::make_shared<Batch>();
          map.emplace(key, State{batch, nullptr});
          leader = true;
        } else {
          auto &state = it->second;
          if (!state.pending) {
            state.pending = std::make_shared<Batch>();
            previous = state.active;
            leader = true;
          }
          batch = state.pending;
        }
      },
      shard);

  if (!leader) {
    co_await batch->done;
    recordCompletion(key.path.path.has_value(), false, batch->result);
    co_return batch->result.value();
  }

  if (previous) {
    co_await previous->done;
    shards_.withLockAt(
        [&](Map &map) {
          auto it = map.find(key);
          XLOGF_IF(FATAL,
                   it == map.end() || it->second.active != previous || it->second.pending != batch,
                   "StatCoalescer pending batch missing or replaced");
          auto &state = it->second;
          // Seal membership BEFORE starting the next read, including retries.
          state.active = std::exchange(state.pending, nullptr);
        },
        shard);
  }

  // Also catch exceptions thrown while constructing the callback's task.
  try {
    batch->result = folly::Try<Result<Inode>>(co_await read(request));
  } catch (...) {
    batch->result = folly::Try<Result<Inode>>(folly::exception_wrapper(std::current_exception()));
  }
  shards_.withLockAt(
      [&](Map &map) {
        auto it = map.find(key);
        XLOGF_IF(FATAL,
                 it == map.end() || it->second.active != batch,
                 "StatCoalescer active batch missing or replaced");
        if (!it->second.pending) {
          map.erase(it);
        }
      },
      shard);
  // Trigger waiter scheduling/wakeup only after releasing the shard lock.
  batch->done.post();
  recordCompletion(key.path.path.has_value(), true, batch->result);
  // Each caller receives its own copy; FUSE can modify attributes independently.
  co_return batch->result.value();
}

}  // namespace hf3fs::meta::client
