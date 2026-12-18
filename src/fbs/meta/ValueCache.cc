#include "fbs/meta/ValueCache.h"

#include <algorithm>
#include <cstring>
#include <fmt/format.h>
#include <folly/container/F14Set.h>
#include <folly/hash/Hash.h>
#include <folly/memory/Malloc.h>
#include <limits>
#include <new>

#include "common/utils/MurmurHash3.h"

namespace hf3fs::meta {

namespace {
static_assert(sizeof(ValueCache::Entry) == 32);

// Shapes: an inode, a raw name of 0 to 16 bytes, a name digest.
constexpr uint8_t kInodeShape = 0;
constexpr size_t kInlineName = 16;
constexpr uint8_t kDigestShape = kInlineName + 2;
constexpr size_t kMaxValue = (size_t(1) << 21) - 1;
// The index share of an entry: one 8-byte F14 slot at its usual load, plus
// chunk headers.
constexpr size_t kIndexBytes = 16;

size_t keySize(uint8_t shape) {
  return sizeof(uint64_t) + (shape == kInodeShape ? 0 : shape == kDigestShape ? 16 : shape - 1);
}

uint64_t hashOf(uint8_t shape, const char *key) {
  uint64_t words[3] = {};
  std::memcpy(words, key, keySize(shape));
  return folly::hash::hash_128_to_64(folly::hash::hash_128_to_64(words[0], words[1] ^ shape), words[2]);
}

// Retained amounts are cumulative per-thread counters, summed when collected.
monitor::CountRecorder retained(std::string name, std::optional<std::string_view> tag = std::nullopt) {
  std::optional<monitor::TagSet> tags;
  if (tag) tags = monitor::TagSet{{monitor::TagKey::kTag, String(*tag)}};
  return monitor::CountRecorder(name, tags, /*resetWhenCollect=*/false);
}
}  // namespace

ValueCache::Key ValueCache::Key::inode(InodeId id) {
  Key key;
  key.shape_ = kInodeShape;
  const auto raw = id.u64();
  std::memcpy(key.bytes_.data(), &raw, sizeof(raw));
  key.hash_ = hashOf(key.shape_, key.bytes_.data());
  return key;
}

ValueCache::Key ValueCache::Key::entry(InodeId parent, std::string_view name) {
  Key key;
  const auto raw = parent.u64();
  std::memcpy(key.bytes_.data(), &raw, sizeof(raw));
  if (name.size() <= kInlineName) {
    key.shape_ = uint8_t(name.size() + 1);
    std::memcpy(key.bytes_.data() + sizeof(raw), name.data(), name.size());
  } else {
    key.shape_ = kDigestShape;
    MurmurHash3_x64_128(name.data(), int(name.size()), 0, key.bytes_.data() + sizeof(raw));
  }
  key.hash_ = hashOf(key.shape_, key.bytes_.data());
  return key;
}

std::optional<std::string_view> ValueCache::Entry::value() const {
  if (negative_) return std::nullopt;
  return std::string_view(key() + keySize(shape_), valueSize_);
}

size_t ValueCache::Entry::allocated() const { return sizeof(Entry) + keySize(shape_) + valueSize_ + stateBytes_; }

void intrusive_ptr_release(const ValueCache::Entry *entry) {
  if (entry->refs_.fetch_sub(1, std::memory_order_acq_rel) != 1) return;
  const auto size = entry->allocated();
  auto *owned = const_cast<ValueCache::Entry *>(entry);
  owned->~Entry();
  folly::sizedFree(owned, size);
}

size_t ValueCache::Hash::operator()(const Entry *entry) const { return hashOf(entry->shape_, entry->key()); }

bool ValueCache::Equal::operator()(const Key &key, const Entry *entry) const {
  return key.shape_ == entry->shape_ && std::memcmp(key.bytes_.data(), entry->key(), keySize(key.shape_)) == 0;
}

bool ValueCache::Equal::operator()(const Entry *a, const Entry *b) const {
  return a->shape_ == b->shape_ && std::memcmp(a->key(), b->key(), keySize(a->shape_)) == 0;
}

ValueCache::Metrics::Metrics(std::string_view prefix)
    : bytes_(retained(fmt::format("{}.bytes", prefix))),
      entries_{retained(fmt::format("{}.entries", prefix), "inode"),
               retained(fmt::format("{}.entries", prefix), "dentry"),
               retained(fmt::format("{}.entries", prefix), "negative")},
      capacity_(retained(fmt::format("{}.capacity_bytes", prefix))) {}

ValueCache::Metrics::Kind ValueCache::Metrics::kindOf(const Entry &entry) {
  if (entry.negative_) return kNegative;
  return entry.shape_ == kInodeShape ? kInode : kDentry;
}

template <class Queue>
struct ValueCache::Shards<Queue>::Shard {
  Queue queue;
  folly::F14ValueSet<Entry *, Hash, Equal> index;
  size_t bytes = 0;
  size_t budget = 0;
};

template <class Queue>
ValueCache::Shards<Queue>::Shards(size_t capacityBytes, size_t count)
    : mask_(count - 1) {
  static_assert(Queue::kStateBytes <= 1, "Entry::stateBytes_ has 1 bit");
  shards_.reserve(count);
  for (size_t i = 0; i < count; ++i) {
    auto shard = std::make_unique<SynchronizedShard>();
    shard->lock()->budget = capacityBytes / count;
    shards_.push_back(std::move(shard));
  }
}

template <class Queue>
typename ValueCache::Shards<Queue>::SynchronizedShard &ValueCache::Shards<Queue>::shardFor(const Key &key) {
  // F14 takes its chunk index from the low bits.
  return *shards_[(key.hash_ >> 32) & mask_];
}

template <class Queue>
size_t ValueCache::Shards<Queue>::bytes() const {
  size_t total = 0;
  for (const auto &shard : shards_) total += shard->lock()->bytes;
  return total;
}

template <class Queue>
size_t ValueCache::Shards<Queue>::capacity() const {
  return shards_.empty() ? 0 : shards_.size() * shards_.front()->lock()->budget;
}

template <class Queue>
ValueCache::Handle ValueCache::Shards<Queue>::get(const Key &key) {
  auto shard = shardFor(key).lock();
  auto found = shard->index.find(key);
  if (found == shard->index.end()) return {};
  auto &entry = **found;
  shard->queue.hit(entry, tuning);
  return Handle(&entry);
}

template <class Queue>
ValueCache::Handle ValueCache::Shards<Queue>::put(const Key &key,
                                                  uint64_t version,
                                                  std::optional<std::string_view> value,
                                                  Metrics *metrics) {
  // Copy the bytes outside the lock.
  auto result = make(key, version, value, Queue::kStateBytes);
  if (!result) return result;
  auto &entry = const_cast<Entry &>(*result);
  const auto need = Ops::charge(entry);
  auto &synchronized = shardFor(key);
  Change change(metrics);
  {
    auto shard = synchronized.lock();
    auto found = shard->index.find(key);
    auto *old = found == shard->index.end() ? nullptr : *found;
    // A delayed snapshot fill must not replace a newer cached value. The
    // caller still receives its own snapshot, even when it is not admitted.
    if (old && old->readVersion_ > version) return result;
    const auto oldCharge = old ? Ops::charge(*old) : 0;
    if (shard->budget == 0 || need > shard->budget) {
      if (old) {
        shard->queue.erase(*old, oldCharge, tuning);
        remove(*shard, *old, oldCharge, change);
      }
      return result;
    }
    if (old) {
      shard->queue.replace(*old, entry, oldCharge, need, tuning);
      remove(*shard, *old, oldCharge, change);
    } else {
      shrink(*shard, shard->budget - need, change);
      shard->queue.insert(entry, need, key.hash_, tuning);
    }
    shard->index.insert(&entry);
    intrusive_ptr_add_ref(&entry);
    shard->bytes += need;
    change.bytes += int64_t(need);
    ++change.entries[Metrics::kindOf(entry)];
    // A replacement keeps its place and may have grown.
    if (old) shrink(*shard, shard->budget, change);
  }
  return result;
}

template <class Queue>
void ValueCache::Shards<Queue>::erase(const Key &key, const Entry *only, Metrics *metrics) {
  auto &synchronized = shardFor(key);
  Change change(metrics);
  {
    auto shard = synchronized.lock();
    auto found = shard->index.find(key);
    if (found == shard->index.end() || (only && *found != only)) return;
    auto &entry = **found;
    const auto charge = Ops::charge(entry);
    shard->queue.erase(entry, charge, tuning);
    remove(*shard, entry, charge, change);
  }
}

template <class Queue>
size_t ValueCache::Shards<Queue>::evict(size_t maxEntries, Metrics *metrics) {
  size_t evicted = 0;
  for (auto &synchronized : shards_) {
    if (evicted == maxEntries) break;
    Change change(metrics);
    {
      auto shard = synchronized->lock();
      for (; evicted < maxEntries; ++evicted) {
        auto *victim = shard->queue.evict(shard->budget, tuning);
        if (!victim) break;
        remove(*shard, *victim, Ops::charge(*victim), change);
      }
    }
  }
  return evicted;
}

template <class Queue>
void ValueCache::Shards<Queue>::shrink(Shard &shard, size_t limit, Change &change) {
  while (shard.bytes > limit) {
    auto *victim = shard.queue.evict(shard.budget, tuning);
    if (!victim) return;
    remove(shard, *victim, Ops::charge(*victim), change);
  }
}

template <class Queue>
void ValueCache::Shards<Queue>::remove(Shard &shard, Entry &entry, size_t charge, Change &change) {
  shard.bytes -= charge;
  change.bytes -= int64_t(charge);
  --change.entries[Metrics::kindOf(entry)];
  shard.index.erase(&entry);
  change.retired.push_back(entry);
}

template <size_t I, class Self, class F>
decltype(auto) ValueCache::visit(Self &self, F &&f) {
  // A chain of predictable branches, inlined, rather than std::visit's table
  // of calls.
  if constexpr (I + 1 == std::variant_size_v<AnyShards>) {
    return f(*std::get_if<I>(&self.shards_));
  } else {
    if (auto *shards = std::get_if<I>(&self.shards_)) return f(*shards);
    return visit<I + 1>(self, std::forward<F>(f));
  }
}

ValueCache::ValueCache(size_t capacityBytes, size_t shardCount, Metrics *metrics, Eviction eviction)
    : metrics_(metrics) {
  size_t count = 1;
  while (count < std::max<size_t>(shardCount, 1)) count <<= 1;
  switch (eviction) {
    case Eviction::LRU:
      shards_.emplace<size_t(Eviction::LRU)>(capacityBytes, count);
      break;
    case Eviction::S3FIFO:
      shards_.emplace<size_t(Eviction::S3FIFO)>(capacityBytes, count);
      break;
  }
  if (metrics_) metrics_->capacity_.addSample(int64_t(capacityBytes / count * count));
}

ValueCache::~ValueCache() {
  // The index holds a reference to each entry: evict releases them, and takes
  // their share back from the process-wide metrics.
  evict(std::numeric_limits<size_t>::max());
  if (metrics_) metrics_->capacity_.addSample(-int64_t(visit(*this, [](auto &shards) { return shards.capacity(); })));
}

ValueCache::Change::~Change() {
  retired.clear_and_dispose([](Entry *entry) { intrusive_ptr_release(entry); });
  if (!metrics) return;
  if (bytes) metrics->bytes_.addSample(bytes);
  for (size_t kind = 0; kind < Metrics::kKinds; ++kind)
    if (entries[kind]) metrics->entries_[kind].addSample(entries[kind]);
}

size_t ValueCache::bytes() const {
  return visit(*this, [](const auto &shards) { return shards.bytes(); });
}

size_t ValueCache::Ops::charge(const Entry &entry) { return folly::goodMallocSize(entry.allocated()) + kIndexBytes; }

uint8_t &ValueCache::Ops::state(Entry &entry) { return *(reinterpret_cast<uint8_t *>(&entry) + entry.allocated() - 1); }

void ValueCache::setS3Fifo(const S3FifoOptions &options) {
  visit(*this, [&](auto &shards) {
    if constexpr (requires { shards.tuning.set(options); }) shards.tuning.set(options);
  });
}

ValueCache::Handle ValueCache::make(const Key &key, uint64_t version, std::optional<std::string_view> value) {
  return make(key, version, value, 0);
}

ValueCache::Handle ValueCache::make(const Key &key,
                                    uint64_t version,
                                    std::optional<std::string_view> value,
                                    size_t stateBytes) {
  auto stored = value.value_or(std::string_view());
  if (stored.size() > kMaxValue) return {};
  auto *entry = new (folly::checkedMalloc(sizeof(Entry) + keySize(key.shape_) + stored.size() + stateBytes)) Entry;
  entry->readVersion_ = version;
  entry->valueSize_ = stored.size();
  entry->shape_ = key.shape_;
  entry->negative_ = !value;
  entry->stateBytes_ = stateBytes;
  if (stateBytes) Ops::state(*entry) = 0;
  auto *bytes = reinterpret_cast<char *>(entry + 1);
  std::memcpy(bytes, key.bytes_.data(), keySize(key.shape_));
  if (!stored.empty()) std::memcpy(bytes + keySize(key.shape_), stored.data(), stored.size());
  return Handle(entry);
}

ValueCache::Handle ValueCache::get(const Key &key) {
  return visit(*this, [&](auto &shards) { return shards.get(key); });
}

ValueCache::Handle ValueCache::put(const Key &key, uint64_t version, std::optional<std::string_view> value) {
  return visit(*this, [&](auto &shards) { return shards.put(key, version, value, metrics_); });
}

void ValueCache::erase(const Key &key) {
  visit(*this, [&](auto &shards) { shards.erase(key, nullptr, metrics_); });
}

void ValueCache::erase(const Key &key, const Handle &entry) {
  if (!entry) return;
  visit(*this, [&](auto &shards) { shards.erase(key, entry.get(), metrics_); });
}

size_t ValueCache::evict(size_t maxEntries) {
  return visit(*this, [&](auto &shards) { return shards.evict(maxEntries, metrics_); });
}

}  // namespace hf3fs::meta
