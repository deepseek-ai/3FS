#pragma once

// Internal helpers shared by the blob read paths (CRRead.cc, ECRead.cc and FastRead.cc).
// Not part of the blob client public interface.

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <fmt/core.h>
#include <folly/logging/xlog.h>
#include <map>
#include <set>
#include <vector>

#include "client/storage/blob/Blob.h"
#include "common/utils/Result.h"
#include "common/utils/StatusCode.h"
#include "fbs/mgmtd/MgmtdTypes.h"
#include "fbs/mgmtd/RoutingInfo.h"
#include "fbs/storage/Common.h"

namespace hf3fs::storage::client::blob {

inline bool isChunkNotFound(const Status &status) {
  return status.code() == StorageClientCode::kChunkNotFound || status.code() == StorageCode::kChunkMetadataNotFound;
}

template <typename T>
bool isChunkNotFound(const Result<T> &result) {
  return !result && isChunkNotFound(result.error());
}

struct IORange {
  uint32_t offset;
  uint32_t length;

  IORange()
      : IORange(0, 0) {}

  IORange(uint32_t offset, uint32_t length)
      : offset(offset),
        length(length) {}

  operator bool() const { return length != 0; }

  IORange intersect(const IORange &other) const {
    if (!*this || !other) return IORange(0, 0);
    auto offset = std::max(this->offset, other.offset);
    auto end = std::min(this->offset + this->length, other.offset + other.length);
    return end >= offset ? IORange(offset, end - offset) : IORange(0, 0);
  }

  IORange merge(const IORange &other) const {
    if (!*this) return other;
    if (!other) return *this;
    auto offset = std::min(this->offset, other.offset);
    auto end = std::max(this->offset + this->length, other.offset + other.length);
    assert(end >= offset);
    return IORange(offset, end - offset);
  }

  static void merge(std::vector<IORange> &ranges) {
    if (ranges.empty()) return;

    std::sort(ranges.begin(), ranges.end(), [](auto &first, auto &second) -> bool {
      return first.offset < second.offset || (first.offset == second.offset && first.length < second.length);
    });

    std::vector<IORange> mergedRanges = {ranges.front()};
    for (auto &range : ranges) {
      auto &m = mergedRanges.back();
      if (range.offset <= m.offset + m.length) {
        m = m.merge(range);
      } else {
        mergedRanges.push_back(range);
      }
    }

    ranges = std::move(mergedRanges);
  }

  bool contains(const IORange &other) const {
    return *this && other && offset <= other.offset && (offset + length) >= (other.offset + other.length);
  }

  IORange align(uint32_t align) const {
    auto alignedStart = ALIGN_LOWER(offset, align);
    return IORange(alignedStart, ALIGN_UPPER(offset + length, align) - alignedStart);
  }

  bool operator==(const IORange &other) const { return offset == other.offset && length == other.length; }

  std::string describe() const { return fmt::format("IORange({}, {})", offset, length); }
};

inline bool checkChainAvailable(const flat::RoutingInfo &routingInfo,
                                ChainId chainId,
                                const std::set<flat::ChainId> &injectErrorChain) {
  auto chain = routingInfo.getChain(chainId);
  return chain &&
         std::any_of(chain->targets.begin(),
                     chain->targets.end(),
                     [](auto t) { return t.publicState == flat::PublicTargetState::SERVING; }) &&
         !injectErrorChain.contains(chainId);
}

struct ECRead {
  flat::ChainId chainId;
  // reference: owned by the caller of readEC, alive for the whole read
  const ChunkId &blobId;
  const BlobMeta &blobMeta;
  IORange readRange;
  IORange overwriteRange;
  IORange dataRange;

  std::set<flat::ChainId> injectErrorChain;

  // computed once per read and reused by all helpers below
  BlobMeta::ErasureCode ec;
  std::vector<flat::ChainId> ecChains;
};

// Split the read range into per-fragment ranges (fragment-local offsets), punching out the
// overwrite range if any. Without an overwrite range every fragment gets a single range.
inline Result<Void> getECRanges(const ECRead &ecRead, std::map<uint32_t, std::vector<IORange>> &ecRanges) {
  const auto &ec = ecRead.ec;

  for (uint32_t fragmentIdx = 0; fragmentIdx < ecRead.blobMeta.totalFragments(); fragmentIdx++) {
    auto fragmentRange = IORange(fragmentIdx * ec.fragmentLength, ec.fragmentLength);
    auto readInFragment = ecRead.readRange.intersect(fragmentRange);
    auto overwrite = ecRead.overwriteRange.intersect(readInFragment);

    if (!readInFragment) continue;

    std::vector<IORange> ranges;
    if (!overwrite) {
      ranges = {readInFragment};
    } else {
      auto part1 = IORange(readInFragment.offset, overwrite.offset - readInFragment.offset);
      auto part2 = IORange(overwrite.offset + overwrite.length,
                           (readInFragment.offset + readInFragment.length) - (overwrite.offset + overwrite.length));
      if (part1) ranges.push_back(part1);
      if (part2) ranges.push_back(part2);
    }

    for (auto &range : ranges) {
      range.offset -= fragmentIdx * ec.fragmentLength;
    }
    if (!ranges.empty()) {
      ecRanges[fragmentIdx] = std::move(ranges);
    }
  }

  return Void{};
}

}  // namespace hf3fs::storage::client::blob
