#pragma once

#include <cstddef>
#include <cstdint>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <string_view>
#include <vector>

#include "common/monitor/Recorder.h"
#include "common/utils/String.h"
#include "fbs/meta/Common.h"

namespace hf3fs::meta::server {

// Blocks of consecutive directory entries with raw values. A block covers
// (prev, last name], or everything after prev when eof is set.
class ListRangeCache {
 public:
  struct Range {
    String prev;
    bool eof = false;
    uint64_t cacheStamp = 0;
    // The snapshot that supplied the bytes; production fills must supply it.
    // cacheStamp is only a lower bound of it.
    uint64_t readVersion = 0;
    // The names and raw values, back to back: entry i's name ends at
    // ends[2i] and its value at ends[2i + 1].
    String bytes;
    std::vector<uint32_t> ends;

    size_t size() const { return ends.size() / 2; }
    std::string_view name(size_t index) const { return piece(2 * index); }
    std::string_view value(size_t index) const { return piece(2 * index + 1); }
    // Requires an entry.
    std::string_view last() const { return name(size() - 1); }
    // The first entry whose name follows `cursor`.
    size_t upperBound(std::string_view cursor) const;
    void add(std::string_view name, std::string_view value);

   private:
    std::string_view piece(size_t index) const {
      const uint32_t begin = index ? ends[index - 1] : 0;
      return std::string_view(bytes).substr(begin, ends[index] - begin);
    }
  };
  using Handle = std::shared_ptr<const Range>;

  // One instance per prefix and process.
  class Metrics {
   public:
    explicit Metrics(std::string_view prefix);

   private:
    friend class ListRangeCache;
    monitor::CountRecorder bytes_;
    monitor::CountRecorder blocks_;
    monitor::CountRecorder entries_;
    monitor::CountRecorder capacity_;  // summed over the caches sharing it
  };

  ListRangeCache(size_t capacityBytes, size_t shardCount, size_t blockEntries, Metrics *metrics = nullptr);
  ~ListRangeCache();

  Handle lookup(InodeId parent, std::string_view cursor);
  // Ignored if `parent` holds a newer stamp or `range` predates a nonzero
  // `minReadVersion`. Drops the blocks of older stamps.
  void put(InodeId parent, Range range, uint64_t minReadVersion = 0);
  void discardOlder(InodeId parent, uint64_t cacheStamp);
  // Only while `range` is still cached.
  void erase(InodeId parent, const Handle &range);

  // Walks every shard: not for request paths.
  size_t bytes() const;

 private:
  struct Slot {
    InodeId parent;
    Handle range;
    size_t bytes = 0;
  };
  using Slots = std::list<Slot>;

  struct Key {
    InodeId parent;
    std::string_view prev;  // owned by the immutable Range in the indexed slot
  };
  struct KeyLess {
    bool operator()(const Key &left, const Key &right) const {
      if (left.parent != right.parent) return left.parent.u64() < right.parent.u64();
      return left.prev < right.prev;
    }
  };
  using Index = std::map<Key, Slots::iterator, KeyLess>;

  struct Shard {
    std::mutex mutex;
    Slots slots;  // MRU at the front
    Index index;
    size_t bytes = 0;
    size_t budget = 0;
  };
  // Applied and freed after the shard lock is released.
  struct Change {
    explicit Change(Metrics *metrics)
        : metrics(metrics) {}
    ~Change();
    void count(const Slot &slot, int64_t sign);
    Metrics *const metrics;
    Slots retired;
    int64_t bytes = 0;
    int64_t blocks = 0;
    int64_t entries = 0;
  };

  static size_t slotBytes(const Range &range);
  Shard &shardFor(InodeId parent);
  void putBlock(InodeId parent, Range range, uint64_t minReadVersion);
  // Require the shard lock. discardOlder() returns false if the parent holds a
  // newer stamp.
  bool discardOlder(Shard &shard, InodeId parent, uint64_t cacheStamp, Change &change);
  void insert(Shard &shard, InodeId parent, const Handle &range, size_t need, Change &change);
  Index::iterator remove(Shard &shard, Index::iterator current, Change &change);
  bool evict(Shard &shard, Change &change);

  const size_t blockEntries_;
  std::vector<std::unique_ptr<Shard>> shards_;
  size_t mask_ = 0;
  Metrics *const metrics_;
};

}  // namespace hf3fs::meta::server
