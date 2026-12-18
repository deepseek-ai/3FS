#pragma once

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <folly/ScopeGuard.h>
#include <folly/experimental/coro/CurrentExecutor.h>
#include <limits>
#include <map>
#include <mutex>
#include <span>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "common/kv/mem/MemTransaction.h"
#include "fdb/FDBTransaction.h"
#include "meta_cache_directory/client/Writer.h"

namespace hf3fs::meta_cache_directory::client {

// Maps a mutated key to the cache dependencies it invalidates, and hears about
// the keys a tracked transaction committed. A key that maps to nothing is never
// cached, so a transaction touching only such keys commits without contacting
// the directory and reports nothing.
class KeyPolicy {
 public:
  virtual ~KeyPolicy() = default;
  virtual void dependencies(std::string_view key, std::vector<Dependency> &out) const = 0;
  // The keys with dependencies that a transaction just committed successfully.
  // The directory already fences them; this only lets a local cache drop its
  // own copies early.
  virtual void committed(std::span<const String> keys) const = 0;
  // Admission only; these callbacks never replace the transaction's real read.
  // Cache maintenance runs after the read or commit it follows has succeeded
  // and has no failure to report, hence noexcept.
  virtual bool cacheReads(std::string_view) const noexcept { return false; }
  // Whether reads served or admitted through the local cache, and the version
  // labels derived from them, may currently ask for the read version.
  virtual bool readsNeedVersion() const noexcept { return false; }
  virtual void loaded(std::string_view, const std::optional<String> &, int64_t) const noexcept {}
  // The point mutations of a committed transaction by key, an absent value
  // being an explicit clear. Only INOD/DENT keys the attempt mutated exactly
  // once, through set() or clear(), and accepted by cacheCommits() are
  // reported, and only directories advertising same-version collision
  // protection permit their admission. Each value remains validated before use.
  using CommittedValues = std::map<String, std::optional<String>, std::less<>>;
  virtual bool cacheCommits(std::string_view) const noexcept { return false; }
  virtual void committedValues(CommittedValues, int64_t) const noexcept {}
};

// A kv transaction that registers its write set with the directory when it
// commits. It derives from the engine's transaction type (rather than wrapping
// one) so that the retry strategy keeps recognizing it and its native
// retry/backoff path, and it takes over a transaction the kv engine created so
// that the engine's spreading over FDB client threads is preserved.
//
// Mutations are recorded per attempt. A commit that reaches the engine ends
// the attempt, whatever its outcome: the record is cleared, cached reads stop,
// and the engine refuses further use until reset(), a native retry or cancel()
// (IReadWriteTransaction::checkUsable), which clear the record too. A retried
// attempt therefore registers only what it writes again. A commit() refused by
// the Writer before the engine was contacted keeps the attempt: the same write
// set can be committed again.
//
// Committed values are recorded by the set()/clear() overrides below, after
// the engine applied them, for INOD/DENT keys only. Every mutation of such a
// key passes beforeMutation() under that key, including an explicitly
// qualified Base one: set(), clear() and versionstamped values name it
// directly, versionstamped keys can never resolve to INOD/DENT, and INOD/DENT
// range clears are refused (any range clear drops all values regardless). A
// key mutated more than once in an attempt is never reported: concurrent writes
// may complete in another order than the engine applied them, and a bypassing
// or versionstamped write records no value.
template <typename Base>
class TrackedTransaction final : public Base {
 public:
  static_assert(std::is_same_v<Base, kv::FDBTransaction> || std::is_same_v<Base, kv::MemTransaction>,
                "TrackedTransaction supports FDB and MemKV transactions");

  // FDB: takes over the (lazy) transaction the engine created, keeping the
  // engine's choice of FDB client thread. MemKV: a fresh transaction over the
  // store the engine's transaction uses (MemTransaction is not movable).
  template <typename Arg>
  TrackedTransaction(Arg &&base, Writer &writer, const KeyPolicy &policy)
      : Base(std::forward<Arg>(base)),
        writer_(writer),
        policy_(policy) {
    // Cache reads and the Writer's fenced commit preparation ask for the
    // version after reading; let FDB resolve it alongside the first read. With
    // neither in use (no ready read cache, fences skipped) nothing asks for it.
    // Decided once per transaction: a switch flipped meanwhile only costs or
    // saves one request, since getReadVersion() still works on demand.
    if constexpr (std::is_same_v<Base, kv::FDBTransaction>) {
      if (policy_.readsNeedVersion() || writer_.needsReadVersion()) this->prefetchReadVersionOnRead();
    }
  }

