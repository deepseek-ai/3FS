#pragma once

#include <boost/core/ignore_unused.hpp>
#include <mutex>
#include <utility>
#include <vector>

#include "fbs/storage/Common.h"

namespace hf3fs::storage::client {

/*
  Allocate a channel id, which is used to de-duplicate updates at storage service,
  for example, write, truncate, remove etc.
*/
class UpdateChannelAllocator {
 public:
  static constexpr size_t kChannelIdNumBits = sizeof(ChannelId::UnderlyingType) * 8ULL;
  static constexpr size_t kMaxNumChannels = (1ULL << kChannelIdNumBits) - 1ULL;

  /*
    Stages a group of allocate/release calls and applies them to the shared id
    pool in one short critical section. allocate() only records the request:
    channel ids are assigned when commit() grabs all needed ids under a single
    mutex acquisition, all-or-nothing. release() clears the channel right away
    but returns its id to the pool at commit() or destruction. No lock is held
    between calls; staged channels must stay alive until commit().
  */
  class Batch {
   public:
    Batch(const Batch &) = delete;
    Batch(Batch &&) = delete;
    Batch &operator=(const Batch &) = delete;
    Batch &operator=(Batch &&) = delete;

    ~Batch();

    void allocate(UpdateChannel &channel, uint32_t slots = 1);

    void release(UpdateChannel &channel);

    [[nodiscard]] bool commit();

   private:
    friend class UpdateChannelAllocator;

    explicit Batch(UpdateChannelAllocator &allocator)
        : allocator_(allocator) {}

    UpdateChannelAllocator &allocator_;
    std::vector<std::pair<UpdateChannel *, uint32_t>> stagedAllocs_;
    std::vector<ChannelId> stagedReleases_;
  };

 public:
  UpdateChannelAllocator(size_t numChannels);

  ~UpdateChannelAllocator();

  Batch batch() { return Batch(*this); }

  bool allocate(UpdateChannel &channel, uint32_t slots = 1);

  void release(UpdateChannel &channel);

 private:
  size_t numChannels_;
  std::mutex availableChannelMutex_;
  std::vector<ChannelId> availableChannelIds_;
  std::atomic_uint64_t nextSeqNum_ = 1;
};

}  // namespace hf3fs::storage::client
