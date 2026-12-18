#pragma once

#include <algorithm>
#include <cstdint>
#include <folly/container/Enumerate.h>
#include <folly/logging/xlog.h>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <utility>
#include <variant>

#include "client/storage/blob/ErasureCode.h"
#include "client/storage/blob/RotationShuffle.h"
#include "common/serde/Serde.h"
#include "common/utils/Result.h"
#include "common/utils/Shuffle.h"
#include "common/utils/StatusCode.h"
#include "common/utils/UtcTime.h"
#include "fbs/mgmtd/MgmtdTypes.h"
#include "fbs/storage/ChunkIdPrefix.h"
#include "fbs/storage/Common.h"

namespace hf3fs::storage::client::blob {

enum ChunkType : uint8_t {
  DataChunk = 0x00,
  MetaChunk = 0x01,
  GcChunk = 0x02,
  ECFragmentChunk = 0x03,
};

// Bound to the central chunk id prefix registry (fbs/storage/ChunkIdPrefix.h).
static_assert(DataChunk == static_cast<uint8_t>(ChunkIdPrefix::Data));
static_assert(MetaChunk == static_cast<uint8_t>(ChunkIdPrefix::Meta));
static_assert(GcChunk == static_cast<uint8_t>(ChunkIdPrefix::GC));
static_assert(ECFragmentChunk == static_cast<uint8_t>(ChunkIdPrefix::EC));

inline std::pair<ChunkId, ChunkId> blobIdRange() {
  return {ChunkId(std::string(1, ChunkType::DataChunk)), ChunkId(std::string(1, ChunkType::DataChunk + 1))};
}

inline std::pair<ChunkId, ChunkId> ecFragmentChunkRange() {
  return {ChunkId(std::string(1, ChunkType::ECFragmentChunk)), ChunkId(std::string(1, ChunkType::ECFragmentChunk + 1))};
}

inline bool inBlobIdRange(const ChunkIdRange &range) {
  return range.begin.data() >= std::string(1, ChunkType::DataChunk) &&
         range.end.data() <= std::string(1, ChunkType::DataChunk + 1);
}

inline bool isBlobId(const ChunkId &chunkId) { return chunkId.data().starts_with(ChunkType::DataChunk); }

inline ChunkId getBlobId(const ChunkId &chunkId) {
  XLOGF_IF(FATAL, chunkId.data().empty(), "BUG");
  auto blobId = chunkId.data();
  blobId[0] = ChunkType::DataChunk;
  return ChunkId(std::move(blobId));
}

inline ChunkId getChunkId(const ChunkId &blobId, ChunkType chunkType) {
  XLOGF_IF(FATAL, !isBlobId(blobId), "BUG");
  auto metaChunk = blobId.data();
  metaChunk[0] = chunkType;
  return ChunkId(std::move(metaChunk));
}

inline Result<std::vector<flat::ChainId>> getECChains(const flat::RoutingInfo &routingInfo,
                                                      flat::ChainTableId tableId,
                                                      flat::ChainTableVersion tableVersion,
                                                      uint32_t start,
                                                      uint32_t cnt,
                                                      uint64_t shuffleSeed) {
  if (tableVersion == flat::ChainTableVersion(0)) {
    return MAKE_ERROR_F(StorageClientCode::kInvalidArg, "Must set chain table version!");
  }
  auto chainTable = routingInfo.getChainTable(tableId, tableVersion);
  if (!chainTable) {
    return MAKE_ERROR_F(StorageClientCode::kRoutingError, "Chain table {}@{} not found", tableId, tableVersion);
  }
  if (chainTable->chains.size() < cnt) {
    return MAKE_ERROR_F(StorageClientCode::kFoundBug,
                        "chain table {}@{} chains cnts {} < {}",
                        tableId,
                        tableVersion,
                        chainTable->chains.size(),
                        cnt);
  }
  std::vector<flat::ChainId> chains;
  chains.reserve(cnt);
  for (uint32_t idx = 0; idx < cnt; idx++) {
    auto chainIdx = (idx + start) % chainTable->chains.size();
    chains.push_back(chainTable->chains[chainIdx]);
  }

  if (shuffleSeed != 0) {
    // Rotation-equivalent seeds can rebuild the
    // same order with a plain cyclic shift, skipping the mt19937_64 + shuffle
    // on every read; any other seed keeps the full shuffle.
    if (auto offset = shuffleSeedRotationOffset(chains.size(), shuffleSeed)) {
      std::rotate(chains.begin(), chains.begin() + *offset, chains.end());
    } else {
      hf3fs_shuffle(chains, shuffleSeed);
    }
  }

  return chains;
}

inline bool chainAvailable(const flat::RoutingInfo &routingInfo, ChainId chainId) {
  auto chain = routingInfo.getChain(chainId);
  return chain && std::any_of(chain->targets.begin(), chain->targets.end(), [](auto t) {
           return t.publicState == flat::PublicTargetState::SERVING;
         });
}

struct BlobMeta {
  SERDE_STRUCT_FIELD(length, uint32_t(0));
  SERDE_STRUCT_FIELD(encoding, EncodingType());
  SERDE_STRUCT_FIELD(dataFragments, uint8_t(0));
  SERDE_STRUCT_FIELD(parityFragments, uint8_t(0));
  SERDE_STRUCT_FIELD(ecTableId, flat::ChainTableId());
  SERDE_STRUCT_FIELD(ecTableVersion, flat::ChainTableVersion());
  SERDE_STRUCT_FIELD(ecChainStart, uint32_t(0));
  SERDE_STRUCT_FIELD(checksum, ChecksumInfo{});
  SERDE_STRUCT_FIELD(shuffleSeed, uint64_t{0});