  Result<Void> checkMetadataWrite() const override { return Void{}; }

  bool cacheUsable() const override { return cacheUse() != CacheUse::None; }
  void disableCacheFill() override {
    auto expected = CacheUse::Fill;
    cacheUse_.compare_exchange_strong(expected, CacheUse::Read, std::memory_order_acq_rel);
  }
  bool cacheFillAllowed() const override { return cacheUse() == CacheUse::Fill; }
  // Written keys are labeled by exactly the rule that lets their committed
  // values fill the local cache, see committedValues().
  std::optional<uint64_t> committedLabel(std::string_view key) const override {
    std::lock_guard lock(mutex_);
    auto found = committedWrites_.find(key);
    if (found == committedWrites_.end()) return std::nullopt;
    const auto &write = found->second;
    return write.recorded && !write.repeated ? committedLabel_ : 0;
  }

  // One attempt has one read version; every admitted read needs it.
  void setReadVersion(int64_t version) override {
    readVersion_.store(-1, std::memory_order_release);
    Base::setReadVersion(version);
  }
  CoTryTask<int64_t> getReadVersion() override {
    // The remembered version must not outlive the attempt either.
    CO_RETURN_ON_ERROR(this->checkUsable());
    if (const auto known = readVersion_.load(std::memory_order_acquire); known >= 0) co_return known;
    auto version = co_await Base::getReadVersion();
    if (version && *version >= 0) readVersion_.store(*version, std::memory_order_release);
    co_return version;
  }

  CoTryTask<std::optional<String>> get(std::string_view key) override { return read(key, false); }
  CoTryTask<std::optional<String>> snapshotGet(std::string_view key) override { return read(key, true); }
  CoTryTask<std::optional<String>> snapshotGetNoFill(std::string_view key) override { return Base::snapshotGet(key); }

  CoTryTask<void> set(std::string_view key, std::string_view value) override {
    auto result = co_await Base::set(key, value);
    if (result) recordWrite(key, String(value));
    co_return result;
  }
  CoTryTask<void> clear(std::string_view key) override {
    auto result = co_await Base::clear(key);
    if (result) recordWrite(key, std::nullopt);
    co_return result;
  }

  CoTryTask<void> commit() override {
    const auto cancellation = co_await folly::coro::co_current_cancellation_token;
    if (cancellation.isCancellationRequested()) {
      CO_RETURN_ON_ERROR(co_await cancel());
      co_return makeError(TransactionCode::kCanceled);
    }
    if (dependencies_.empty()) {
      auto committed = co_await Base::commit();
      endCacheUse();
      co_return committed;
    }

    auto attempt = co_await writer_.prepare(*this, dependencies_);
    CO_RETURN_ON_ERROR(attempt);
    if (cancellation.isCancellationRequested()) {
      co_await writer_.abandon(std::move(*attempt));
      CO_RETURN_ON_ERROR(co_await cancel());
      co_return makeError(TransactionCode::kCanceled);
    }
    if (!attempt->permitsValid()) {
      co_await writer_.abandon(std::move(*attempt));
      co_return makeError(TransactionCode::kRetryable, "write permit expired before commit");
    }
    auto keys = std::move(keys_);
    const bool fill = attempt->allowsCommitValueCache();
    auto values = fill ? committedValues() : KeyPolicy::CommittedValues{};
    // Kept for committedLabel(); moving costs the hot write path nothing.
    auto written = takeWrites();
    // Keep dependencies until the native commit finishes. An explicitly
    // qualified Base::commit must never reuse this write set without Writer.
    commitAuthorized_ = true;
    SCOPE_EXIT { commitAuthorized_ = false; };
    // Own the commit through its terminal outcome: a cancelled frame must not
    // forget a commit that may already have happened.
    auto committed = co_await folly::coro::co_withCancellation(folly::CancellationToken{}, Base::commit());
    forget(CacheUse::None);
    // The directory fences these keys from here on; dropping the local copies
    // now only spares the next reader a Stale verdict and a reload.
    if (committed) policy_.committed(keys);
    co_await writer_.complete(std::move(*attempt), *this, committed);
    // Only after the directory finish: until then the bucket is LOCKED. The
    // recorded payloads are published without reading the database again.
    uint64_t label = 0;
    if (committed && fill && !values.empty()) {
      if (auto version = Base::getCommittedVersionResult()) {
        // As for the cache fill: never label at the largest encodable version.
        if (*version > 0 && *version != std::numeric_limits<int64_t>::max()) label = uint64_t(*version);
        policy_.committedValues(std::move(values), *version);
      }
    }
    if (committed) {
      std::lock_guard lock(mutex_);
      committedWrites_ = std::move(written);
      committedLabel_ = label;
    }
    co_return committed;
  }
  // The engine's cancel() forgets the attempt through onNativeReset(); a
  // canceled attempt then no longer uses the cache.
  CoTryTask<void> cancel() override {
    auto canceled = co_await Base::cancel();
    endCacheUse();
    co_return canceled;
  }

