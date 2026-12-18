#pragma once

#include <array>
#include <atomic>
#include <boost/intrusive/list.hpp>
#include <boost/smart_ptr/intrusive_ptr.hpp>
#include <cstddef>
#include <cstdint>
#include <folly/CPortability.h>
#include <folly/Synchronized.h>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "common/monitor/Recorder.h"
#include "common/utils/ConfigBase.h"
#include "fbs/meta/Common.h"
#include "fbs/meta/eviction/LruQueue.h"
#include "fbs/meta/eviction/S3FifoQueue.h"

namespace hf3fs::meta {

// A byte-budgeted cache of FDB-version-labeled inode and directory entry
// values, evicting with the algorithm chosen when it is created.
// It does not judge freshness: users validate the version before use.
class ValueCache {
 public:
  // A name longer than 16 bytes is keyed by its 128-bit MurmurHash3. Two such
  // names of one parent collide, and one is served the other's entry, with
  // probability about 2^-128 unless they are crafted to: that takes choosing
  // both names, so it is not defended against.
  class Key {
   public:
    static Key inode(InodeId id);
    static Key entry(InodeId parent, std::string_view name);

   private:
    friend class ValueCache;
    uint64_t hash_;
    uint8_t shape_;
    std::array<char, 24> bytes_;
  };

  // One allocation: this header, then the key and value bytes, then the
  // eviction algorithm's state bytes if it has any.
  class Entry : public boost::intrusive::list_base_hook<> {
   public:
    uint64_t readVersion() const { return readVersion_; }
    // A cached absence.
    bool negative() const { return negative_; }
    // Empty when negative.
    std::optional<std::string_view> value() const;

   private:
    friend class ValueCache;
    friend void intrusive_ptr_add_ref(const Entry *entry) { entry->refs_.fetch_add(1, std::memory_order_relaxed); }
    friend void intrusive_ptr_release(const Entry *entry);
    Entry() = default;
    const char *key() const { return reinterpret_cast<const char *>(this + 1); }
    size_t allocated() const;

    uint64_t readVersion_ = 0;
    mutable std::atomic<uint32_t> refs_{0};
    uint32_t valueSize_ : 21 = 0;
    uint32_t shape_ : 5 = 0;
    uint32_t negative_ : 1 = 0;
    uint32_t stateBytes_ : 1 = 0;  // set before the entry is shared
  };
  using Handle = boost::intrusive_ptr<const Entry>;

  // One instance per prefix and process.
  class Metrics {
   public:
    explicit Metrics(std::string_view prefix);

   private:
    friend class ValueCache;
    enum Kind : uint8_t { kInode, kDentry, kNegative, kKinds };
    static Kind kindOf(const Entry &entry);

    monitor::CountRecorder bytes_;
    monitor::CountRecorder entries_[kKinds];
    monitor::CountRecorder capacity_;  // summed over the caches sharing it
  };

  // The eviction algorithms, in fbs/meta/eviction/.
  enum class Eviction {
    LRU,     // eviction::LruQueue
    S3FIFO,  // eviction::S3FifoQueue; resists scans, at some memory beyond the budget
  };
  using S3FifoOptions = eviction::S3FifoOptions;
  // The eviction settings of a ValueCache owner (Meta's value cache, the meta
  // client's stat copies). The owner reads `policy` when it creates the cache
  // and applies the S3FIFO tuning from its hot-update callback.
  struct EvictionConfig : ConfigBase<EvictionConfig> {
    // Takes effect only at restart. It is declared hot so that an update
    // changing it is not rejected with every other item: such an update is
    // accepted and shown by get-config, while the running cache keeps the
    // policy it was created with.
    CONFIG_HOT_UPDATED_ITEM(policy, Eviction::LRU);
    // See S3FifoOptions: the small FIFO's share of each shard's budget, the
    // hits that move an entry from it to the main FIFO, and the ghost hashes
    // kept per retained entry (0 disables the ghost). Ignored by LRU.
    CONFIG_HOT_UPDATED_ITEM(s3fifo_small_ratio, 0.1, [](double v) { return v > 0.0 && v < 1.0; });
    CONFIG_HOT_UPDATED_ITEM(s3fifo_promote_hits, 2u, [](uint32_t v) { return v >= 1 && v <= 3; });
    CONFIG_HOT_UPDATED_ITEM(s3fifo_ghost_ratio, 0.9, [](double v) { return v >= 0.0 && v <= 1.0; });

   public:
    S3FifoOptions s3fifo() const {
      return {.smallRatio = s3fifo_small_ratio(),
              .promoteHits = s3fifo_promote_hits(),
              .ghostRatio = s3fifo_ghost_ratio()};
    }
  };

  ValueCache(size_t capacityBytes, size_t shardCount, Metrics *metrics = nullptr, Eviction eviction = Eviction::LRU);
  ~ValueCache();

