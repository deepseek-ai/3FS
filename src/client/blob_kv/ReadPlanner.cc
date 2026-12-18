#include "client/blob_kv/ReadPlanner.h"

#include <algorithm>
#include <cassert>
#include <cstring>
#include <folly/memory/UninitializedMemoryHacks.h>
#include <limits>
#include <tuple>
#include <utility>

#include "common/utils/Crc32c.h"

namespace hf3fs::blob_kv {

namespace {

Result<uint64_t> validateLogicalSize(const KeyRecord &record, const TableConfig &config) {
  if (record.isInlineValue()) {
    const uint64_t logicalSize = static_cast<uint64_t>(record.inlineSize);
    if (logicalSize > config.max_value_size()) [[unlikely]] {
      return makeError(StatusCode::kDataCorruption,
                       fmt::format("inline value size {} exceeds max_value_size {}",
                                   logicalSize,
                                   static_cast<uint64_t>(config.max_value_size())));
    }
    return logicalSize;
  }
  return validateLocations(record, config.chunk_size(), config.max_value_size(), config.chunkDataCapacity());
}

}  // namespace

Result<ValidatedKeyRecord> decodeKeyRecord(std::string_view bytes, const TableConfig &config) {
  auto record = decodeMetaChunkRecord(bytes);
  RETURN_ON_ERROR(record);
  auto logicalSize = validateLogicalSize(*record, config);
  RETURN_ON_ERROR(logicalSize);
  return ValidatedKeyRecord{.record = std::move(*record), .logicalSize = *logicalSize};
}

void appendReadParts(Uuid table,
                     size_t requestIndex,
                     const KeyRecord &meta,
                     uint64_t sliceOffset,
                     uint64_t sliceLength,
                     ReadBatchRuntime *batch) {
  assert(batch != nullptr);
  assert(requestIndex < batch->requests.size());
  if (sliceLength == 0) {
    return;
  }
  auto &request = batch->requests[requestIndex];
  assert(request.partCrc32cs.empty());
  request.partCrc32cs.reserve(meta.locations.size());
  const uint64_t sliceEnd = sliceOffset + sliceLength;
  const auto chainTableId = flat::ChainTableId(static_cast<uint32_t>(meta.chunkChainTableId));
  const auto chainTableVersion = flat::ChainTableVersion(static_cast<uint32_t>(meta.chunkChainTableVersion));
  uint64_t locationLogicalStart = 0;

  for (const auto &location : meta.locations) {
    if (locationLogicalStart >= sliceEnd) {
      break;
    }
    const uint64_t locationLogicalEnd = locationLogicalStart + location.size;
    if (locationLogicalEnd > sliceOffset) {
      // decodeKeyRecord has already validated every UUID and physical range.
      auto chunkUuid = uuidFromLocation(location);
      assert(chunkUuid.hasValue());
      const uint64_t overlapStart = std::max(locationLogicalStart, sliceOffset);
      const uint64_t overlapEnd = std::min(locationLogicalEnd, sliceEnd);
      const auto length = static_cast<uint32_t>(overlapEnd - overlapStart);
      const size_t partIndex = request.partCrc32cs.size();
      request.partCrc32cs.push_back(ReadRequestRuntime::PartCrc32c{.length = length, .crc32c = 0});
      batch->parts.push_back(ReadPartPlan{
          .requestIndex = requestIndex,
          .partIndex = partIndex,
          .length = length,
          .logicalOffset = overlapStart - sliceOffset,
          .dataChunkId = makeBlobId(table, *chunkUuid),
          .tableId = chainTableId,
          .tableVersion = chainTableVersion,
          .chunkOffset = static_cast<uint32_t>(uint64_t(location.offset) + (overlapStart - locationLogicalStart)),
      });
    }
    locationLogicalStart = locationLogicalEnd;
  }
  assert(sliceEnd <= locationLogicalStart);
}

std::span<uint8_t> ReadOutputBuffer::ensureAllocated(uint64_t size) {
  if (!attached_ && size > 0 && owned_.empty()) {
    folly::resizeWithoutInitialization(owned_, size);
    span_ = owned_;
  }
  return span_;
}

void ReadRequestRuntime::attachOutput(std::span<uint8_t> callerOutput) {
  assert(callerOutput.size() == logicalSize);
  destination.attach(callerOutput);
}

void ReadRequestRuntime::ensureOutputBuffer() { destination.ensureAllocated(logicalSize); }

void ReadRequestRuntime::releaseOutput() {
  destination.release();
  std::vector<uint8_t>{}.swap(inlineMetaChunk);
}

void ReadRequestRuntime::commitPart(const ReadPartPlan &part, const uint8_t *scratchData, uint32_t scratchCrc32c) {
  const auto dst = destination.span();
  assert(part.logicalOffset <= dst.size());
  assert(part.length <= dst.size() - part.logicalOffset);
  assert(part.partIndex < partCrc32cs.size() && partCrc32cs[part.partIndex].length == part.length);
  std::memcpy(dst.data() + part.logicalOffset, scratchData, part.length);
  partCrc32cs[part.partIndex].crc32c = scratchCrc32c;
}

Result<Void> ReadRequestRuntime::materializeInlineValue(bool verifyCrc) {
  assert(hasInlineValue());
  assert(logicalSize <= inlineMetaChunk.size());
  const auto payload = std::span<const uint8_t>(inlineMetaChunk).last(logicalSize);
  if (verifyCrc) {
    const uint32_t actual = crc32c::checksum(payload.data(), payload.size());
    if (actual != meta.crc32) [[unlikely]] {
      releaseOutput();
      return makeError(
          StatusCode::kDataCorruption,
          fmt::format("BlobKV inline value CRC32C mismatch: actual={:08x}, expected={:08x}", actual, meta.crc32));
    }
  }
  const auto dst = destination.ensureAllocated(logicalSize);
  assert(dst.size() == payload.size());
  std::memcpy(dst.data(), payload.data(), payload.size());
  std::vector<uint8_t>{}.swap(inlineMetaChunk);
  return Void{};
}

GetRsp ReadRequestRuntime::intoResponse() && {
  return GetRsp{.meta = std::move(meta),
                .data = destination.takeOwned(),
                .etag = std::move(etag),
                .logicalSize = logicalSize,
                .readIntoOutputBuffer = destination.isAttached()};
}

uint32_t ReadRequestRuntime::computeCombinedCrc32c() const {
  if (partCrc32cs.empty()) {
    return 0;
  }
  uint32_t combinedCrc32c = partCrc32cs[0].crc32c;
  for (size_t partIndex = 1; partIndex < partCrc32cs.size(); ++partIndex) {
    combinedCrc32c = crc32c::combine(combinedCrc32c, partCrc32cs[partIndex].crc32c, partCrc32cs[partIndex].length);
  }
  return combinedCrc32c;
}

bool ReadBatchRuntime::materializeInlineValues(bool verifyCrc, GetResults *results) {
  assert(results != nullptr);
  if (!hasInlineReads) {
    return false;
  }
  for (size_t i = 0; i < requests.size(); ++i) {
    auto &request = requests[i];
    if (!request.hasInlineValue()) {
      continue;
    }
    if ((*results)[i].hasError()) {
      request.releaseOutput();
      continue;
    }
    if (auto res = request.materializeInlineValue(verifyCrc); res.hasError()) {
      (*results)[i] = makeError(std::move(res.error()));
      continue;
    }
    (*results)[i] = std::optional<GetRsp>(std::move(request).intoResponse());
  }
  return true;
}

MetaReadBatch MetaReadBatch::build(Uuid table, std::span<const GetReq> reqs, uint32_t maxKeyLen, GetResults &results) {
  MetaReadBatch batch;
  batch.metaChunkIds_.reserve(reqs.size());
  batch.requestIndices_.reserve(reqs.size());

  for (size_t i = 0; i < reqs.size(); ++i) {
    if (auto validation = validateKey(reqs[i].key, maxKeyLen); validation.hasError()) [[unlikely]] {
      results[i] = makeError(std::move(validation.error()));
      continue;
    }
    batch.metaChunkIds_.push_back(makeMetaChunkId(table, reqs[i].key));
    batch.requestIndices_.push_back(i);
  }
  return batch;
}

Result<ReadBatchRuntime> prepareReadBatch(const MetaReadBatch &metaBatch,
                                          std::span<KeyStore::ReadResult> metaResults,
                                          Uuid table,
                                          ReadPayloadMode mode,
                                          const TableConfig &tableConfig,
                                          uint64_t maxLogicalBytes,
                                          GetResults &results) {
  if (metaBatch.size() != metaResults.size()) [[unlikely]] {
    return makeError(
        StatusCode::kFoundBug,
        fmt::format("read preparation size mismatch: requests={} metadata={}", metaBatch.size(), metaResults.size()));
  }

  const size_t requestCount = results.size();
  ReadBatchRuntime runtime;
  runtime.requests.resize(requestCount);
  if (mode == ReadPayloadMode::kFullValues) {
    runtime.parts.reserve(metaBatch.size());
  }

  uint64_t aggregateReadBytes = 0;
  for (size_t j = 0; j < metaBatch.size(); ++j) {
    const size_t requestIndex = metaBatch.requestIndex(j);
    if (requestIndex >= requestCount) [[unlikely]] {
      return makeError(
          StatusCode::kFoundBug,
          fmt::format("read preparation request index {} exceeds request count {}", requestIndex, requestCount));
    }
    auto &metaResult = metaResults[j];
    if (!metaResult.status.isOK()) {
      if (metaResult.status.code() == StorageClientCode::kChunkNotFound) {
        ++runtime.numNotFound;
      } else {
        results[requestIndex] = makeError(std::move(metaResult.status));
      }
      continue;
    }

    auto decoded = decodeKeyRecord(
        std::string_view(reinterpret_cast<const char *>(metaResult.data.data()), metaResult.data.size()),
        tableConfig);
    if (decoded.hasError()) {
      results[requestIndex] = makeError(std::move(decoded.error()));
      continue;
    }

    if (decoded->record.tombstone) {
      ++runtime.numNotFound;
      continue;
    }

    if (mode == ReadPayloadMode::kMetadataOnly ||
        (mode == ReadPayloadMode::kInlineOnly && !decoded->record.isInlineValue())) {
      results[requestIndex] = std::optional<GetRsp>(GetRsp{.meta = std::move(decoded->record),
                                                           .data = {},
                                                           .etag = std::move(metaResult.etag),
                                                           .logicalSize = decoded->logicalSize});
      continue;
    }

    if (mode == ReadPayloadMode::kFullValues) {
      if (decoded->logicalSize > maxLogicalBytes - aggregateReadBytes) {
        return makeError(StatusCode::kInvalidArg,
                         fmt::format("batchGet logical bytes exceed limit {}", maxLogicalBytes));
      }
      aggregateReadBytes += decoded->logicalSize;
    }

    if (decoded->record.locations.empty() && !decoded->record.isInlineValue()) {
      results[requestIndex] = std::optional<GetRsp>(GetRsp{.meta = std::move(decoded->record),
                                                           .data = {},
                                                           .etag = std::move(metaResult.etag),
                                                           .logicalSize = decoded->logicalSize});
      continue;
    }

    auto &request = runtime.requests[requestIndex];
    request.meta = std::move(decoded->record);
    request.etag = std::move(metaResult.etag);
    request.logicalSize = decoded->logicalSize;
    if (request.hasInlineValue()) {
      request.inlineMetaChunk = std::move(metaResult.data);
      runtime.hasInlineReads = true;
    } else {
      appendReadParts(table, requestIndex, request.meta, /*sliceOffset=*/0, request.logicalSize, &runtime);
    }
  }

  return runtime;
}

void eraseFailedParts(std::vector<ReadPartPlan> &parts, const GetResults &results) {
  std::erase_if(parts, [&results](const ReadPartPlan &part) { return results[part.requestIndex].hasError(); });
}

uint64_t returnedValueBytes(const GetResults &results) {
  uint64_t bytes = 0;
  for (const auto &result : results) {
    if (result.hasValue() && result->has_value()) {
      bytes += (**result).logicalSize;
    }
  }
  return bytes;
}

std::vector<size_t> requestsToReread(const ReadBatchRuntime &batch, const GetResults &results) {
  std::vector<size_t> indices;
  for (size_t i = 0; i < results.size(); ++i) {
    if (results[i].hasError() && results[i].error().code() == StorageClientCode::kChunkNotFound &&
        !batch.requests[i].meta.locations.empty()) {
      indices.push_back(i);
    }
  }
  return indices;
}

void sortReadPartsByLocality(std::span<ReadPartPlan> parts) {
  // Physical locality sort (see header): group by target HDD node, then 16MiB
  // chunk, then ascending offset. Logical part order is preserved separately
  // via logicalOffset, so this is safe to reorder for disk access patterns.
  std::sort(parts.begin(), parts.end(), [](const ReadPartPlan &a, const ReadPartPlan &b) {
    return std::tie(a.chainId, a.dataChunkId, a.chunkOffset) < std::tie(b.chainId, b.dataChunkId, b.chunkOffset);
  });
}

}  // namespace hf3fs::blob_kv