 private:
  // How far this attempt may use the shared cache; it only ever narrows.
  enum class CacheUse : uint8_t {
    Fill,  // cached values may serve its reads, which are admitted as they happen
    Read,  // no automatic admission any more
    None,  // its reads may observe its own writes, or the attempt has ended
  };
  CacheUse cacheUse() const { return cacheUse_.load(std::memory_order_acquire); }
  void endCacheUse() { cacheUse_.store(CacheUse::None, std::memory_order_release); }

  CoTryTask<std::optional<String>> read(std::string_view key, bool snapshot) {
    const bool admit = cacheFillAllowed() && policy_.cacheReads(key);
    auto value = co_await (snapshot ? Base::snapshotGet(key) : Base::get(key));
    if (value && admit && cacheFillAllowed()) {
      auto version = co_await getReadVersion();
      if (version && cacheFillAllowed()) policy_.loaded(key, *value, *version);
    }
    co_return value;
  }

  Result<Void> beforeMutation(std::string_view key) override {
    // Also reached by explicitly qualified Base mutations. Any mutation makes
    // later reads potentially read-your-writes rather than a durable snapshot.
    endCacheUse();
    std::lock_guard lock(mutex_);
    const auto before = dependencies_.size();
    policy_.dependencies(key, dependencies_);
    if (kv::IReadWriteTransaction::isMetadataKey(key)) {
      const auto added = std::span(dependencies_).subspan(before);
      const auto contains = [&](Dependency::Kind kind, std::string_view dependencyKey) {
        return std::any_of(added.begin(), added.end(), [&](const Dependency &dependency) {
          return dependency.kind == kind && dependency.key == dependencyKey;
        });
      };
      const bool inode = key.starts_with(kv::toStr(kv::KeyPrefix::Inode));
      const bool valid = inode ? key.size() == 12 : key.size() > 12;
      if (!valid || !contains(Dependency::Kind::Point, key) ||
          (!inode && !contains(Dependency::Kind::Prefix, key.substr(0, 12)))) {
        dependencies_.resize(before);
        return makeError(StatusCode::kInvalidArg, "Metadata write policy omitted required point/prefix dependencies");
      }
    }
    if (dependencies_.size() != before) keys_.emplace_back(key);
    // Count every write of an INOD/DENT key, see the class comment.
    if (kv::IReadWriteTransaction::isMetadataKey(key)) {
      if (auto found = writes_.find(key); found != writes_.end()) {
        found->second = Write{.repeated = true, .recorded = false, .value = std::nullopt};
      } else {
        writes_.emplace(String(key), Write{});
      }
    }
    return Void{};
  }
  // After the engine applied this set()/clear(), whose beforeMutation() created
  // the entry: with no other write of the key it is the attempt's final value.
  void recordWrite(std::string_view key, std::optional<String> value) {
    std::lock_guard lock(mutex_);
    auto found = writes_.find(key);
    if (found == writes_.end() || found->second.repeated) return;
    if (found->second.recorded) {
      found->second = Write{.repeated = true, .recorded = false, .value = std::nullopt};
      return;
    }
    if (!policy_.cacheCommits(key)) return;
    found->second.recorded = true;
    found->second.value = std::move(value);
  }
  // The attempt's write record, left without values by committedValues().
  // A range clear makes every value unknown, as it does for the cache fill.
  auto takeWrites() {
    std::lock_guard lock(mutex_);
    auto written = std::move(writes_);
    writes_.clear();
    if (rangeCleared_)
      for (auto &[key, write] : written) write.recorded = false;
    return written;
  }
  KeyPolicy::CommittedValues committedValues() {
    std::lock_guard lock(mutex_);
    KeyPolicy::CommittedValues values;
    if (rangeCleared_) return values;
    for (auto &[key, write] : writes_) {
      if (write.recorded && !write.repeated) values.emplace(key, std::move(write.value));
    }
    return values;
  }
  Result<Void> beforeClearRange(std::string_view begin, std::string_view end) override {
    endCacheUse();
    {
      // INOD/DENT ranges are refused below; stay conservative regardless.
      std::lock_guard lock(mutex_);
      rangeCleared_ = true;
    }
    return Base::beforeClearRange(begin, end);
  }
  Result<Void> beforeCommit() const override {
    std::lock_guard lock(mutex_);
    if (!dependencies_.empty() && !commitAuthorized_) {
      return makeError(StatusCode::kInvalidArg, "Tracked writes must commit through the directory Writer");
    }
    return Void{};
  }
  // The engine's reset(), successful onError() and cancel(), however called.
  void onNativeReset() override { forget(CacheUse::Fill); }
  // Drops the attempt's record; `next` is the cache use from here on.
  void forget(CacheUse next) {
    std::lock_guard lock(mutex_);
    dependencies_.clear();
    keys_.clear();
    writes_.clear();
    if (next != CacheUse::None) {
      committedWrites_.clear();
      committedLabel_ = 0;
    }
    rangeCleared_ = false;
    readVersion_.store(-1, std::memory_order_release);
    cacheUse_.store(next, std::memory_order_release);
  }

