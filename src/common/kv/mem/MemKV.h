#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <folly/Synchronized.h>
#include <folly/lang/Bits.h>
#include <folly/logging/xlog.h>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <queue>
#include <shared_mutex>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include "common/kv/ITransaction.h"
#include "common/utils/Coroutine.h"
#include "common/utils/Result.h"
#include "common/utils/StatusCode.h"
#include "common/utils/String.h"

namespace hf3fs::kv::mem {

inline int32_t memKvDefaultLimit = 25;

class MemKV : public folly::MoveOnly {
 public:
  struct VersionstampedKV {
    std::string key;
    std::string value;
    bool onKey;
    uint32_t offset;

    static VersionstampedKV versionstampedKey(std::string key, uint32_t offset, std::string value) {
      return {key, value, true, offset};
    }

    static VersionstampedKV versionstampedValue(std::string key, std::string value, uint32_t offset) {
      return {key, value, false, offset};
    }
  };

  Result<std::optional<String>> get(std::string_view key, int64_t readVersion) const {
    std::shared_lock<std::shared_mutex> lock(mutex_);

    auto it = map_.find(String(key));
    if (it == map_.end()) {
      return std::optional<String>();
    }

    auto version_it = it->second.upper_bound(readVersion);
    if (version_it != it->second.begin()) {
      --version_it;
      if (version_it->second.has_value()) {
        return std::make_optional(version_it->second.value());
      }
    }
    return std::optional<String>();
  }

  Result<IReadOnlyTransaction::GetRangeResult> getRange(const IReadOnlyTransaction::KeySelector &begin,
                                                        const IReadOnlyTransaction::KeySelector &end,
                                                        int32_t limit,
                                                        int64_t readVersion) const {
    if (limit < 1) {
      limit = memKvDefaultLimit;
    }
    std::shared_lock<std::shared_mutex> lock(mutex_);

    std::vector<IReadOnlyTransaction::KeyValue> kvs;

    if (begin.key > end.key || (begin.key == end.key && !(begin.inclusive && end.inclusive))) {
      return IReadOnlyTransaction::GetRangeResult(std::move(kvs), false);
    }

    auto begin_it = begin.inclusive ? map_.lower_bound(begin.key) : map_.upper_bound(begin.key);
    auto end_it = end.inclusive ? map_.upper_bound(end.key) : map_.lower_bound(end.key);
    while (begin_it != end_it && kvs.size() < (size_t)limit) {
      auto version_it = begin_it->second.upper_bound(readVersion);
      if (version_it != begin_it->second.begin()) {
        --version_it;
        if (version_it->second.has_value()) {
          kvs.emplace_back(begin_it->first, version_it->second.value());
        }
      }
      ++begin_it;
    }

    return IReadOnlyTransaction::GetRangeResult(std::move(kvs), begin_it != end_it);
  }

  Result<int64_t> commit(int64_t readVersion,
                         const std::unordered_set<String> &readKeys,
                         const std::vector<std::pair<String, String>> readRanges,
                         const std::vector<std::pair<String, std::optional<String>>> changes,
                         const std::vector<VersionstampedKV> versionstampedChanges,
                         const std::vector<std::pair<String, String>> writeRanges = {}) {
    // if transaction contains no updates, don't need commit.
    if (changes.empty() && versionstampedChanges.empty() && writeRanges.empty()) {
      return -1;  // return a invalid version
    }
    if (readVersion < 0) {
      return makeError(TransactionCode::kFailed, "MemKV transaction invalid version!");
    }

    std::unique_lock<std::shared_mutex> lock(mutex_);

    // A transaction that started before the oldest kept fence is conflicted
    // conservatively: the pruned fences it may have missed are unknown.
    if (readVersion < prunedFenceVersion_) {
      return makeError(TransactionCode::kConflict, "MemKV transaction conflicts!");
    }

    // check conflict
    for (auto &key : readKeys) {
      auto it = map_.find(key);
      if (it != map_.end()) {
        auto version_it = it->second.upper_bound(readVersion);
        if (version_it != it->second.end()) {
          return makeError(TransactionCode::kConflict, "MemKV transaction conflicts!");
        }
      }
      if (fencedSince(readVersion, key, TransactionHelper::keyAfter(key))) {
        return makeError(TransactionCode::kConflict, "MemKV transaction conflicts!");
      }
    }
    for (auto &range : readRanges) {
      auto it = map_.lower_bound(range.first);
      while (it != map_.end() && it->first < range.second) {
        auto version_it = it->second.upper_bound(readVersion);
        if (version_it != it->second.end()) {
          return makeError(TransactionCode::kConflict, "MemKV transaction conflicts!");
        }
        it++;
      }
      if (fencedSince(readVersion, range.first, range.second)) {
        return makeError(TransactionCode::kConflict, "MemKV transaction conflicts!");
      }
    }

    auto version = ++version_;
    for (auto &range : writeRanges) {
      writeFences_.push_back(WriteFence{range.first, range.second, version});
      pruneWriteFences();
    }
    uint16_t seq = 0;
    for (auto change : versionstampedChanges) {
      Versionstamp(version, seq++).update(change);
      XLOGF_IF(FATAL, change.onKey && map_.contains(change.key), "shouldn't happen");
      map_[change.key][version] = change.value;
    }
    for (auto &change : changes) {
      if (change.second.has_value()) {
        map_[change.first][version] = change.second.value();
      } else {
        map_[change.first][version] = std::nullopt;
      }
    }
    return version;
  }

