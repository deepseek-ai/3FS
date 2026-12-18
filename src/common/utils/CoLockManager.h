#pragma once

#include <cassert>
#include <folly/experimental/coro/Baton.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/small_vector.h>
#include <limits>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <tuple>
#include <unordered_map>
#include <utility>

#include "common/utils/Coroutine.h"
#include "common/utils/Shards.h"

namespace hf3fs {

template <std::size_t N = 256>
class CoLockManager {
  struct State {
    std::string tag;
    folly::coro::Baton &baton;
    bool shared;
  };
  using StateIterator = typename std::list<State>::iterator;
  struct Queue {
    std::list<State> states;
    std::size_t owners = 0;
    bool shared = false;

    bool canLock(bool requestShared) const {
      // Do not let a new reader bypass an already queued writer.
      return states.empty() || (shared && requestShared && owners == states.size());
    }
  };
  using Map = robin_hood::unordered_map<std::string, Queue>;

 public:
  struct Guard {
    static constexpr auto kInvalidPos = std::numeric_limits<std::size_t>::max();
    Guard(CoLockManager &manager,
          folly::coro::Baton &baton,
          std::size_t pos,
          std::string key,
          std::string currentTag,
          StateIterator state)
        : manager_(manager),
          baton_(baton),
          pos_(pos),
          key_(std::move(key)),
          currentTag_(std::move(currentTag)),
          state_(state) {}
    Guard(const Guard &) = delete;
    Guard(Guard &&o)
        : manager_(o.manager_),
          baton_(o.baton_),
          pos_(std::exchange(o.pos_, kInvalidPos)),
          key_(std::move(o.key_)),
          currentTag_(std::move(o.currentTag_)),
          state_(o.state_) {}
    ~Guard() {
      if (pos_ != kInvalidPos) {
        if (!locked()) {
          folly::coro::blockingWait(lock());
        }
        manager_.unlock(baton_, pos_, key_, state_);
      }
    }

    // check locked or not.
    bool locked() const { return baton_.ready(); }

    // get current locked tag.
    auto &currentTag() const { return currentTag_; }

    // lock.
    [[nodiscard]] CoTask<void> lock() { co_await baton_; }

   private:
    CoLockManager &manager_;
    folly::coro::Baton &baton_;
    std::size_t pos_;
    std::string key_;
    std::string currentTag_;
    StateIterator state_;
  };

  auto lock(folly::coro::Baton &baton, const std::string &key, const std::string &tag = "") {
    return lockImpl(baton, key, tag, false, false);
  }

  auto lockShared(folly::coro::Baton &baton, const std::string &key, const std::string &tag = "") {
    return lockImpl(baton, key, tag, true, false);
  }

  auto tryLock(folly::coro::Baton &baton, const std::string &key, const std::string &tag = "") {
    return lockImpl(baton, key, tag, false, true);
  }

  auto tryLockShared(folly::coro::Baton &baton, const std::string &key, const std::string &tag = "") {
    return lockImpl(baton, key, tag, true, true);
  }

 private:
  Guard lockImpl(folly::coro::Baton &baton, const std::string &key, const std::string &tag, bool shared, bool tryOnly) {
    auto pos = shards_.position(key);
    auto [acquired, currentTag, state] = shards_.withLockAt(
        [&](Map &map) {
          auto &queue = map.try_emplace(key).first->second;
          auto acquired = queue.canLock(shared);
          if (!acquired && tryOnly) {
            return std::make_tuple(false, queue.states.front().tag, queue.states.end());
          }
          auto state = queue.states.emplace(queue.states.end(), State{tag, baton, shared});
          if (acquired) {
            ++queue.owners;
            queue.shared = shared;
          }
          return std::make_tuple(acquired, acquired && tryOnly ? std::string{} : queue.states.front().tag, state);
        },
        pos);
    if (acquired) {
      baton.post();
    }
    return Guard{*this, baton, acquired || !tryOnly ? pos : Guard::kInvalidPos, key, std::move(currentTag), state};
  }

  void unlock(folly::coro::Baton &baton, size_t pos, const std::string &key, StateIterator state) {
    folly::small_vector<folly::coro::Baton *, 1> next;
    shards_.withLockAt(
        [&](Map &map) {
          auto it = map.find(key);
          if (UNLIKELY(it == map.end())) {
            assert(false);
            return;
          }
          auto &queue = it->second;
          if (UNLIKELY(queue.owners == 0 || &state->baton != &baton)) {
            assert(false);
            return;
          }
          queue.states.erase(state);
          if (--queue.owners != 0) {
            return;
          }
          if (queue.states.empty()) {
            map.erase(it);
            return;
          }
          // Grant one writer or the consecutive reader group at the head of the queue.
          queue.shared = queue.states.front().shared;
          for (auto &waiter : queue.states) {
            if (queue.owners != 0 && (!queue.shared || !waiter.shared)) {
              break;
            }
            ++queue.owners;
            next.push_back(&waiter.baton);
          }
        },
        pos);
    // Posting can resume a coroutine inline, so it must happen outside the shard mutex.
    for (auto *baton : next) {
      baton->post();
    }
  }

 private:
  Shards<Map, N> shards_;
};

}  // namespace hf3fs
