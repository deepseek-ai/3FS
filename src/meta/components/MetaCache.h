#pragma once

#include <atomic>
#include <folly/Function.h>
#include <folly/Utility.h>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include "common/kv/IKVEngine.h"
#include "fbs/meta/ValueCache.h"
#include "meta/components/ListRangeCache.h"
#include "meta/store/DirEntry.h"
#include "meta/store/Inode.h"
#include "meta_cache_directory/client/TrackedTransaction.h"
#include "meta_cache_directory/client/Validator.h"

namespace hf3fs::meta::server {

struct MetaCacheConfig;

enum class MetaCacheCaller : uint8_t { Getattr, Lookup, BatchStat, List, ListStatus, DataSync };
struct MetaCacheAccess {
  MetaCacheCaller caller;
  flat::Uid uid;
};

// Reads of inodes, directory entries and listings, answered by local entries
// validated against the cache directory or by the caller's transaction.
// Answers of different calls are independent: no two calls share a snapshot.
class MetaCache final {
 public:
  using Caller = MetaCacheCaller;
  using Access = MetaCacheAccess;

  // `hit`: answered by a validated local entry. `version` labels the answer.
  template <typename T>
  struct Cached {
    T value;
    uint64_t version = 0;
    bool hit = false;
  };
  struct ListPage {
    std::vector<DirEntry> entries;
    bool more = false;
    bool hit = false;
  };
  // `admit`: whether the caller's fallback read is worth caching.
  struct TryInode {
    std::optional<Inode> inode;
    bool admit = true;
  };

  // `refreshEngine` must provide fresh read versions (no risky causal reads or
  // cached read versions) and outlive the cache. Without it, cached reads
  // cannot be re-enabled once disabled.
  MetaCache(meta_cache_directory::client::Validator &validator,
            const MetaCacheConfig &config,
            kv::IKVEngine *refreshEngine = nullptr);

  // Whether the client's copies of `keys` at `versions` are current.
  CoTask<std::vector<bool>> clientCopies(std::span<const String> keys, std::span<const uint64_t> versions);
  // Call only for the current copies that answer the request.
  static void countClientCopies(std::span<const String> keys, const Access &access);

  CoTryTask<Cached<std::optional<Inode>>> inode(IReadOnlyTransaction &txn,
                                                InodeId id,
                                                std::optional<Access> access = {});
  // Does not load misses from FDB; sampled audits read through `txn()`. The
  // validation follows everything `predicate` awaits.
  CoTask<TryInode> tryInode(folly::FunctionRef<IReadOnlyTransaction &()> txn,
                            InodeId id,
                            folly::FunctionRef<CoTask<bool>(const Inode &)> predicate,
                            std::optional<Access> access = {});
  CoTask<std::vector<Result<Cached<std::optional<Inode>>>>> inodes(IReadOnlyTransaction &txn,
                                                                   std::span<const InodeId> ids,
                                                                   size_t concurrent,
                                                                   std::optional<Access> access = {});
  CoTryTask<Cached<std::optional<DirEntry>>> dirEntry(IReadOnlyTransaction &txn,
                                                      InodeId parent,
                                                      std::string_view name,
                                                      std::optional<Access> access = {});
  // `limit` is rounded up to the list page size.
  CoTryTask<ListPage> list(IReadOnlyTransaction &txn,
                           InodeId parent,
                           std::string_view prev,
                           int32_t limit,
                           std::optional<Access> access = {});

  // Never admit uncommitted mutations or speculative responses such as lazy
  // EOF acknowledgements.
  enum class FillSource { Read, Commit };
  void setFillOptions(bool onRead, bool onCommit);
  bool fills(FillSource source, std::string_view key) const;
  void fill(FillSource source, std::string_view key, const std::optional<String> &value, int64_t version);
  void erase(std::span<const String> keys);

  void setS3Fifo(const ValueCache::S3FifoOptions &options) { values_.setS3Fifo(options); }
  size_t bytes() const { return values_.bytes(); }
  size_t listBytes() const { return ranges_.bytes(); }