  int64_t version() const {
    std::shared_lock<std::shared_mutex> lock(mutex_);
    return version_;
  }

  void backup() {
    auto guard = states_.lock();
    std::shared_lock lock(mutex_);
    // Fence history is part of the snapshot: later commits may prune entries
    // that transactions from before this backup still need when replayed.
    guard->push(Backup{version_, writeFences_, prunedFenceVersion_});
  }

  void restore() {
    auto guard = states_.lock();
    auto saved = std::move(guard->front());
    guard->pop();
    restore(std::move(saved));
  }

 private:
  struct Versionstamp {
    std::array<uint8_t, 8> version;
    std::array<uint8_t, 2> seq;

    Versionstamp(uint64_t version, uint16_t seq)
        : version(folly::bit_cast<std::array<uint8_t, 8>>(folly::Endian::big64(version))),
          seq(folly::bit_cast<std::array<uint8_t, 2>>(folly::Endian::big16(seq))) {}

    void update(VersionstampedKV &kv) const {
      auto &str = kv.onKey ? kv.key : kv.value;
      auto offset = kv.offset;
      XLOGF_IF(FATAL, offset + 10 > str.size(), "{} {}", offset, str.size());
      memcpy(str.data() + offset, (char *)this, 10);
    }
  };
  static_assert(sizeof(Versionstamp) == 10);

  // A write conflict range declared without a mutation, like FDB's
  // addWriteConflictRange: it is recorded with its commit version so that
  // later commits whose read set intersects it at an older version conflict.
  struct WriteFence {
    String begin;
    String end;
    int64_t version;
  };

  struct Backup {
    int64_t version;
    std::vector<WriteFence> writeFences;
    int64_t prunedFenceVersion;
  };

  // Bounds the fence log: a fence only matters to transactions that read
  // before it committed, which are short-lived. The oldest fences are dropped
  // and their frontier remembered, so a rare older transaction is conflicted
  // instead of silently losing the fence.
  void pruneWriteFences() {
    if (writeFences_.size() <= kMaxWriteFences) return;
    const auto keepFrom = writeFences_.end() - (kMaxWriteFences / 2);
    prunedFenceVersion_ = std::max(prunedFenceVersion_, std::prev(keepFrom)->version);
    writeFences_.erase(writeFences_.begin(), keepFrom);
  }

  // Whether a write fence committed after readVersion intersects [begin, end).
  bool fencedSince(int64_t readVersion, std::string_view begin, std::string_view end) const {
    for (const auto &fence : writeFences_) {
      if (fence.version > readVersion && fence.begin < end && begin < fence.end) return true;
    }
    return false;
  }

  void restore(Backup saved) {
    std::unique_lock<std::shared_mutex> lock(mutex_);
    version_ = saved.version;
    writeFences_ = std::move(saved.writeFences);
    prunedFenceVersion_ = saved.prunedFenceVersion;

    // remove all modification after version
    auto iter = map_.begin();
    while (iter != map_.end()) {
      auto &values = iter->second;
      auto pos = values.lower_bound(version_ + 1);
      if (pos != values.end()) {
        values.erase(pos, values.end());
      }
      if (values.empty()) {
        map_.erase(iter++);
      } else {
        iter++;
      }
    }
  }

  void clear() {
    std::unique_lock lock(mutex_);
    map_.clear();
    writeFences_.clear();
    prunedFenceVersion_ = 0;
    version_ = 0;
  }

 private:
  friend struct MemKVTestAccess;
  mutable std::shared_mutex mutex_;
  folly::Synchronized<std::queue<Backup>, std::mutex> states_;
  static constexpr size_t kMaxWriteFences = 4096;

  std::map<String, std::map<int64_t, std::optional<String>>, std::less<>> map_;
  std::vector<WriteFence> writeFences_;
  int64_t prunedFenceVersion_ = 0;  // every dropped fence committed at or before this
  int64_t version_ = 0;
};

}  // namespace hf3fs::kv::mem