  // Ignored unless the cache evicts with S3FIFO.
  void setS3Fifo(const S3FifoOptions &options);

  // An entry that is not cached. Empty for a value of 2 MiB or more, which FDB
  // never stores.
  static Handle make(const Key &key, uint64_t version, std::optional<std::string_view> value);
  Handle get(const Key &key);
  // Returns the entry even when it is not cached. Never replaces a newer value.
  Handle put(const Key &key, uint64_t version, std::optional<std::string_view> value);
  void erase(const Key &key);
  // Only while `key` still holds `entry`.
  void erase(const Key &key, const Handle &entry);
  size_t evict(size_t maxEntries);
  // Walks every shard: not for request paths.
  size_t bytes() const;

 private:
  struct Hash {
    using is_transparent = void;
    size_t operator()(const Key &key) const { return key.hash_; }
    size_t operator()(const Entry *entry) const;
  };
  struct Equal {
    using is_transparent = void;
    bool operator()(const Key &key, const Entry *entry) const;
    bool operator()(const Entry *entry, const Key &key) const { return (*this)(key, entry); }
    bool operator()(const Entry *a, const Entry *b) const;
  };
  // What an eviction algorithm may learn about an entry.
  struct Ops {
    // The allocation and an index share.
    static size_t charge(const Entry &entry);
    static uint64_t hash(const Entry &entry) { return Hash{}(&entry); }
    // The algorithm's state byte: requires kStateBytes == 1.
    static uint8_t &state(Entry &entry);
  };
  using List = boost::intrusive::list<Entry, boost::intrusive::constant_time_size<false>>;
  // Applied and freed after the shard lock is released.
  struct Change {
    explicit Change(Metrics *metrics)
        : metrics(metrics) {}
    ~Change();
    Metrics *const metrics;
    List retired;
    int64_t bytes = 0;
    std::array<int64_t, Metrics::kKinds> entries{};
  };

  // The shards of a cache evicting with `Queue`. They own the index and the
  // byte accounting; each shard's Queue, called only under its lock, orders
  // the entries and picks the victims. A Queue (see fbs/meta/eviction/) has:
  //  - kStateBytes: the bytes of state it keeps per entry, 0 or 1, read and
  //    written through Ops::state();
  //  - Tuning: settings shared by the shards, possibly empty;
  //  - hit(entry, tuning): a lookup found the entry;
  //  - insert(entry, charge, keyHash, tuning): a key not cached before;
  //  - replace(old, fresh, oldCharge, freshCharge, tuning): `fresh` holds the
  //    key of `old`, which leaves the queue;
  //  - erase(entry, charge, tuning): the key is erased, or its new value is
  //    too large to cache;
  //  - evict(budget, tuning): unlinks and returns the next victim, or nullptr
  //    when the shard is empty.
  template <class Queue>
  class Shards {
   public:
    // Empty until the cache emplaces its algorithm's shards. User-provided:
    // a defaulted one is not usable before ValueCache is complete.
    Shards() {}
    Shards(size_t capacityBytes, size_t count);

    // The request paths are inlined into ValueCache's dispatch, which then
    // costs one predictable branch.
    FOLLY_ALWAYS_INLINE Handle get(const Key &key);
    FOLLY_ALWAYS_INLINE Handle put(const Key &key,
                                   uint64_t version,
                                   std::optional<std::string_view> value,
                                   Metrics *metrics);
    // Only while `key` holds `only`, unless null.
    FOLLY_ALWAYS_INLINE void erase(const Key &key, const Entry *only, Metrics *metrics);
    size_t evict(size_t maxEntries, Metrics *metrics);
    size_t bytes() const;
    size_t capacity() const;

    [[no_unique_address]] typename Queue::Tuning tuning;

   private:
    struct Shard;
    using SynchronizedShard = folly::Synchronized<Shard, std::mutex>;
    SynchronizedShard &shardFor(const Key &key);
    // Both require the shard lock. Evicts down to `limit` bytes.
    void shrink(Shard &shard, size_t limit, Change &change);
    // Drops an entry that the queue has already let go of.
    void remove(Shard &shard, Entry &entry, size_t charge, Change &change);

    std::vector<std::unique_ptr<SynchronizedShard>> shards_;
    size_t mask_ = 0;
  };
  // Indexed like Eviction.
  using AnyShards = std::variant<Shards<eviction::LruQueue<Entry, Ops>>, Shards<eviction::S3FifoQueue<Entry, Ops>>>;

  static Handle make(const Key &key, uint64_t version, std::optional<std::string_view> value, size_t stateBytes);
  // Calls `f` with the shards of the algorithm `self` was created with.
  template <size_t I = 0, class Self, class F>
  static decltype(auto) visit(Self &self, F &&f);

  AnyShards shards_;
  Metrics *const metrics_;
};

}  // namespace hf3fs::meta
