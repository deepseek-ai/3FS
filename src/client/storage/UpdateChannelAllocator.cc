#include "UpdateChannelAllocator.h"

#include <folly/experimental/coro/BlockingWait.h>
#include <set>

#include "common/monitor/Recorder.h"

namespace hf3fs::storage::client {

static monitor::CountRecorder num_update_channels_inuse{"storage_client.num_update_channels.inuse", false /*reset*/};
static monitor::CountRecorder num_update_channels_total{"storage_client.num_update_channels.total", false /*reset*/};

UpdateChannelAllocator::UpdateChannelAllocator(size_t numChannels)
    : numChannels_(std::min(kMaxNumChannels, numChannels)) {
  std::scoped_lock lock(availableChannelMutex_);
  // reserve up front so the pool never reallocates: the number of ids in circulation is fixed
  availableChannelIds_.reserve(numChannels_);
  for (uint32_t id = numChannels_; id > 0; id--) {
    availableChannelIds_.push_back(ChannelId{uint16_t(id)});
  }
  num_update_channels_total.addSample(int64_t(numChannels_));
}

UpdateChannelAllocator::~UpdateChannelAllocator() {
  std::scoped_lock lock(availableChannelMutex_);
  std::set<ChannelId> uniqueIds(availableChannelIds_.begin(), availableChannelIds_.end());

  XLOGF_IF(DFATAL,
           uniqueIds.size() != availableChannelIds_.size(),
           "Found duplicate channel ids: #channelIds {} != #uniqueIds {}",
           availableChannelIds_.size(),
           uniqueIds.size());

  XLOGF_IF(DFATAL,
           uniqueIds.size() != numChannels_,
           "Not all channels released during shutdown: #channelIds {} != numChannels_ {}",
           uniqueIds.size(),
           numChannels_);
}

UpdateChannelAllocator::Batch::~Batch() {
  XLOGF_IF(DFATAL,
           !stagedAllocs_.empty(),
           "Batch destroyed with {} uncommitted channel allocations",
           stagedAllocs_.size());
  stagedAllocs_.clear();
  boost::ignore_unused(commit());
}

void UpdateChannelAllocator::Batch::allocate(UpdateChannel &channel, uint32_t slots) {
  if (channel.id != ChannelId{0}) {
    channel.seqnum = ChannelSeqNum{allocator_.nextSeqNum_.fetch_add(slots)};
    XLOGF(DBG7, "Reallocated a channel {}#{}", channel, slots);
    return;
  }

  stagedAllocs_.emplace_back(&channel, slots);
}

void UpdateChannelAllocator::Batch::release(UpdateChannel &channel) {
  if (channel.id == ChannelId{0}) {
    XLOGF(DFATAL, "Failed to release a channel with invalid id: {}", channel);
    return;
  }

  XLOGF(DBG7, "Released a channel {}", channel);
  stagedReleases_.push_back(channel.id);
  channel = {ChannelId{0}, ChannelSeqNum{0}};
}

bool UpdateChannelAllocator::Batch::commit() {
  const size_t numAllocs = stagedAllocs_.size();
  const size_t numReleases = stagedReleases_.size();
  if (numAllocs == 0 && numReleases == 0) return true;

  // reserve outside the lock so the critical section does no allocation
  std::vector<ChannelId> grabbedIds;
  grabbedIds.reserve(numAllocs);

  bool allocated;
  {
    std::scoped_lock lock(allocator_.availableChannelMutex_);
    auto &pool = allocator_.availableChannelIds_;

    // return ids before taking so this batch can reuse its own released ids
    pool.insert(pool.end(), stagedReleases_.begin(), stagedReleases_.end());

    allocated = pool.size() >= numAllocs;
    if (allocated && numAllocs > 0) {
      grabbedIds.assign(pool.end() - numAllocs, pool.end());
      pool.erase(pool.end() - numAllocs, pool.end());
    }
  }

  if (numReleases > 0) {
    num_update_channels_inuse.addSample(-int64_t(numReleases));
    stagedReleases_.clear();
  }

  if (!allocated) {
    XLOGF(WARN, "No available channel to allocate {} ids, numChannels: {}", numAllocs, allocator_.numChannels_);
    stagedAllocs_.clear();
    return false;
  }

  if (numAllocs > 0) {
    uint64_t totalSlots = 0;
    for (const auto &[channel, slots] : stagedAllocs_) totalSlots += slots;
    uint64_t seqnum = allocator_.nextSeqNum_.fetch_add(totalSlots);

    for (size_t i = 0; i < numAllocs; i++) {
      const auto &[channel, slots] = stagedAllocs_[i];
      XLOGF_IF(DFATAL, channel->id != ChannelId{0}, "Channel {} staged twice in one batch", *channel);
      channel->id = grabbedIds[i];
      channel->seqnum = ChannelSeqNum{seqnum};
      seqnum += slots;
      XLOGF(DBG7, "Allocated a channel {}#{}", *channel, slots);
    }

    num_update_channels_inuse.addSample(int64_t(numAllocs));
    stagedAllocs_.clear();
  }

  return true;
}

bool UpdateChannelAllocator::allocate(UpdateChannel &channel, uint32_t slots) {
  auto chanBatch = batch();
  chanBatch.allocate(channel, slots);
  return chanBatch.commit();
}

void UpdateChannelAllocator::release(UpdateChannel &channel) { batch().release(channel); }

}  // namespace hf3fs::storage::client
