#include "meta/components/ListRangeCache.h"

#include <algorithm>
#include <fmt/format.h>
#include <folly/logging/xlog.h>
#include <functional>
#include <iterator>
#include <ranges>
#include <utility>

namespace hf3fs::meta::server {
namespace {

// Include allocation bookkeeping even for short strings whose storage may be
// inline. Overcounting those strings keeps accounting conservative without
// depending on a particular standard library's small-string representation.
constexpr size_t kAllocationOverhead = 2 * sizeof(void *);

size_t stringBytes(const String &value) { return value.capacity() + 1 + kAllocationOverhead; }

bool covers(const ListRangeCache::Range &range, std::string_view cursor) {
  return range.prev <= cursor && (range.eof || (range.size() && cursor < range.last()));
}

}  // namespace

size_t ListRangeCache::Range::upperBound(std::string_view cursor) const {
  return *std::ranges::partition_point(std::views::iota(size_t(0), size()),
                                       [&](size_t index) { return name(index) <= cursor; });
}

void ListRangeCache::Range::add(std::string_view name, std::string_view value) {
  bytes.append(name);
  ends.push_back(uint32_t(bytes.size()));
  bytes.append(value);
  ends.push_back(uint32_t(bytes.size()));
}

ListRangeCache::Metrics::Metrics(std::string_view prefix)
    : bytes_(fmt::format("{}.list_bytes", prefix), std::nullopt, /*resetWhenCollect=*/false),
      blocks_(fmt::format("{}.list_blocks", prefix), std::nullopt, false),
      entries_(fmt::format("{}.list_entries", prefix), std::nullopt, false),
      capacity_(fmt::format("{}.list_capacity_bytes", prefix), std::nullopt, false) {}

ListRangeCache::ListRangeCache(size_t capacityBytes, size_t shardCount, size_t blockEntries, Metrics *metrics)
    : blockEntries_(std::max<size_t>(blockEntries, 1)),
      metrics_(metrics) {
  size_t count = 1;
  while (count < std::max<size_t>(shardCount, 1)) count <<= 1;
  mask_ = count - 1;
  shards_.reserve(count);
  for (size_t i = 0; i < count; ++i) {
    auto shard = std::make_unique<Shard>();
    shard->budget = capacityBytes / count;
    shards_.push_back(std::move(shard));
  }
  if (metrics_) metrics_->capacity_.addSample(int64_t(capacityBytes / count * count));
}

ListRangeCache::~ListRangeCache() {
  // The metrics are process-wide: take back what this cache still holds.
  Change change(metrics_);
  for (auto &shard : shards_) {
    std::lock_guard lock(shard->mutex);
    if (metrics_) metrics_->capacity_.addSample(-int64_t(shard->budget));
    change.bytes -= int64_t(shard->bytes);
    for (const auto &slot : shard->slots) change.count(slot, -1);
  }
}

void ListRangeCache::Change::count(const Slot &slot, int64_t sign) {
  blocks += sign;
  entries += sign * int64_t(slot.range->size());
}

ListRangeCache::Change::~Change() {
  if (!metrics) return;
  if (bytes) metrics->bytes_.addSample(bytes);
  if (blocks) metrics->blocks_.addSample(blocks);
  if (entries) metrics->entries_.addSample(entries);
}

size_t ListRangeCache::bytes() const {
  size_t total = 0;
  for (const auto &shard : shards_) {
    std::lock_guard lock(shard->mutex);
    total += shard->bytes;
  }
  return total;
}

ListRangeCache::Shard &ListRangeCache::shardFor(InodeId parent) {
  return *shards_[std::hash<InodeId>()(parent) & mask_];
}

size_t ListRangeCache::slotBytes(const Range &range) {
  // One LRU list node and one ordered-index tree node per range. The shared
  // range allocation includes its control block.
  return sizeof(Slot) + 2 * sizeof(void *) + sizeof(Index::value_type) + 4 * sizeof(void *) + sizeof(Range) +
         4 * sizeof(void *) + 3 * kAllocationOverhead + stringBytes(range.prev) + stringBytes(range.bytes) +
         range.ends.capacity() * sizeof(uint32_t) + kAllocationOverhead;
}

ListRangeCache::Handle ListRangeCache::lookup(InodeId parent, std::string_view cursor) {
  auto &shard = shardFor(parent);
  std::lock_guard lock(shard.mutex);
  auto next = shard.index.upper_bound(Key{parent, cursor});
  if (next != shard.index.begin()) {
    auto previous = std::prev(next);
    auto slot = previous->second;
    if (previous->first.parent == parent && covers(*slot->range, cursor)) {
      shard.slots.splice(shard.slots.begin(), shard.slots, slot);
      return slot->range;
    }
  }
  return {};
}

void ListRangeCache::put(InodeId parent, Range range, uint64_t minReadVersion) {
  // Reject before splitting or retiring blocks, even if this fill's directory
  // stamp is newer. Normal admission does not inspect the snapshot version.
  if (minReadVersion != 0 && range.readVersion < minReadVersion) return;
  const auto size = range.size();
  if (!size && !range.eof) return;
  for (size_t index = 0; index < size; ++index) {
    if (range.name(index) <= (index ? range.name(index - 1) : std::string_view(range.prev))) {
      XLOGF(DFATAL, "invalid cached listing interval for {}", parent);
      return;
    }
  }
  if (size <= blockEntries_) {
    putBlock(parent, std::move(range), minReadVersion);
    return;
  }

  String prev = std::move(range.prev);
  for (size_t first = 0; first < size;) {
    const size_t end = std::min(first + blockEntries_, size);
    Range block{std::move(prev), range.eof && end == size, range.cacheStamp, range.readVersion, {}, {}};
    block.bytes.reserve(range.ends[2 * end - 1] - (first ? range.ends[2 * first - 1] : 0));
    block.ends.reserve(2 * (end - first));
    for (size_t index = first; index < end; ++index) block.add(range.name(index), range.value(index));
    prev = String(block.last());
    putBlock(parent, std::move(block), minReadVersion);
    first = end;
  }
}

void ListRangeCache::putBlock(InodeId parent, Range range, uint64_t minReadVersion) {
  auto &shard = shardFor(parent);
  const auto need = slotBytes(range);
  const auto cacheStamp = range.cacheStamp;
  Handle handle;
  if (need <= shard.budget) handle = std::make_shared<const Range>(std::move(range));
  Change change(metrics_);
  std::lock_guard lock(shard.mutex);
  // Recheck for every block: another fill may publish a newer stamp while a
  // large result is being split. Even an oversized fill retires older blocks.
  if (!discardOlder(shard, parent, cacheStamp, change) || !handle) return;
  const auto &incoming = *handle;

  auto current = shard.index.lower_bound(Key{parent, incoming.prev});
  if (current != shard.index.begin()) {
    auto previous = std::prev(current);
    if (previous->first.parent == parent && covers(*previous->second->range, incoming.prev)) current = previous;
  }

  // Only the first overlap can contain the incoming range. All retained
  // blocks already share its stamp, so other overlaps can be removed directly.
  // After a manual refresh, an obsolete covering block must not suppress a
  // fresh fill. Still reuse valid coverage, even from an older snapshot.
  if (current != shard.index.end() && current->first.parent == parent) {
    const auto &old = *current->second->range;
    if ((minReadVersion == 0 || old.readVersion >= minReadVersion) && old.prev <= incoming.prev &&
        (old.eof || (!incoming.eof && old.last() >= incoming.last()))) {
      shard.slots.splice(shard.slots.begin(), shard.slots, current->second);
      return;
    }
  }

  while (current != shard.index.end() && current->first.parent == parent &&
         (incoming.eof || current->first.prev < incoming.last())) {
    current = remove(shard, current, change);
  }
  insert(shard, parent, handle, need, change);
}

void ListRangeCache::discardOlder(InodeId parent, uint64_t cacheStamp) {
  auto &shard = shardFor(parent);
  Change change(metrics_);
  std::lock_guard lock(shard.mutex);
  discardOlder(shard, parent, cacheStamp, change);
}

bool ListRangeCache::discardOlder(Shard &shard, InodeId parent, uint64_t cacheStamp, Change &change) {
  auto current = shard.index.lower_bound(Key{parent, {}});
  if (current == shard.index.end() || current->first.parent != parent) return true;
  const auto retainedStamp = current->second->range->cacheStamp;
  if (retainedStamp >= cacheStamp) return retainedStamp == cacheStamp;
  while (current != shard.index.end() && current->first.parent == parent) {
    current = remove(shard, current, change);
  }
  return true;
}

void ListRangeCache::insert(Shard &shard, InodeId parent, const Handle &range, size_t need, Change &change) {
  while (shard.bytes > shard.budget - need) {
    if (!evict(shard, change)) return;
  }

  auto slot = shard.slots.emplace(shard.slots.begin(), Slot{parent, range, need});
  const bool inserted = shard.index.emplace(Key{parent, range->prev}, slot).second;
  XLOGF_IF(FATAL, !inserted, "overlapping cached listing interval for {}", parent);
  shard.bytes += need;
  change.bytes += int64_t(need);
  change.count(*slot, 1);
}

ListRangeCache::Index::iterator ListRangeCache::remove(Shard &shard, Index::iterator current, Change &change) {
  auto slot = current->second;
  auto next = shard.index.erase(current);
  shard.bytes -= slot->bytes;
  change.bytes -= int64_t(slot->bytes);
  change.count(*slot, -1);
  change.retired.splice(change.retired.end(), shard.slots, slot);
  return next;
}

bool ListRangeCache::evict(Shard &shard, Change &change) {
  if (shard.slots.empty()) return false;
  const auto &slot = shard.slots.back();
  remove(shard, shard.index.find(Key{slot.parent, slot.range->prev}), change);
  return true;
}

void ListRangeCache::erase(InodeId parent, const Handle &range) {
  if (!range) return;
  auto &shard = shardFor(parent);
  Change change(metrics_);
  std::lock_guard lock(shard.mutex);
  auto found = shard.index.find(Key{parent, range->prev});
  if (found != shard.index.end() && found->second->range == range) remove(shard, found, change);
}

}  // namespace hf3fs::meta::server