  void setAuditOptions(double sampleRate, size_t maxConcurrent);
  bool auditFused() const { return auditFused_.load(std::memory_order_acquire); }
  // Tests holding this log an audit mismatch at CRITICAL instead of DFATAL.
  class ExpectAuditMismatch : folly::MoveOnly {
   public:
    ExpectAuditMismatch() { expectedMismatches_.fetch_add(1, std::memory_order_relaxed); }
    ~ExpectAuditMismatch() { expectedMismatches_.fetch_sub(1, std::memory_order_relaxed); }
  };

  void setReadEnabled(bool enabled);
  CoTryTask<void> refreshReadVersion();
  bool readReady() const { return readFloor().has_value(); }
  uint64_t readVersionFloor() const { return minReadVersion_.load(std::memory_order_acquire); }
  bool skipsValidation() const { return unsafeSkipValidationForBenchmark_; }

 private:
  enum class Outcome : uint8_t {
    Client,  // the client's copy was current
    Hit,
    Negative,
    Absent,
    Stale,
    Locked,
    Unavailable,
    Unusable,  // the cached candidate did not satisfy the caller
    Bypass,    // cached reads were off
    kCount,
  };
  static bool servedLocally(Outcome outcome) { return outcome == Outcome::Hit || outcome == Outcome::Negative; }
  enum class Kind : uint8_t { Inode, Dentry, List };
  static void recordAccess(Kind kind, const std::optional<Access> &access, Outcome outcome, int64_t count = 1);
  static void recordAccess(Kind kind, const std::optional<Access> &access, std::span<const Outcome> outcomes);
  // Terminates the process unless `txn` is open and has written nothing.
  static void checkCacheUsable(IReadOnlyTransaction &txn);
  // Fuses the cache and returns the error that retries the operation.
  Status auditMismatch(std::string_view message);

  struct ListSlice {
    ListRangeCache::Handle range;
    size_t first;
    size_t count;
  };

  // The read-version floor, unless cached reads are off.
  std::optional<uint64_t> readFloor() const;
  // Whether a value loaded now for this bucket could ever validate.
  bool readable(uint64_t bucket) const;
  bool sampleAudit() const;
  bool acquireAudit();
  CoTryTask<void> auditValue(IReadOnlyTransaction &txn,
                             std::string_view key,
                             uint64_t bucket,
                             ValueCache::Handle value);
  CoTryTask<void> auditList(IReadOnlyTransaction &txn,
                            InodeId parent,
                            std::string_view prev,
                            int32_t limit,
                            std::span<const ListSlice> slices,
                            uint64_t cacheStamp,
                            bool more,
                            bool definiteMore);

  CoTryTask<ListPage> listFromFdb(IReadOnlyTransaction &txn,
                                  InodeId parent,
                                  std::string_view prev,
                                  int32_t limit,
                                  std::optional<uint64_t> cacheStamp);
  // Resets the entries that fail; `admit` tells which reloads are worth caching.
  CoTask<void> validate(std::span<const String> keys,
                        std::span<const uint64_t> buckets,
                        std::span<ValueCache::Handle> entries,
                        std::span<Outcome> outcomes,
                        std::vector<bool> &admit);
  CoTask<meta_cache_directory::client::Verdict> validateHit(uint64_t bucket, const ValueCache::Entry &entry);
  // Drops an entry older than `floor`.
  ValueCache::Handle cached(std::string_view key, uint64_t floor, Outcome &outcome);
  // Drops the entry unless the verdict is Valid.
  Outcome settle(std::string_view key, const ValueCache::Handle &entry, meta_cache_directory::client::Verdict verdict);
  // Fails only for a value too large to hold.
  Result<ValueCache::Handle> store(std::string_view key,
                                   uint64_t bucket,
                                   int64_t version,
                                   const std::optional<String> &value,
                                   bool admit);
  CoTask<std::vector<Result<ValueCache::Handle>>> load(IReadOnlyTransaction &txn,
                                                       std::span<const String> keys,
                                                       size_t concurrent,
                                                       std::span<Outcome> outcomes);
  CoTryTask<ValueCache::Handle> loadOne(IReadOnlyTransaction &txn, const String &key, Outcome &outcome);

