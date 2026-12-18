#pragma once

#include <atomic>
#include <span>
#include <sys/mman.h>
#include <vector>

#include "meta_cache_directory/common/Protocol.h"

namespace hf3fs::meta_cache_directory::test {

// Every in-process directory double publishes this address; nothing connects
// to it, descriptors only have to validate.
inline constexpr std::string_view kTestDirectoryAddress = "RDMA://127.0.0.1:19000";

// A descriptor that validates without hardware or memory: before a connection
// exists, clients only inspect the layout fields.
inline ShardDescriptor fakeDescriptor(uint32_t shard = 0, uint64_t address = 0x1000) {
  ShardDescriptor descriptor;
  descriptor.instanceId = Uuid::random();
  descriptor.shard = shard;
  descriptor.addresses = {net::Address::fromString(kTestDirectoryAddress)};
  descriptor.memory = net::RDMARemoteBuf(address, Layout::shardBytes(), {});
  descriptor.commitValueCache = true;
  return descriptor;
}

// Reserves the production geometry without touching 512 MiB for each test: a
// sparse anonymous mapping stands in for the registered table, and tests
// inspect the same words that a registered MR would expose to RDMA readers.
class ShardMemory {
 public:
  explicit ShardMemory(uint32_t shard = 0) {
    void *mapping = mmap(nullptr, Layout::shardBytes(), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    XLOGF_IF(FATAL, mapping == MAP_FAILED, "directory test mmap failed");
    words_ = {static_cast<uint64_t *>(mapping), Layout::bucketsPerShard()};
    descriptor = fakeDescriptor(shard, reinterpret_cast<uint64_t>(mapping));
  }
  ~ShardMemory() { munmap(words_.data(), Layout::shardBytes()); }
  ShardMemory(const ShardMemory &) = delete;
  ShardMemory &operator=(const ShardMemory &) = delete;

  std::span<uint64_t> words() { return words_; }
  // Accepts a global or a local bucket id: the shard bits are masked off.
  uint64_t read(uint64_t bucket) const { return std::atomic_ref<uint64_t>(words_[Layout::localBucket(bucket)]).load(); }
  // Publishes a word directly, as the CPU state machine of another node would.
  void write(uint64_t bucket, uint64_t value) {
    std::atomic_ref<uint64_t>(words_[Layout::localBucket(bucket)]).store(value);
  }

  // Descriptors of sibling shards served by the same instance over this table.
  ShardDescriptor descriptorFor(uint32_t shard) const {
    auto sibling = descriptor;
    sibling.shard = shard;
    return sibling;
  }
  std::vector<ShardDescriptor> descriptorsFor(std::span<const uint32_t> shards) const {
    std::vector<ShardDescriptor> descriptors;
    descriptors.reserve(shards.size());
    for (auto shard : shards) descriptors.push_back(descriptorFor(shard));
    return descriptors;
  }

  ShardDescriptor descriptor;

 private:
  std::span<uint64_t> words_;
};

// Shard ids 0..count-1.
inline std::vector<uint32_t> shardIds(uint32_t count = Layout::shardCount()) {
  std::vector<uint32_t> ids(count);
  for (uint32_t shard = 0; shard < count; ++shard) ids[shard] = shard;
  return ids;
}

}  // namespace hf3fs::meta_cache_directory::test