  Writer &writer_;
  const KeyPolicy &policy_;
  // Mutations may run concurrently. The caller must join them before
  // commit/retry/reset/cancel, and serialize those lifecycle operations.
  // The flags below are therefore also accessed without this lock by commit().
  mutable std::mutex mutex_;
  std::atomic<CacheUse> cacheUse_{CacheUse::Fill};
  std::atomic<int64_t> readVersion_{-1};
  bool commitAuthorized_ = false;
  std::vector<Dependency> dependencies_;
  std::vector<String> keys_;  // only keys that contributed dependencies
  // Per INOD/DENT key mutated in this attempt.
  struct Write {
    bool repeated = false;  // mutated more than once: never reported
    bool recorded = false;  // value holds what set()/clear() applied
    std::optional<String> value;
  };
  std::map<String, Write, std::less<>> writes_;
  // The last committed attempt's writes and the version labeling those whose
  // values were filled (0: none); cleared when another attempt starts.
  std::map<String, Write, std::less<>> committedWrites_;
  uint64_t committedLabel_ = 0;
  bool rangeCleared_ = false;
};

// Wraps a fresh, untracked transaction created by `engine`, before any mutation.
// Already tracked transactions must not be wrapped again.
// Returns nullptr when the engine produced none; any other transaction type is
// a configuration error.
inline std::unique_ptr<kv::IReadWriteTransaction> trackTransaction(std::unique_ptr<kv::IReadWriteTransaction> txn,
                                                                   Writer &writer,
                                                                   const KeyPolicy &policy) {
  if (!txn) return nullptr;
  if (auto *fdb = dynamic_cast<kv::FDBTransaction *>(txn.get())) {
    return std::make_unique<TrackedTransaction<kv::FDBTransaction>>(std::move(*fdb), writer, policy);
  }
  if (auto *mem = dynamic_cast<kv::MemTransaction *>(txn.get())) {
    return std::make_unique<TrackedTransaction<kv::MemTransaction>>(mem->kv(), writer, policy);
  }
  XLOGF(FATAL, "cache-aware kv engine requires FDB or MemKV transactions");
  return nullptr;
}

}  // namespace hf3fs::meta_cache_directory::client
