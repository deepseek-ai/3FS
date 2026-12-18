#include "meta/components/MetaCache.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <folly/Random.h>
#include <folly/ScopeGuard.h>
#include <folly/experimental/coro/Collect.h>
#include <folly/hash/SpookyHashV2.h>

#include "common/kv/KeyPrefix.h"
#include "common/monitor/Recorder.h"
#include "common/serde/Serde.h"
#include "common/utils/StringUtils.h"
#include "common/utils/UtcTime.h"
#include "meta/base/Config.h"
#include "meta/store/Utils.h"

namespace hf3fs::meta::server {

namespace {

using meta_cache_directory::Dependency;
using meta_cache_directory::Layout;
using meta_cache_directory::client::Probe;
using meta_cache_directory::client::Validator;
using meta_cache_directory::client::Verdict;

// What the caches retain and their budgets.
ValueCache::Metrics valueMetrics("meta_cache");
ListRangeCache::Metrics listMetrics("meta_cache");

// Latency of each directory validation call (one RDMA batch at most).
monitor::LatencyRecorder validateLatency("meta_cache.validate_latency");

// Latency of the audits of each kind of cached value; the sample count is the
// number of audits. A mismatch is reported by a DFATAL log, not a metric.
monitor::TagSet tagged(std::string_view tag) { return {{monitor::TagKey::kTag, String(tag)}}; }
monitor::LatencyRecorder inodeAudits("meta_cache.audit_latency", tagged("inode"));
monitor::LatencyRecorder dentryAudits("meta_cache.audit_latency", tagged("dentry"));
monitor::LatencyRecorder negativeAudits("meta_cache.audit_latency", tagged("negative"));
monitor::LatencyRecorder listAudits("meta_cache.audit_latency", tagged("list"));

constexpr std::array kCallerNames{"stat_getattr", "stat_lookup", "batchStat", "list", "list_status", "data_sync"};
constexpr std::array
    kOutcomeNames{"client", "hit", "negative", "absent", "stale", "locked", "unavailable", "unusable", "bypass"};

// Lookups: instance=caller, tag=outcome, uid. The key packs the caller and
// the outcome above the uid, as the per-user op counters do.
monitor::TagSet accessTags(monitor::KeyedCountRecorder::Key key) {
  return {{monitor::TagKey::kInstance, kCallerNames[(key >> 40) & 0xff]},
          {monitor::TagKey::kTag, kOutcomeNames[(key >> 32) & 0xff]},
          {monitor::TagKey::kUid, folly::to<std::string>(int32_t(uint32_t(key)))}};
}

monitor::KeyedCountRecorder inodeAccess("meta_cache.inode_access", &accessTags, /*perThread=*/true);
monitor::KeyedCountRecorder dentryAccess("meta_cache.dentry_access", &accessTags, /*perThread=*/true);
monitor::KeyedCountRecorder listAccess("meta_cache.list_access", &accessTags, /*perThread=*/true);

bool hasPrefix(std::string_view key, kv::KeyPrefix prefix) {
  return key.size() >= 4 && key.substr(0, 4) == kv::toStr(prefix);
}

// The cached key families: [prefix(4)][InodeId(8)] and [prefix(4)][parent(8)][name].
enum class Family { None, Inode, Dentry };
Family familyOf(std::string_view key) {
  if (hasPrefix(key, kv::KeyPrefix::Inode)) return key.size() == 12 ? Family::Inode : Family::None;
  if (hasPrefix(key, kv::KeyPrefix::Dentry)) return key.size() > 12 ? Family::Dentry : Family::None;
  return Family::None;
}

uint64_t bucketOf(std::string_view key) { return Dependency::bucketFor(Dependency::Kind::Point, key); }

// The cache key of an INOD or DENT key.
ValueCache::Key cacheKey(std::string_view key) {
  InodeId::Key id;
  std::memcpy(&id, key.data() + 4, sizeof(id));
  if (familyOf(key) == Family::Inode) return ValueCache::Key::inode(InodeId::unpackKey(id));
  return ValueCache::Key::entry(InodeId::unpackKey(id), key.substr(12));
}

std::optional<std::string_view> viewOf(const std::optional<String> &value) {
  if (!value) return std::nullopt;
  return *value;
}

// Only directory entries cache absence.
bool cacheable(std::string_view key, const std::optional<String> &value, int64_t version) {
  return version >= 0 && (value || familyOf(key) != Family::Inode);
}

String valueEvidence(std::optional<std::string_view> value) {
  if (!value) return "absent";
  return fmt::format("bytes={}, hash={:016x}, prefix={}",
                     value->size(),
                     folly::hash::SpookyHashV2::Hash64(value->data(), value->size(), 0),
                     toHexString(value->substr(0, 64)));
}

template <typename T>
Result<MetaCache::Cached<std::optional<T>>> unpack(std::string_view key, Result<ValueCache::Handle> value, bool hit) {
  RETURN_ON_ERROR(value);
  MetaCache::Cached<std::optional<T>> result{std::nullopt, (*value)->readVersion(), hit};
  if (auto bytes = (*value)->value()) {
    auto unpacked = T::newUnpacked(key, *bytes);
    RETURN_ON_ERROR(unpacked);
    result.value = std::move(*unpacked);
  }
  return result;
}

Result<Void> appendListEntries(InodeId parent,
                               const ListRangeCache::Range &range,
                               size_t first,
                               size_t count,
                               std::vector<DirEntry> &out) {
  for (auto index = first; index < first + count; ++index) {
    auto decoded = DirEntry::newUnpacked(DirEntry::packKey(parent, range.name(index)), range.value(index));
    RETURN_ON_ERROR(decoded);
    out.push_back(std::move(*decoded));
  }
  return Void{};
}

}  // namespace

void MetaKeyPolicy::dependenciesOf(std::string_view key, std::vector<Dependency> &out) {
  const auto family = familyOf(key);
  if (family == Family::None) return;
  out.push_back(Dependency::point(key));
  // The parent prefix is what a listing of the parent depends on (see listing()).
  if (family == Family::Dentry) out.push_back(Dependency::prefix(key.substr(0, 12)));
}

Dependency MetaKeyPolicy::listing(InodeId parent) { return Dependency::prefix(DirEntry::packKey(parent, "")); }

MetaCache::MetaCache(Validator &validator, const MetaCacheConfig &config, kv::IKVEngine *refreshEngine)
    : validator_(validator),
      refreshEngine_(refreshEngine),
      unsafeSkipValidationForBenchmark_(config.unsafe_skip_validation_for_benchmark()),
      listPageSize_(config.list_page_size()),
      values_(config.capacity_bytes(), config.shards(), &valueMetrics, config.eviction().policy()),
      ranges_(config.list_capacity_bytes(), config.list_shards(), config.list_page_size(), &listMetrics) {
  values_.setS3Fifo(config.eviction().s3fifo());
}

std::optional<uint64_t> MetaCache::readFloor() const {
  const auto floor = readVersionFloor();
  if (floor == kReadDisabled || auditFused()) return std::nullopt;
  return floor;
}

bool MetaCache::readable(uint64_t bucket) const {
  return unsafeSkipValidationForBenchmark_ || validator_.readable(Layout::shardFor(bucket));
}

void MetaCache::setFillOptions(bool onRead, bool onCommit) {
  fillOnRead_.store(onRead, std::memory_order_relaxed);
  fillOnCommit_.store(onCommit, std::memory_order_relaxed);
}

bool MetaCache::fills(FillSource source, std::string_view key) const {
  const auto &enabled = source == FillSource::Read ? fillOnRead_ : fillOnCommit_;
  return enabled.load(std::memory_order_relaxed) && readReady() && familyOf(key) != Family::None &&
         readable(bucketOf(key));
}

void MetaCache::fill(FillSource source, std::string_view key, const std::optional<String> &value, int64_t version) {
  // Admission is checked again: the switch may have been turned off since.
  if (!fills(source, key) || !cacheable(key, value, version) || uint64_t(version) < readVersionFloor()) return;
  populated_.store(true, std::memory_order_relaxed);
  values_.put(cacheKey(key), uint64_t(version), viewOf(value));
}

void MetaCache::recordAccess(Kind kind, const std::optional<Access> &access, Outcome outcome, int64_t count) {
  if (count <= 0 || !access) return;
  auto &recorder = kind == Kind::Inode ? inodeAccess : kind == Kind::Dentry ? dentryAccess : listAccess;
  recorder.addSample((uint64_t(access->caller) << 40) | (uint64_t(outcome) << 32) | access->uid.toUnderType(), count);
}

void MetaCache::recordAccess(Kind kind, const std::optional<Access> &access, std::span<const Outcome> outcomes) {
  // One sample per distinct outcome: a batch rarely has more than a few.
  if (!access) return;
  std::array<int64_t, size_t(Outcome::kCount)> counts{};
  for (auto outcome : outcomes) ++counts[size_t(outcome)];
  for (size_t index = 0; index < counts.size(); ++index) recordAccess(kind, access, Outcome(index), counts[index]);
}

void MetaCache::checkCacheUsable(IReadOnlyTransaction &txn) {
  XLOGF_IF(FATAL,
           !txn.cacheUsable(),
           "Meta cache read on a transaction that has written or ended; cached values cannot serve "
           "read-your-writes");
}

Status MetaCache::auditMismatch(std::string_view message) {
  auditFused_.store(true, std::memory_order_release);
  // Tests that provoke a mismatch must not abort; production logs DFATAL.
  if (expectedMismatches_.load(std::memory_order_relaxed) > 0) {
    XLOG(CRITICAL, message);
  } else {
    XLOG(DFATAL, message);
  }
  // The retried operation reads FDB: the fuse now bypasses the cache.
  return Status(TransactionCode::kRetryable, "meta cache audit mismatch");
}

void MetaKeyPolicy::committedValues(CommittedValues values, int64_t version) const noexcept {
  // At the largest encodable version a collision cannot raise the bound; do
  // not admit direct mutation values there. Real snapshots remain admissible.
  if (version == std::numeric_limits<int64_t>::max()) return;
  for (const auto &[key, value] : values) cache_.fill(MetaCache::FillSource::Commit, key, value, version);
}

void MetaCache::setAuditOptions(double sampleRate, size_t maxConcurrent) {
  // NaN and nonpositive rates disable sampling. Config validation additionally
  // rejects out-of-range settings before reaching this standalone API.
  auditSampleRate_.store(sampleRate > 0 ? std::min(sampleRate, 1.0) : 0.0, std::memory_order_relaxed);
  auditMaxConcurrent_.store(maxConcurrent, std::memory_order_relaxed);
}

void MetaCache::setReadEnabled(bool enabled) {
  std::lock_guard lock(readStateMutex_);
  if (readEnabled_ == enabled) return;
  readEnabled_ = enabled;
  ++readGeneration_;
  // Both transitions close the gate. A true transition needs a fresh GRV
  // before hits or admission resume; neither transition walks the caches.
  minReadVersion_.store(kReadDisabled, std::memory_order_release);
}

CoTryTask<void> MetaCache::refreshReadVersion() {
  uint64_t generation;
  {
    std::lock_guard lock(readStateMutex_);
    if (!readEnabled_ || minReadVersion_.load(std::memory_order_relaxed) != kReadDisabled) co_return Void{};
    generation = readGeneration_;
  }
  if (!refreshEngine_) co_return makeError(StatusCode::kInvalidConfig, "cache refresh requires a safe control engine");
  // Never use a business transaction: it may have fixed an old snapshot or
  // inherited risky/cached GRV options, and this floor must follow every
  // commit acknowledged before the enable.
  auto txn = refreshEngine_->createReadonlyTransaction();
  auto version = co_await txn->getReadVersion();
  CO_RETURN_ON_ERROR(version);
  if (*version < 0) co_return makeError(StatusCode::kDataCorruption, "negative cache refresh read version");
  uint64_t published;
  {
    std::lock_guard lock(readStateMutex_);
    // A GRV started for an earlier enable must never open a later generation.
    if (!readEnabled_ || readGeneration_ != generation) co_return Void{};
    lastReadVersion_ = std::max(lastReadVersion_, uint64_t(*version));
    minReadVersion_.store(lastReadVersion_, std::memory_order_release);
    published = lastReadVersion_;
  }
  XLOGF(INFO, "Meta cache minimum read version refreshed: {}", published);
  co_return Void{};
}

bool MetaCache::sampleAudit() const {
  if (unsafeSkipValidationForBenchmark_ || auditFused()) return false;
  const auto rate = auditSampleRate_.load(std::memory_order_relaxed);
  return rate > 0 && (rate >= 1 || folly::Random::randDouble01() < rate);
}

bool MetaCache::acquireAudit() {
  auto current = auditsInFlight_.load(std::memory_order_relaxed);
  const auto limit = auditMaxConcurrent_.load(std::memory_order_relaxed);
  while (current < limit) {
    if (auditsInFlight_.compare_exchange_weak(current, current + 1, std::memory_order_relaxed)) return true;
  }
  return false;
}

CoTryTask<void> MetaCache::auditValue(IReadOnlyTransaction &txn,
                                      std::string_view key,
                                      uint64_t bucket,
                                      ValueCache::Handle value) {
  if (!acquireAudit()) co_return Void{};
  const bool inode = familyOf(key) == Family::Inode;
  const auto bytes = value->value();
  const std::string_view kind = inode ? "inode" : bytes ? "dentry" : "negative";
  auto &latency = inode ? inodeAudits : bytes ? dentryAudits : negativeAudits;
  const auto begin = SteadyClock::now();
  auto release = folly::makeGuard([&] {
    auditsInFlight_.fetch_sub(1, std::memory_order_relaxed);
    latency.addSample(SteadyClock::now() - begin);
  });
  // The caller's transaction: an unfixed read version is fixed here, after the
  // immutable handle was selected, and later reads of the request reuse it.
  // Any snapshot at or after the cached read version is a sound comparison,
  // even a risky or cached GRV: a write committed after the cached version is
  // caught by the revalidation below. An older snapshot proves nothing.
  auto version = co_await txn.getReadVersion();
  if (!version || *version < 0 || uint64_t(*version) < value->readVersion()) co_return Void{};
  // Never admit what the audit reads: it is compared, not served.
  auto actual = co_await txn.snapshotGetNoFill(key);
  if (!actual) co_return Void{};
  // Only an unchanged directory can make disagreement evidence of a bug.
  // Checking the original read version also catches a completed concurrent
  // write, even when the new FDB snapshot has already observed that write.
  if (co_await validator_.validateOne(Probe{bucket, value->readVersion()}) != Verdict::Valid ||
      bytes == viewOf(*actual))
    co_return Void{};
  co_return makeError(auditMismatch(fmt::format(
      "Meta cache audit mismatch; local cache reads disabled until restart: kind={}, key={}, cached_version={}, "
      "audit_version={}, cached=[{}], fdb=[{}]",
      kind,
      toHexString(key),
      value->readVersion(),
      *version,
      valueEvidence(bytes),
      valueEvidence(viewOf(*actual)))));
}

CoTryTask<void> MetaCache::auditList(IReadOnlyTransaction &txn,
                                     InodeId parent,
                                     std::string_view prev,
                                     int32_t limit,
                                     std::span<const ListSlice> slices,
                                     uint64_t cacheStamp,
                                     bool more,
                                     bool definiteMore) {
  if (!acquireAudit()) co_return Void{};
  const auto begin = SteadyClock::now();
  auto release = folly::makeGuard([&] {
    auditsInFlight_.fetch_sub(1, std::memory_order_relaxed);
    listAudits.addSample(SteadyClock::now() - begin);
  });
  uint64_t cachedVersion = cacheStamp;
  size_t count = 0;
  for (const auto &slice : slices) {
    cachedVersion = std::max(cachedVersion, slice.range->readVersion);
    count += slice.count;
  }
  // The caller's transaction, under the same rules as auditValue().
  auto version = co_await txn.getReadVersion();
  if (!version || *version < 0 || uint64_t(*version) < cachedVersion) co_return Void{};
  const auto prefix = DirEntry::packKey(parent, "");
  const auto beginKey = DirEntry::packKey(parent, prev);
  const auto endKey = kv::TransactionHelper::prefixListEndKey(prefix);
  auto actual = co_await DirEntryList::snapshotLoadRaw(txn, {beginKey, false}, {endKey, false}, limit);
  if (!actual) co_return Void{};
  bool actualMore = actual->hasMore;
  String unexpectedTail;
  if (actualMore) {
    // FDB can stop exactly at the row limit without proving EOF. One extra
    // read on this same snapshot distinguishes that case from a real tail.
    const auto &cursor = actual->kvs.empty() ? beginKey : actual->kvs.back().key;
    auto tail = co_await DirEntryList::snapshotLoadRaw(txn, {cursor, false}, {endKey, false}, 1);
    if (!tail) co_return Void{};
    actualMore = !tail->kvs.empty();
    if (actualMore && !more) {
      unexpectedTail = fmt::format("unexpected tail key={}, value=[{}]",
                                   toHexString(tail->kvs.front().key),
                                   valueEvidence(tail->kvs.front().value));
    }
  }
  const auto observed = co_await validator_.observe(MetaKeyPolicy::listing(parent).bucket());
  if (observed.verdict != Verdict::Valid || observed.cacheStamp != cacheStamp) co_return Void{};
  size_t index = 0;
  String difference;
  for (const auto &slice : slices) {
    for (auto position = slice.first; position < slice.first + slice.count; ++position) {
      const auto key = DirEntry::packKey(parent, slice.range->name(position));
      const auto value = slice.range->value(position);
      if (index >= actual->kvs.size() || key != actual->kvs[index].key || value != actual->kvs[index].value) {
        difference = fmt::format(
            "index={}, cached_key={}, fdb_key={}, cached=[{}], fdb=[{}]",
            index,
            toHexString(key),
            index < actual->kvs.size() ? toHexString(actual->kvs[index].key) : "absent",
            valueEvidence(value),
            valueEvidence(index < actual->kvs.size() ? std::optional<std::string_view>(actual->kvs[index].value)
                                                     : std::nullopt));
        break;
      }
      ++index;
    }
    if (!difference.empty()) break;
  }
  if (difference.empty() && count < actual->kvs.size()) {
    difference = fmt::format("unexpected entry index={}, key={}, value=[{}]",
                             count,
                             toHexString(actual->kvs[count].key),
                             valueEvidence(actual->kvs[count].value));
  }
  if (difference.empty()) difference = std::move(unexpectedTail);
  // An unfinished cached scan can conservatively report more=true even at
  // EOF. Require a real tail only when the pinned slice contains a successor;
  // a cached EOF claim, by contrast, must always be proved by the fresh read.
  if (difference.empty() && count == actual->kvs.size() && (!actualMore || more) && (!definiteMore || actualMore))
    co_return Void{};
  co_return makeError(auditMismatch(
      fmt::format("Meta cache list audit mismatch; local cache reads disabled until restart: parent={}, prev={}, "
                  "cached_version={}, audit_version={}, stamp={}, cached_count={}, fdb_count={}, cached_more={}, "
                  "definite_more={}, fdb_more={}, difference=[{}]",
                  parent,
                  toHexString(prev),
                  cachedVersion,
                  *version,
                  cacheStamp,
                  count,
                  actual->kvs.size(),
                  more,
                  definiteMore,
                  actualMore,
                  difference)));
}

CoTask<std::vector<bool>> MetaCache::clientCopies(std::span<const String> keys, std::span<const uint64_t> versions) {
  std::vector<bool> current(keys.size(), false);
  const auto floor = readFloor();
  if (versions.size() != keys.size() || unsafeSkipValidationForBenchmark_ || !floor) co_return current;
  // One directory read judges every copy, without the local cache. A copy is
  // judged by its own version: its client received it after the writes
  // labeling it had finished.
  std::vector<uint64_t> buckets;
  buckets.reserve(keys.size());
  for (const auto &key : keys) buckets.push_back(bucketOf(key));
  const auto begin = SteadyClock::now();
  const auto observed = co_await validator_.observe(buckets);
  validateLatency.addSample(SteadyClock::now() - begin);
  // The process floor rejects copies as it rejects local entries.
  for (size_t index = 0; index < keys.size(); ++index) {
    const auto version = versions[index];
    current[index] = version && version >= *floor && Validator::verdictOf(observed[index], version) == Verdict::Valid;
  }
  co_return current;
}

void MetaCache::countClientCopies(std::span<const String> keys, const Access &access) {
  int64_t inodes = 0, entries = 0;
  for (const auto &key : keys) {
    const auto family = familyOf(key);
    if (family == Family::Inode) ++inodes;
    if (family == Family::Dentry) ++entries;
  }
  recordAccess(Kind::Inode, access, Outcome::Client, inodes);
  recordAccess(Kind::Dentry, access, Outcome::Client, entries);
}

CoTask<void> MetaCache::validate(std::span<const String> keys,
                                 std::span<const uint64_t> buckets,
                                 std::span<ValueCache::Handle> entries,
                                 std::span<Outcome> outcomes,
                                 std::vector<bool> &admit) {
  admit.assign(keys.size(), true);
  std::vector<Probe> probes;
  std::vector<size_t> probed;
  for (size_t index = 0; index < keys.size(); ++index) {
    if (!entries[index]) continue;
    if (unsafeSkipValidationForBenchmark_) {
      outcomes[index] = entries[index]->negative() ? Outcome::Negative : Outcome::Hit;
      continue;
    }
    probes.push_back(Probe{buckets[index], entries[index]->readVersion()});
    probed.push_back(index);
  }
  if (probes.empty()) co_return;

  // Every hit is validated in one batch, whatever shard it belongs to. A key
  // under a write in flight (Locked), whose commit is about to invalidate it,
  // or on an unreadable shard is not worth reloading into the cache. This only
  // saves useless fills: every cached value is validated before use anyway.
  const auto begin = SteadyClock::now();
  auto verdicts = co_await validator_.validate(std::move(probes));
  validateLatency.addSample(SteadyClock::now() - begin);
  for (size_t position = 0; position < probed.size(); ++position) {
    const auto index = probed[position];
    outcomes[index] = settle(keys[index], entries[index], verdicts[position]);
    if (verdicts[position] == Verdict::Valid) continue;
    admit[index] = verdicts[position] == Verdict::Stale;
    entries[index].reset();
  }
}

CoTask<Verdict> MetaCache::validateHit(uint64_t bucket, const ValueCache::Entry &entry) {
  const auto begin = SteadyClock::now();
  const auto verdict = co_await validator_.validateOne(Probe{bucket, entry.readVersion()});
  validateLatency.addSample(SteadyClock::now() - begin);
  co_return verdict;
}

ValueCache::Handle MetaCache::cached(std::string_view key, uint64_t floor, Outcome &outcome) {
  const auto lookup = cacheKey(key);
  auto entry = values_.get(lookup);
  outcome = Outcome::Absent;
  if (entry && entry->readVersion() < floor) {
    values_.erase(lookup, entry);
    entry.reset();
    outcome = Outcome::Stale;
  }
  return entry;
}

MetaCache::Outcome MetaCache::settle(std::string_view key, const ValueCache::Handle &entry, Verdict verdict) {
  if (verdict == Verdict::Valid) return entry->negative() ? Outcome::Negative : Outcome::Hit;
  values_.erase(cacheKey(key), entry);
  return verdict == Verdict::Stale    ? Outcome::Stale
         : verdict == Verdict::Locked ? Outcome::Locked
                                      : Outcome::Unavailable;
}

Result<ValueCache::Handle> MetaCache::store(std::string_view key,
                                            uint64_t bucket,
                                            int64_t version,
                                            const std::optional<String> &value,
                                            bool admit) {
  // An uncached entry too: decoding reads the bytes from one owner.
  const bool cached = admit && cacheable(key, value, version) && readable(bucket);
  if (cached) populated_.store(true, std::memory_order_relaxed);
  auto entry = cached ? values_.put(cacheKey(key), uint64_t(version), viewOf(value))
                      : ValueCache::make(cacheKey(key), uint64_t(version), viewOf(value));
  if (!entry) return makeError(StatusCode::kDataCorruption, fmt::format("value of {} too large", toHexString(key)));
  return entry;
}

CoTask<std::vector<Result<ValueCache::Handle>>> MetaCache::load(IReadOnlyTransaction &txn,
                                                                std::span<const String> keys,
                                                                size_t concurrent,
                                                                std::span<Outcome> outcomes) {
  std::vector<uint64_t> buckets;
  buckets.reserve(keys.size());
  for (const auto &key : keys) buckets.push_back(unsafeSkipValidationForBenchmark_ ? 0 : bucketOf(key));
  std::vector<ValueCache::Handle> entries(keys.size());
  std::vector<bool> admit(keys.size(), false);
  // Every slot is assigned below; Result has no default constructor.
  std::vector<Result<ValueCache::Handle>> results(keys.size(), makeError(StatusCode::kUnknown));
  if (const auto floor = readFloor()) {
    for (size_t index = 0; index < keys.size(); ++index) entries[index] = cached(keys[index], *floor, outcomes[index]);
    co_await validate(keys, buckets, entries, outcomes, admit);
    // The reloads of refused keys stay uncached below; this transaction's
    // ordinary reads do not readmit them either.
    if (std::find(admit.begin(), admit.end(), false) != admit.end()) txn.disableCacheFill();
  }

  std::vector<size_t> missed;
  std::vector<size_t> audited;
  std::vector<CoTryTask<void>> audits;
  for (size_t index = 0; index < keys.size(); ++index) {
    if (!entries[index]) {
      missed.push_back(index);
      continue;
    }
    if (sampleAudit()) {
      audited.push_back(index);
      audits.push_back(auditValue(txn, keys[index], buckets[index], entries[index]));
    }
    results[index] = std::move(entries[index]);
  }
  if (!audits.empty()) {
    auto checked = co_await folly::coro::collectAllRange(std::move(audits));
    for (size_t position = 0; position < audited.size(); ++position)
      if (!checked[position]) results[audited[position]] = makeError(std::move(checked[position]).error());
  }

  int64_t version = -1;
  const auto width = std::max<size_t>(concurrent, 1);
  for (size_t first = 0; first < missed.size(); first += width) {
    const auto last = std::min(first + width, missed.size());
    // These misses are admitted below at one version. The transaction's own
    // read hook would fetch the version and fill them again.
    std::vector<Result<std::optional<String>>> loaded;
    if (last == first + 1) {
      loaded.push_back(co_await txn.snapshotGetNoFill(keys[missed[first]]));
    } else {
      std::vector<CoTryTask<std::optional<String>>> tasks;
      tasks.reserve(last - first);
      for (size_t position = first; position < last; ++position)
        tasks.push_back(txn.snapshotGetNoFill(keys[missed[position]]));
      loaded = co_await folly::coro::collectAllRange(std::move(tasks));
    }
    if (first == 0) {
      // The first reads start FDB's read-version future too; it is ready now.
      auto readVersion = co_await txn.getReadVersion();
      if (!readVersion) {
        for (auto index : missed) results[index] = makeError(readVersion.error());
        break;
      }
      version = *readVersion;
    }
    // A transaction that has written reads its own uncommitted values.
    checkCacheUsable(txn);
    for (size_t position = first; position < last; ++position) {
      const auto index = missed[position];
      auto &value = loaded[position - first];
      if (value) {
        results[index] = store(keys[index], buckets[index], version, *value, admit[index]);
      } else {
        results[index] = makeError(std::move(value).error());
      }
    }
  }
  co_return results;
}

CoTryTask<ValueCache::Handle> MetaCache::loadOne(IReadOnlyTransaction &txn, const String &key, Outcome &outcome) {
  outcome = Outcome::Bypass;
  const auto bucket = unsafeSkipValidationForBenchmark_ ? 0 : bucketOf(key);
  bool admit = false;
  if (const auto floor = readFloor()) {
    admit = true;
    if (auto entry = cached(key, *floor, outcome)) {
      if (unsafeSkipValidationForBenchmark_) {
        outcome = entry->negative() ? Outcome::Negative : Outcome::Hit;
      } else {
        const auto verdict = co_await validateHit(bucket, *entry);
        outcome = settle(key, entry, verdict);
        // See validate(): only a plain Stale makes the reload worth caching.
        admit = verdict == Verdict::Valid || verdict == Verdict::Stale;
        if (!admit) txn.disableCacheFill();
      }
      if (servedLocally(outcome)) {
        if (sampleAudit()) CO_RETURN_ON_ERROR(co_await auditValue(txn, key, bucket, entry));
        co_return entry;
      }
    }
  }

  // Admitted below at its own version; the transaction's read hook would fill it again.
  auto value = co_await txn.snapshotGetNoFill(key);
  auto version = co_await txn.getReadVersion();
  CO_RETURN_ON_ERROR(version);
  CO_RETURN_ON_ERROR(value);
  checkCacheUsable(txn);
  co_return store(key, bucket, *version, *value, admit);
}

CoTask<std::vector<Result<MetaCache::Cached<std::optional<Inode>>>>> MetaCache::inodes(IReadOnlyTransaction &txn,
                                                                                       std::span<const InodeId> ids,
                                                                                       size_t concurrent,
                                                                                       std::optional<Access> access) {
  checkCacheUsable(txn);
  std::vector<String> keys;
  keys.reserve(ids.size());
  for (auto id : ids) keys.push_back(Inode::packKey(id));
  std::vector<Outcome> outcomes(ids.size(), Outcome::Bypass);
  auto values = co_await load(txn, keys, concurrent, outcomes);
  recordAccess(Kind::Inode, access, outcomes);

  std::vector<Result<Cached<std::optional<Inode>>>> inodes;
  inodes.reserve(ids.size());
  for (size_t index = 0; index < ids.size(); ++index)
    inodes.push_back(unpack<Inode>(keys[index], std::move(values[index]), servedLocally(outcomes[index])));
  co_return inodes;
}

CoTask<MetaCache::TryInode> MetaCache::tryInode(folly::FunctionRef<IReadOnlyTransaction &()> txn,
                                                InodeId id,
                                                folly::FunctionRef<CoTask<bool>(const Inode &)> predicate,
                                                std::optional<Access> access) {
  auto outcome = Outcome::Bypass;
  SCOPE_EXIT { recordAccess(Kind::Inode, access, outcome); };
  const auto floor = readFloor();
  if (!floor) co_return TryInode{};
  const auto key = Inode::packKey(id);
  auto entry = cached(key, *floor, outcome);
  if (!entry) co_return TryInode{};
  const auto bytes = entry->value();
  if (!bytes) {
    values_.erase(cacheKey(key), entry);
    outcome = Outcome::Absent;
    co_return TryInode{};
  }
  auto inode = Inode::newUnpacked(key, *bytes);
  if (!inode || !co_await predicate(*inode)) {
    outcome = Outcome::Unusable;
    co_return TryInode{};
  }

  const auto bucket = bucketOf(key);
  if (unsafeSkipValidationForBenchmark_) {
    outcome = Outcome::Hit;
  } else {
    const auto verdict = co_await validateHit(bucket, *entry);
    outcome = settle(key, entry, verdict);
    if (verdict != Verdict::Valid) co_return TryInode{.inode = std::nullopt, .admit = verdict == Verdict::Stale};
  }
  if (sampleAudit() && !co_await auditValue(txn(), key, bucket, entry)) co_return TryInode{};
  co_return TryInode{.inode = std::move(*inode)};
}

CoTryTask<MetaCache::Cached<std::optional<Inode>>> MetaCache::inode(IReadOnlyTransaction &txn,
                                                                    InodeId id,
                                                                    std::optional<Access> access) {
  checkCacheUsable(txn);
  const auto key = Inode::packKey(id);
  auto outcome = Outcome::Bypass;
  auto value = co_await loadOne(txn, key, outcome);
  recordAccess(Kind::Inode, access, outcome);
  co_return unpack<Inode>(key, std::move(value), servedLocally(outcome));
}

CoTryTask<MetaCache::Cached<std::optional<DirEntry>>> MetaCache::dirEntry(IReadOnlyTransaction &txn,
                                                                          InodeId parent,
                                                                          std::string_view name,
                                                                          std::optional<Access> access) {
  checkCacheUsable(txn);
  CO_RETURN_ON_ERROR(DirEntry::validateName(name));
  const auto key = DirEntry::packKey(parent, name);
  auto outcome = Outcome::Bypass;
  auto value = co_await loadOne(txn, key, outcome);
  recordAccess(Kind::Dentry, access, outcome);
  co_return unpack<DirEntry>(key, std::move(value), servedLocally(outcome));
}

CoTryTask<MetaCache::ListPage> MetaCache::listFromFdb(IReadOnlyTransaction &txn,
                                                      InodeId parent,
                                                      std::string_view prev,
                                                      int32_t limit,
                                                      std::optional<uint64_t> cacheStamp) {
  const auto floor = cacheStamp ? readVersionFloor() : 0;
  const auto prefix = DirEntry::packKey(parent, "");
  const auto beginKey = DirEntry::packKey(parent, prev);
  const auto endKey = kv::TransactionHelper::prefixListEndKey(prefix);
  auto loaded = co_await DirEntryList::snapshotLoadRaw(txn, {beginKey, false}, {endKey, false}, limit);
  CO_RETURN_ON_ERROR(loaded);
  uint64_t readVersion = 0;
  // Only cache admission needs an explicit version. A previously fixed FDB
  // snapshot must not be labeled with a newer directory stamp.
  if (cacheStamp) {
    auto version = co_await txn.getReadVersion();
    CO_RETURN_ON_ERROR(version);
    if (*version < 0) co_return makeError(StatusCode::kDataCorruption, "negative listing read version");
    readVersion = *version;
    if (uint64_t(*version) < *cacheStamp) cacheStamp.reset();
  }
  ListPage result;
  result.more = loaded->hasMore;
  result.entries.reserve(loaded->kvs.size());
  for (const auto &kv : loaded->kvs) {
    auto entry = DirEntry::newUnpacked(kv.key, kv.value);
    CO_RETURN_ON_ERROR(entry);
    result.entries.push_back(std::move(*entry));
  }
  TopK::entries().add(parent, result.entries.size());
  if (cacheStamp && readable(MetaKeyPolicy::listing(parent).bucket())) {
    ListRangeCache::Range range{String(prev), !loaded->hasMore, *cacheStamp, readVersion, {}, {}};
    size_t bytes = 0;
    for (const auto &kv : loaded->kvs) bytes += kv.key.size() - prefix.size() + kv.value.size();
    range.bytes.reserve(bytes);
    range.ends.reserve(2 * loaded->kvs.size());
    for (const auto &kv : loaded->kvs) range.add(std::string_view(kv.key).substr(prefix.size()), kv.value);
    ranges_.put(parent, std::move(range), floor);
  }
  co_return result;
}

CoTryTask<MetaCache::ListPage> MetaCache::list(IReadOnlyTransaction &txn,
                                               InodeId parent,
                                               std::string_view prev,
                                               int32_t limit,
                                               std::optional<Access> access) {
  checkCacheUsable(txn);
  limit = DirEntryList::alignLimit(limit, listPageSize_);
  auto outcome = Outcome::Bypass;
  SCOPE_EXIT { recordAccess(Kind::List, access, outcome); };
  const auto floor = readFloor();
  if (!floor) co_return co_await listFromFdb(txn, parent, prev, limit, std::nullopt);

  std::vector<ListSlice> slices;
  const size_t budget = limit;
  size_t covered = 0;
  std::string_view cursor = prev;
  bool more = true;
  bool definiteMore = false;
  bool expired = false;

  // Acquire immutable handles before observing the bucket: a concurrent fill
  // after that observation must not contribute unvalidated data to this page.
  while (covered < budget) {
    auto range = ranges_.lookup(parent, cursor);
    if (!range) break;
    if (range->readVersion < *floor) {
      // Reclaim only the encountered obsolete block. The fresh fill also
      // replaces any other obsolete coverage using this version floor.
      ranges_.erase(parent, range);
      expired = true;
      break;
    }
    const auto first = range->upperBound(cursor);
    const size_t available = range->size() - first;
    const size_t count = std::min(available, budget - covered);
    definiteMore = count < available;
    more = count < available || !range->eof;
    covered += count;
    slices.push_back({range, first, count});
    if (!more || covered == budget) break;
    // A finite hit always has an entry strictly after cursor. Its last name
    // becomes the exclusive cursor for the next lookup. An EOF-only block
    // instead ends the loop above and still needs validation.
    cursor = range->last();
  }

  bool complete = covered == budget || !more;
  // Why the cache cannot answer, before the directory is observed.
  // A page the blocks do not fully cover is Absent: it is read from FDB.
  outcome = expired ? Outcome::Stale : complete ? Outcome::Hit : Outcome::Absent;
  std::optional<uint64_t> cacheStamp = 0;  // One stable generation in unsafe mode too.
  if (!unsafeSkipValidationForBenchmark_) {
    const auto begin = SteadyClock::now();
    const auto observed = co_await validator_.observe(MetaKeyPolicy::listing(parent).bucket());
    validateLatency.addSample(SteadyClock::now() - begin);
    if (observed.verdict != Verdict::Valid) {
      // Only complete coverage was a candidate the verdict denies.
      if (outcome == Outcome::Hit)
        outcome = observed.verdict == Verdict::Locked ? Outcome::Locked : Outcome::Unavailable;
      cacheStamp.reset();
      complete = false;
      for (const auto &slice : slices) ranges_.erase(parent, slice.range);
    } else {
      cacheStamp = observed.cacheStamp;
      // A parent-prefix write invalidates every older fragment, including
      // fragments outside this request. No persistent per-parent watermark.
      ranges_.discardOlder(parent, *cacheStamp);
      for (const auto &slice : slices) {
        if (slice.range->cacheStamp != *cacheStamp) {
          outcome = Outcome::Stale;
          complete = false;
        }
      }
    }
  }
  if (!complete) {
    slices.clear();  // Release retired payloads before waiting for FDB.
    co_return co_await listFromFdb(txn, parent, prev, limit, cacheStamp);
  }

  if (sampleAudit())
    CO_RETURN_ON_ERROR(co_await auditList(txn, parent, prev, limit, slices, *cacheStamp, more, definiteMore));

  // All blocks, including an empty EOF proof, share one parent-bucket read.
  // Decode only the selected entries after that validation has succeeded.
  ListPage result;
  result.more = more;
  result.entries.reserve(covered);
  for (const auto &slice : slices) {
    if (auto decoded = appendListEntries(parent, *slice.range, slice.first, slice.count, result.entries); !decoded) {
      // Every block was decoded once before it was cached.
      XLOGF(DFATAL, "Meta cache listing block of {} no longer decodes: {}", parent, decoded.error());
      outcome = Outcome::Absent;
      ranges_.erase(parent, slice.range);
      co_return co_await listFromFdb(txn, parent, prev, limit, cacheStamp);
    }
  }
  TopK::entries().add(parent, result.entries.size());
  result.hit = true;
  co_return result;
}

void MetaCache::erase(std::span<const String> keys) {
  // The directory already fences these keys; dropping them spares the next
  // reader a validation that would fail.
  // A cache that never admitted a value has nothing to drop: spare every
  // write the shard locks, as on a cluster that never enables cached reads.
  if (!populated_.load(std::memory_order_relaxed)) return;
  for (const auto &key : keys)
    if (familyOf(key) != Family::None) values_.erase(cacheKey(key));
}

std::unique_ptr<kv::IReadOnlyTransaction> CacheAwareKVEngine::createReadonlyTransaction() {
  return createReadWriteTransaction();
}

std::unique_ptr<kv::IReadWriteTransaction> CacheAwareKVEngine::createReadWriteTransaction() {
  return meta_cache_directory::client::trackTransaction(base_->createReadWriteTransaction(), writer_, policy_);
}

}  // namespace hf3fs::meta::server