 public:
  ETag etag;
  std::optional<IOResult> ioresult;

  Result<Void> deserialize(flat::ChainId chainId, const ChunkId &blobId, IOResult ioresult) {
    auto checksum = ChecksumInfo::create(ioresult.checksum.type,
                                         (const uint8_t *)ioresult.allocatedBuf.data.data(),
                                         ioresult.allocatedBuf.data.size());
    if (ioresult.checksum != checksum) {
      XLOGF(DFATAL, "Blob {}@{}, result {}, actual checksum {}", blobId, chainId, ioresult, checksum);
      return makeError(StorageClientCode::kDataCorruption, "blob meta checksum mismatch");
    }
    auto result = serde::deserialize(*this, ioresult.allocatedBuf);
    if (!result) {
      XLOGF(CRITICAL, "Failed to deserialize meta of blob {}@{}, checksum {}", blobId, chainId, checksum);
      return makeError(StorageClientCode::kDataCorruption, "failed to deserialize blob meta");
    }
    this->etag = ioresult.etag;
    this->ioresult = std::move(ioresult);
    return Void{};
  }

  Result<Void> deserialize(flat::ChainId chainId, const ChunkMeta &chunk) {
    XLOGF_IF(FATAL, chunk.chunkId.data()[0] != ChunkType::MetaChunk, "BUG");
    auto ioresult = IOResult(chunk.inlineData.size(),
                             chunk.commitVer,
                             chunk.updateVer,
                             {},
                             chunk.chainVer,
                             chunk.etag,
                             chunk.length);
    ioresult.allocatedBuf = UInt8Vector((uint8_t *)chunk.inlineData.data(), chunk.inlineData.size());
    return deserialize(chainId, getBlobId(chunk.chunkId), std::move(ioresult));
  }

  EncodingArgs encodingArgs() const {
    return EncodingArgs{
        .encodingType = encoding,
        .dataFragments = dataFragments,
        .parityFragments = parityFragments,
        .wordSize = 8,
    };
  }

  size_t totalFragments() const { return dataFragments + parityFragments; }

  Result<IErasureCodePtr> ecInstance() const {
    auto ec = ErasureCodeFactory::createErasureCode(encodingArgs());
    if (!ec) {
      return makeError(StorageClientCode::kInvalidArg,
                       fmt::format("failed to create erasure code, encoding args {}", encodingArgs()));
    }
    return ec;
  }

  Result<std::vector<flat::ChainId>> ecChains(
      const std::shared_ptr<const hf3fs::client::RoutingInfo> &routingInfo) const {
    if (!routingInfo || !routingInfo->raw()) {
      return makeError(StorageClientCode::kRoutingError, "Routing info not ready");
    }
    return getECChains(*routingInfo->raw(),
                       ecTableId,
                       ecTableVersion,
                       ecChainStart,
                       dataFragments + parityFragments,
                       shuffleSeed);
  }

  struct ErasureCode {
    // Raw pointer to avoid a shared_ptr refcount bump per IO; the instance is
    // owned forever by ErasureCodeFactory's global cache.
    IErasureCode *instance;
    uint32_t alignSize;
    uint32_t fragmentLength;
  };