  static inline std::atomic<int> expectedMismatches_{0};
  static constexpr uint64_t kReadDisabled = std::numeric_limits<uint64_t>::max();

  meta_cache_directory::client::Validator &validator_;
  kv::IKVEngine *const refreshEngine_;
  std::atomic<double> auditSampleRate_{0.0};
  std::atomic<size_t> auditMaxConcurrent_{64};
  std::atomic<size_t> auditsInFlight_{0};
  std::atomic<bool> auditFused_{false};
  // Set before the first value is admitted and never cleared; erase() only
  // skips work while it is false, so a racing admission is safe either way.
  std::atomic<bool> populated_{false};
  std::atomic<bool> fillOnRead_{true};
  std::atomic<bool> fillOnCommit_{true};
  // kReadDisabled while off or waiting for a fresh read version.
  std::atomic<uint64_t> minReadVersion_{0};
  std::mutex readStateMutex_;
  bool readEnabled_ = true;
  uint64_t readGeneration_ = 0;
  uint64_t lastReadVersion_ = 0;
  const bool unsafeSkipValidationForBenchmark_;
  const size_t listPageSize_;
  ValueCache values_;
  ListRangeCache ranges_;
};

// Only INOD and DENT keys are tracked and cached.
class MetaKeyPolicy final : public meta_cache_directory::client::KeyPolicy {
 public:
  explicit MetaKeyPolicy(MetaCache &cache, bool fillReads = true)
      : cache_(cache),
        fillReads_(fillReads) {}

  static void dependenciesOf(std::string_view key, std::vector<meta_cache_directory::Dependency> &out);
  // The dependency shared by every entry under `parent` and by its listing.
  static meta_cache_directory::Dependency listing(InodeId parent);

  void dependencies(std::string_view key, std::vector<meta_cache_directory::Dependency> &out) const override {
    dependenciesOf(key, out);
  }
  void committed(std::span<const String> keys) const override { cache_.erase(keys); }
  bool readsNeedVersion() const noexcept override { return fillReads_ && cache_.readReady(); }
  bool cacheReads(std::string_view key) const noexcept override {
    return fillReads_ && cache_.fills(MetaCache::FillSource::Read, key);
  }
  void loaded(std::string_view key, const std::optional<String> &value, int64_t version) const noexcept override {
    cache_.fill(MetaCache::FillSource::Read, key, value, version);
  }
  bool cacheCommits(std::string_view key) const noexcept override {
    return cache_.fills(MetaCache::FillSource::Commit, key);
  }
  void committedValues(CommittedValues values, int64_t version) const noexcept override;

 private:
  MetaCache &cache_;
  const bool fillReads_;
};

// Transactions that fill the cache and register their writes with the directory.
class CacheAwareKVEngine final : public kv::IKVEngine {
 public:
  CacheAwareKVEngine(std::shared_ptr<kv::IKVEngine> base,
                     meta_cache_directory::client::Writer &writer,
                     MetaCache &cache,
                     bool fillReads = true)
      : base_(std::move(base)),
        writer_(writer),
        cache_(cache),
        policy_(cache, fillReads) {}

  std::unique_ptr<kv::IReadOnlyTransaction> createReadonlyTransaction() override;
  std::unique_ptr<kv::IReadWriteTransaction> createReadWriteTransaction() override;

  std::shared_ptr<kv::IKVEngine> withoutReadFill() const {
    return std::make_shared<CacheAwareKVEngine>(base_, writer_, cache_, false);
  }

 private:
  std::shared_ptr<kv::IKVEngine> base_;
  meta_cache_directory::client::Writer &writer_;
  MetaCache &cache_;
  MetaKeyPolicy policy_;
};

}  // namespace hf3fs::meta::server
