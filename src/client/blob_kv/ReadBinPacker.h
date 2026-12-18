#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace hf3fs::blob_kv {

/// Placement of one read within its bin's RDMA buffer.
struct ReadSlot {
  size_t readIndex;      // index into the input lengths span (caller may remap)
  uint32_t offsetInBuf;  // byte offset within the bin's buffer
};

/// One planned bin — one RDMA buffer's worth of reads.
struct ReadBinPlan {
  std::vector<ReadSlot> slots;
  uint64_t usedBytes;
};

/// Sequential first-fit packing of read lengths into bins of `bufCapacity`.
/// Same algorithm and invariant as PackEngine::planPack: bin boundaries depend
/// only on the input sequence — never on how many buffers are available — so
/// bins[k..) remains a valid plan after the first k bins are executed (suffix
/// reuse; see PackPlan in PackEngine.h).
///
/// Precondition: every length <= bufCapacity (caller rejects oversized reads).
inline std::vector<ReadBinPlan> planReadBins(std::span<const uint32_t> lengths, uint64_t bufCapacity) {
  std::vector<ReadBinPlan> bins;
  ReadBinPlan current{.slots = {}, .usedBytes = 0};

  auto sealCurrent = [&]() {
    if (!current.slots.empty()) {
      bins.push_back(std::move(current));
      current = ReadBinPlan{.slots = {}, .usedBytes = 0};
    }
  };

  for (size_t i = 0; i < lengths.size(); i++) {
    if (current.usedBytes + lengths[i] > bufCapacity) {
      sealCurrent();
    }
    current.slots.push_back(ReadSlot{i, static_cast<uint32_t>(current.usedBytes)});
    current.usedBytes += lengths[i];
  }
  sealCurrent();

  return bins;
}

}  // namespace hf3fs::blob_kv
