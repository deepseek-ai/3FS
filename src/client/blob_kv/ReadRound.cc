#include "client/blob_kv/ReadRound.h"

#include <utility>

namespace hf3fs::blob_kv {

Result<ReadRound> ReadRound::create(std::span<const ReadPartPlan> parts,
                                    std::span<const ReadBinPlan> bins,
                                    std::vector<net::RDMABuf> scratchBuffers,
                                    std::vector<ReadRequestRuntime> &requests,
                                    GetResults &results) {
  if (bins.size() != scratchBuffers.size()) [[unlikely]] {
    return makeError(StatusCode::kFoundBug,
                     fmt::format("read round has {} bins but {} scratch buffers", bins.size(), scratchBuffers.size()));
  }

  ReadRound round;
  round.scratchBuffers_.reserve(scratchBuffers.size());
  for (auto &buffer : scratchBuffers) {
    round.scratchBuffers_.emplace_back(std::move(buffer));
  }

  size_t totalSlots = 0;
  for (const auto &bin : bins) totalSlots += bin.slots.size();
  round.ops_.reserve(totalSlots);
  round.partIndices_.reserve(totalSlots);

  for (size_t binIndex = 0; binIndex < bins.size(); ++binIndex) {
    for (const auto &slot : bins[binIndex].slots) {
      if (slot.readIndex >= parts.size()) [[unlikely]] {
        return makeError(StatusCode::kFoundBug,
                         fmt::format("read round part index {} exceeds part count {}", slot.readIndex, parts.size()));
      }
      const auto &part = parts[slot.readIndex];
      if (part.requestIndex >= requests.size() || part.requestIndex >= results.size()) [[unlikely]] {
        return makeError(StatusCode::kFoundBug,
                         fmt::format("read part request index {} exceeds runtime/results size {}/{}",
                                     part.requestIndex,
                                     requests.size(),
                                     results.size()));
      }
      if (results[part.requestIndex].hasError()) continue;

      auto &request = requests[part.requestIndex];
      request.ensureOutputBuffer();

      auto &scratch = round.scratchBuffers_[binIndex];
      if (slot.offsetInBuf > scratch.size() || part.length > scratch.size() - slot.offsetInBuf) [[unlikely]] {
        return makeError(StatusCode::kFoundBug,
                         fmt::format("read part range offset={} length={} exceeds scratch size {}",
                                     slot.offsetInBuf,
                                     part.length,
                                     scratch.size()));
      }

      round.partIndices_.push_back(slot.readIndex);
      round.ops_.push_back(ChunkStore::ReadOpBuf{
          .chunkId = part.dataChunkId,
          .offset = part.chunkOffset,
          .length = part.length,
          .data = scratch.data() + slot.offsetInBuf,
          .ioBufIndex = binIndex,
          .chainId = part.chainId,
          .result = Status::OK,
      });
    }
  }
  return round;
}

size_t ReadRound::failAll(std::span<const ReadPartPlan> parts, const Status &status, GetResults &results) const {
  for (auto partIndex : partIndices_) {
    const auto requestIndex = parts[partIndex].requestIndex;
    if (!results[requestIndex].hasError()) {
      results[requestIndex] = makeError(status);
    }
  }
  return ops_.size();
}

std::vector<status_code_t> ReadRound::commit(std::span<const ReadPartPlan> parts,
                                             std::vector<ReadRequestRuntime> &requests,
                                             GetResults &results) {
  std::vector<status_code_t> failures;
  for (size_t opIndex = 0; opIndex < ops_.size(); ++opIndex) {
    const auto &part = parts[partIndices_[opIndex]];
    auto &op = ops_[opIndex];
    if (!op.result.isOK()) {
      failures.push_back(op.result.code());
      if (!results[part.requestIndex].hasError()) {
        results[part.requestIndex] = makeError(std::move(op.result));
      }
      continue;
    }
    if (!results[part.requestIndex].hasError()) {
      requests[part.requestIndex].commitPart(part, op.data, op.crc32c);
    }
  }
  return failures;
}

}  // namespace hf3fs::blob_kv