  Result<ErasureCode> getErasureCode() const {
    auto cached = ErasureCodeFactory::getCachedInstance(encodingArgs());
    if (!cached) {
      return makeError(StorageClientCode::kInvalidArg,
                       fmt::format("failed to create erasure code, encoding args {}", encodingArgs()));
    }
    XLOGF_IF(FATAL, cached->alignSize != 1, "BUG");
    auto fragmentLength = ALIGN_UPPER(length, dataFragments) / dataFragments;
    return ErasureCode{cached->instance.get(), (uint32_t)cached->alignSize, fragmentLength};
  }

  uint32_t fragmentLength() const {
    XLOGF_IF(FATAL, !dataFragments || !parityFragments, "Invalid Args");
    return ALIGN_UPPER(length, dataFragments) / dataFragments;
  }

  IOResult createBlobIOResult(size_t readLength, ChecksumInfo checksum) const {
    XLOGF_IF(FATAL, !ioresult, "BUG: createBlobIOResult on a BlobMeta without ioresult");
    // chunkTotalLen carries the full blob length, matching what CR reads report.
    return IOResult(readLength,
                    ioresult->commitVer,
                    ioresult->updateVer,
                    checksum,
                    ioresult->commitChainVer,
                    etag,
                    length);
  }
};

struct GcInfo {
  SERDE_STRUCT_FIELD(ecEtag, ETag());
  SERDE_STRUCT_FIELD(ecTableId, flat::ChainTableId());
  SERDE_STRUCT_FIELD(ecTableVersion, flat::ChainTableVersion());
  SERDE_STRUCT_FIELD(ecChainStart, uint32_t(0));
  SERDE_STRUCT_FIELD(ecChainCnt, uint32_t(0));
  SERDE_STRUCT_FIELD(started, false);
  SERDE_STRUCT_FIELD(timestamp, UtcTime{});
  SERDE_STRUCT_FIELD(shuffleSeed, uint64_t{0});

 public:
  ETag gcEtag;
  std::optional<IOResult> ioresult;

  Result<Void> deserialize(flat::ChainId chainId, const ChunkId &blobId, IOResult ioresult) {
    auto checksum = ChecksumInfo::create(ioresult.checksum.type,
                                         (const uint8_t *)ioresult.allocatedBuf.data.data(),
                                         ioresult.allocatedBuf.data.size());
    if (ioresult.checksum != checksum) {
      XLOGF(DFATAL, "GcInfo {}@{}, result {}, actual checksum {}", blobId, chainId, ioresult, checksum);
      return makeError(StorageClientCode::kDataCorruption, "GcInfo checksum mismatch");
    }
    auto result = serde::deserialize(*this, ioresult.allocatedBuf);
    if (!result) {
      XLOGF(CRITICAL, "Failed to deserialize GcInfo of blob {}@{}", blobId, chainId);
      return makeError(StorageClientCode::kDataCorruption, "failed to deserialize GcInfo");
    }
    this->gcEtag = ioresult.etag;
    this->ioresult = std::move(ioresult);
    return Void{};
  }

  Result<Void> deserialize(flat::ChainId chainId, const ChunkMeta &chunk) {
    XLOGF_IF(FATAL, chunk.chunkId.data()[0] != ChunkType::GcChunk, "BUG");
    auto ioresult = IOResult(chunk.inlineData.size(),
                             chunk.commitVer,
                             chunk.updateVer,
                             {},
                             chunk.chainVer,
                             chunk.etag,
                             chunk.length);
    ioresult.allocatedBuf = UInt8Vector((uint8_t *)chunk.inlineData.data(), chunk.inlineData.size());
    return deserialize(chainId, getBlobId(chunk.chunkId), std::move(ioresult));
  }

  GcInfo() = default;

  GcInfo(const BlobMeta &blobMeta, bool started, std::optional<ETag> etag = std::nullopt)
      : ecEtag(blobMeta.etag),
        ecTableId(blobMeta.ecTableId),
        ecTableVersion(blobMeta.ecTableVersion),
        ecChainStart(blobMeta.ecChainStart),
        ecChainCnt(blobMeta.dataFragments + blobMeta.parityFragments),
        started(started),
        timestamp(UtcClock::now()),
        shuffleSeed(blobMeta.shuffleSeed),
        gcEtag(etag.value_or(blobMeta.etag)) {}

  Result<std::vector<flat::ChainId>> ecChains(
      const std::shared_ptr<const hf3fs::client::RoutingInfo> &routingInfo) const {
    if (!routingInfo || !routingInfo->raw()) {
      return makeError(StorageClientCode::kRoutingError, "Routing info not ready");
    }
    return getECChains(*routingInfo->raw(), ecTableId, ecTableVersion, ecChainStart, ecChainCnt, shuffleSeed);
  }
};

}  // namespace hf3fs::storage::client::blob