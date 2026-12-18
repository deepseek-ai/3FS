#pragma once

#include <algorithm>
#include <atomic>
#include <boost/intrusive/list.hpp>
#include <cstddef>
#include <cstdint>
#include <deque>

#include "common/utils/RobinHoodUtils.h"

namespace hf3fs::meta::eviction {

// Defaults follow the S3-FIFO authors' reference implementation
// (libCacheSim). Changes apply to later decisions; the queues adapt as
// entries move, the ghost of a shard at its next insertion.
struct S3FifoOptions {
  double smallRatio = 0.1;   // share of each shard's budget, in (0, 1)
  uint32_t promoteHits = 2;  // hits in the small FIFO to enter the main one, 1..3
  double ghostRatio = 0.9;   // ghost hashes per retained entry, in [0, 1]
};

// S3-FIFO (Yang et al., SOSP '23) keeps the entries used again while a scan
// streams through. New keys wait in a small FIFO; only those hit often enough
// before they leave it move to the main FIFO. The others are dropped and their
// key hashes remembered in a ghost FIFO, so a key that returns soon after
// enters the main FIFO directly, once. The main FIFO gives every hit entry
// another pass (up to 3) before evicting it.
// A newer value of a cached key takes the old entry's place and keeps its
// hits. An erased entry that has earned the main FIFO is remembered like one
// dropped from the small FIFO, so a hot value invalidated by a write returns
// there.
// Ghost hashes are not charged to the budget: about 20 bytes each, 0.9 per
// retained entry by default, so memory exceeds the budget by some 10-20% at
// the usual entry sizes.
template <class Entry, class Ops>
class S3FifoQueue {
 public:
  // Saturating hits and the queue: only under the shard lock.
  static constexpr size_t kStateBytes = 1;

  class Tuning {
   public:
    Tuning() { set({}); }
    void set(const S3FifoOptions &options) {
      smallRatio_.store(std::clamp(options.smallRatio, 0.0, 1.0), std::memory_order_relaxed);
      promoteHits_.store(std::clamp<uint32_t>(options.promoteHits, 1, kMaxHits), std::memory_order_relaxed);
      ghostRatio_.store(std::clamp(options.ghostRatio, 0.0, 1.0), std::memory_order_relaxed);
    }

   private:
    friend class S3FifoQueue;
    std::atomic<double> smallRatio_;
    std::atomic<uint8_t> promoteHits_;
    std::atomic<double> ghostRatio_;
  };

  void hit(Entry &entry, const Tuning &) {
    if (hits(entry) < kMaxHits) Ops::state(entry) += 1;
  }

  void insert(Entry &entry, size_t charge, uint64_t hash, const Tuning &tuning) {
    const bool main = recall(hash, tuning);
    Ops::state(entry) = main ? kMain : 0;
    if (main) {
      main_.push_front(entry);
    } else {
      small_.push_front(entry);
      smallBytes_ += charge;
    }
    ++entries_;
  }

  void replace(Entry &old, Entry &fresh, size_t oldCharge, size_t freshCharge, const Tuning &) {
    auto &queue = inMain(old) ? main_ : small_;
    Ops::state(fresh) = Ops::state(old);
    queue.insert(queue.iterator_to(old), fresh);
    queue.erase(queue.iterator_to(old));
    if (!inMain(fresh)) smallBytes_ = smallBytes_ - oldCharge + freshCharge;
  }

  void erase(Entry &entry, size_t charge, const Tuning &tuning) {
    if (inMain(entry) || hits(entry) >= tuning.promoteHits_.load(std::memory_order_relaxed))
      remember(Ops::hash(entry), tuning);
    unlink(entry, charge);
  }

  Entry *evict(size_t budget, const Tuning &tuning) {
    const auto smallBudget = size_t(double(budget) * tuning.smallRatio_.load(std::memory_order_relaxed));
    const auto promoteHits = tuning.promoteHits_.load(std::memory_order_relaxed);
    while (true) {
      if (!small_.empty() && (smallBytes_ >= smallBudget || main_.empty())) {
        auto &oldest = small_.back();
        if (hits(oldest) < promoteHits) {
          remember(Ops::hash(oldest), tuning);
          unlink(oldest, Ops::charge(oldest));
          return &oldest;
        }
        smallBytes_ -= Ops::charge(oldest);
        Ops::state(oldest) = kMain;
        main_.splice(main_.begin(), small_, small_.iterator_to(oldest));
      } else if (!main_.empty()) {
        auto &oldest = main_.back();
        if (!hits(oldest)) {
          unlink(oldest, 0);
          return &oldest;
        }
        Ops::state(oldest) -= 1;
        main_.splice(main_.begin(), main_, main_.iterator_to(oldest));
      } else {
        return nullptr;
      }
    }
  }

 private:
  using List = boost::intrusive::list<Entry, boost::intrusive::constant_time_size<false>>;
  static constexpr uint8_t kMaxHits = 3;
  static constexpr uint8_t kHits = 3;  // the state bits counting hits
  static constexpr uint8_t kMain = 4;

  static uint8_t hits(Entry &entry) { return Ops::state(entry) & kHits; }
  static bool inMain(Entry &entry) { return Ops::state(entry) & kMain; }

  void unlink(Entry &entry, size_t charge) {
    --entries_;
    if (inMain(entry)) {
      main_.erase(main_.iterator_to(entry));
    } else {
      small_.erase(small_.iterator_to(entry));
      smallBytes_ -= charge;
    }
  }

  void remember(uint64_t hash, const Tuning &tuning) {
    const auto ghost = uint32_t(hash);
    ghosts_[ghost] = ghostFront_ + uint32_t(ghostOrder_.size());
    ghostOrder_.push_back(ghost);
    trimGhosts(tuning);
  }

  // Consumes the key's ghost, if any.
  bool recall(uint64_t hash, const Tuning &tuning) {
    // A lowered ratio or a shrunk shard applies before the ghost is consulted.
    trimGhosts(tuning);
    // The position stays in ghostOrder_ until it ages out.
    return ghosts_.erase(uint32_t(hash)) != 0;
  }

  void trimGhosts(const Tuning &tuning) {
    // Positions of consumed or remembered-again hashes count too, which
    // bounds ghostOrder_; the ghost spans the latest `limit` remembered keys.
    const auto limit = size_t(double(entries_) * tuning.ghostRatio_.load(std::memory_order_relaxed));
    while (ghostOrder_.size() > limit) {
      auto found = ghosts_.find(ghostOrder_.front());
      if (found != ghosts_.end() && found->second == ghostFront_) ghosts_.erase(found);
      ghostOrder_.pop_front();
      ++ghostFront_;
    }
  }

  List small_;
  List main_;
  size_t smallBytes_ = 0;
  size_t entries_ = 0;
  // The ghost: the low 32 bits of the key hashes remembered, oldest first,
  // and the latest position of each one not yet consumed. A false match only
  // admits a new key to the main FIFO.
  std::deque<uint32_t> ghostOrder_;
  uint32_t ghostFront_ = 0;  // the position of ghostOrder_.front(), wrapping
  robin_hood::unordered_flat_map<uint32_t, uint32_t> ghosts_;
};

}  // namespace hf3fs::meta::eviction
