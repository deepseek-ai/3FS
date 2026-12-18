#pragma once

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <folly/container/F14Map.h>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

#include "common/utils/Duration.h"
#include "common/utils/UtcTime.h"
#include "fbs/meta/Common.h"

namespace hf3fs::fuse {

// Tracks open file handles independently of kernel LOOKUP/FORGET references.
// Pins may outlive the registry during shutdown; their shared state has no RPCs.
class ReadSessionRegistry {
  struct Open {
    size_t references = 0;
    // When the inode last went from closed to open; later handles do not move it.
    SteadyTime since;
  };
  struct State {
    std::mutex mutex;
    folly::F14ValueMap<meta::InodeId, Open> references;
    size_t peakInodes = 0;
  };

 public:
  class Pin {
   public:
    Pin() = default;
    Pin(const Pin &) = delete;
    Pin &operator=(const Pin &) = delete;
    Pin(Pin &&other) noexcept
        : state_(std::move(other.state_)),
          inode_(other.inode_) {}
    Pin &operator=(Pin &&other) noexcept {
      if (this != &other) {
        reset();
        state_ = std::move(other.state_);
        inode_ = other.inode_;
      }
      return *this;
    }
    ~Pin() { reset(); }

    explicit operator bool() const { return bool(state_); }

   private:
    friend class ReadSessionRegistry;
    Pin(std::shared_ptr<State> state, meta::InodeId inode)
        : state_(std::move(state)),
          inode_(inode) {}

    void reset() {
      if (auto state = std::move(state_)) {
        std::lock_guard lock(state->mutex);
        auto it = state->references.find(inode_);
        assert(it != state->references.end() && it->second.references);
        if (--it->second.references == 0) state->references.erase(it);
      }
    }

    std::shared_ptr<State> state_;
    meta::InodeId inode_{};
  };

  // Every ordinary open is pinned, whatever its access mode: write handles are reported
  // too, so GC does not rely on a write session alone to see them.
  Pin pin(meta::InodeId inode, SteadyTime now = SteadyClock::now()) {
    if (inode.isVirt()) return {};
    std::lock_guard lock(state_->mutex);
    auto &open = state_->references[inode];
    if (open.references++ == 0) open.since = now;
    state_->peakInodes = std::max(state_->peakInodes, state_->references.size());
    return Pin(state_, inode);
  }

  // Distinct inodes open now, whatever their age.
  size_t openInodes() const {
    std::lock_guard lock(state_->mutex);
    return state_->references.size();
  }

  // Lifetime high-water mark, including files opened and closed between reports.
  size_t peakInodes() const {
    std::lock_guard lock(state_->mutex);
    return state_->peakInodes;
  }

  // Inodes open continuously for at least `minAge`. Files closed sooner are never
  // reported: ordinary GC first checks a deleted file only after normal_gc_min_delay,
  // far longer than this age plus one report interval.
  std::vector<meta::InodeId> snapshot(Duration minAge = Duration::zero(), SteadyTime now = SteadyClock::now()) const {
    std::lock_guard lock(state_->mutex);
    // Release an empty table's peak capacity on the periodic scan, not on RELEASE.
    if (state_->references.empty()) {
      state_->references.rehash(0);
      return {};
    }
    std::vector<meta::InodeId> result;
    result.reserve(state_->references.size());
    for (const auto &[inode, open] : state_->references) {
      if (now - open.since >= static_cast<std::chrono::nanoseconds>(minAge)) result.push_back(inode);
    }
    return result;
  }

  // Only look up this batch's candidates. Release the lock between small groups
  // so large report batches do not block OPEN/RELEASE for the whole scan.
  UtcTime resample(std::vector<meta::InodeId> &candidates) const {
    const auto observedAt = UtcTime::now();
    constexpr size_t kLookupBatch = 1024;
    size_t retained = 0;
    for (size_t offset = 0; offset < candidates.size(); offset += kLookupBatch) {
      const auto end = std::min(offset + kLookupBatch, candidates.size());
      std::lock_guard lock(state_->mutex);
      for (size_t i = offset; i < end; ++i) {
        if (state_->references.contains(candidates[i])) candidates[retained++] = candidates[i];
      }
    }
    candidates.resize(retained);
    return observedAt;
  }

 private:
  std::shared_ptr<State> state_ = std::make_shared<State>();
};

}  // namespace hf3fs::fuse
