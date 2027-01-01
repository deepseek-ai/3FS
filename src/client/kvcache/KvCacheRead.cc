#include <algorithm>
#include <cstring>
#include <fmt/format.h>
#include <folly/Random.h>
#include <folly/logging/xlog.h>
#include <random>
#include <vector>

#include "client/kvcache/KvCacheBlobMeta.h"
#include "client/kvcache/KvCacheClient.h"
#include "client/kvcache/KvCacheFragments.h"
#include "client/kvcache/KvCacheKey.h"
#include "client/kvcache/Metrics.h"
#include "client/storage/blob/Blob.h"
#include "common/net/ib/RDMABuf.h"
#include "common/utils/Result.h"
#include "common/utils/Status.h"
#include "common/utils/StatusCode.h"
#include "erasure_coding/IsalErasureCodeHelper.h"
#include "fbs/storage/Common.h"

namespace hf3fs::kvcache {

using hf3fs::storage::client::isPermanentError;

namespace {

using ECFragmentReadStatus = detail::ECFragmentReadStatus;

/// Classify a single EC fragment read result.
ECFragmentReadStatus classifyFragmentRead(const ReadIO &read, const ETag &expectedEtag) {
  auto statusCode = read.statusCode();
  if (statusCode == StatusCode::kOK && read.result.etag == expectedEtag) return ECFragmentReadStatus::kSuccess;
  if (statusCode == StatusCode::kOK) return ECFragmentReadStatus::kDefinitiveFailure;  // etag mismatch
  if (statusCode == StorageClientCode::kChunkNotFound) return ECFragmentReadStatus::kDefinitiveFailure;
  return ECFragmentReadStatus::kTransientError;
}

/// Check chain availability and select k+extra fragments to read.
/// Prefers data fragments (indices < k) when preferDataFragments is true,
/// otherwise randomly shuffles using randomSeed.
/// Returns error if fewer than k chains are available.
template <typename ECChainsT>
Result<std::vector<uint32_t>> selectFragmentsToRead(const flat::RoutingInfo &routingInfo,
                                                    const ECChainsT &ecChains,
                                                    uint8_t k,
                                                    uint8_t m,
                                                    uint32_t extraFragments,
                                                    bool preferDataFragments,
                                                    uint32_t randomSeed) {
  auto total = (uint32_t)(k + m);
  std::vector<uint32_t> availableIndices;
  availableIndices.reserve(total);

  for (uint32_t i = 0; i < total; i++) {
    if (hf3fs::storage::client::blob::chainAvailable(routingInfo, ecChains[i])) {
      availableIndices.push_back(i);
    }
  }
  if (availableIndices.size() < k) {
    return MAKE_ERROR_F(StorageClientCode::kChainUnavailable,
                        "only {} available EC chains, need {}",
                        availableIndices.size(),
                        k);
  }

  auto extra = std::min(extraFragments, (uint32_t)m);
  auto numToRead = std::min((uint32_t)k + extra, (uint32_t)availableIndices.size());

  std::vector<uint32_t> selectedIndices;
  selectedIndices.reserve(numToRead);

  if (preferDataFragments) {
    for (auto idx : availableIndices) {
      if (idx < k && selectedIndices.size() < numToRead) {
        selectedIndices.push_back(idx);
      }
    }
    for (auto idx : availableIndices) {
      if (idx >= k && selectedIndices.size() < numToRead) {
        selectedIndices.push_back(idx);
      }
    }
  } else {
    std::mt19937 rng(randomSeed);
    std::shuffle(availableIndices.begin(), availableIndices.end(), rng);
    selectedIndices.assign(availableIndices.begin(), availableIndices.begin() + numToRead);
  }

  return selectedIndices;
}

// Use all available data fragments first. ISA-L and CUDA consume the same
// ordered input indices and produce the same missing systematic rows.
Result<Void> decodeFragments(const std::vector<uint32_t> &matched,
                             erasure_coding::IsalErasureCodeHelper &helper,
                             detail::ECBuffer &layout,
                             std::span<std::optional<ChecksumInfo>> checksums) {
  const auto k = helper.k();
  std::vector<uint32_t> selected, missing;
  for (uint32_t i = 0; i < k; ++i) {
    (std::ranges::find(matched, i) == matched.end() ? missing : selected).push_back(i);
  }
  if (missing.empty()) return Void{};
  for (auto i : matched) {
    if (i >= k && selected.size() < k) selected.push_back(i);
  }
  if (selected.size() != k) return makeError(StorageClientCode::kServerError, "insufficient EC inputs");

  if (auto cuda = layout.data.cuda()) {
    auto matrix = helper.decodeMatrix(selected);
    RETURN_ON_ERROR(matrix);
    std::vector<net::RDMABuf> inputs, outputs;
    std::vector<uint8_t> coefficients;
    for (auto i : selected) inputs.push_back(layout.fragment(i));
    for (auto i : missing) {
      outputs.push_back(layout.fragment(i));
      auto row = matrix->data() + i * k;
      coefficients.insert(coefficients.end(), row, row + k);
    }
    RETURN_ON_ERROR(cuda->transform(inputs, outputs, coefficients));
    if (!checksums.empty()) {
      auto crcs = cuda->checksums(outputs);
      RETURN_ON_ERROR(crcs);
      for (size_t i = 0; i < missing.size(); ++i) {
        checksums[missing[i]] = ChecksumInfo{ChecksumType::CRC32C, (*crcs)[i]};
      }
    }
  } else {
    const uint8_t *inputs[256];
    for (size_t i = 0; i < k; ++i) inputs[i] = layout.data.ptr() + size_t(selected[i]) * layout.fragmentLen;
    for (auto idx : missing) {
      RETURN_ON_ERROR(helper.reconstruct(idx,
                                         inputs,
                                         selected.data(),
                                         k,
                                         layout.fragmentLen,
                                         layout.data.ptr() + size_t(idx) * layout.fragmentLen));
    }
  }
  num_ec_decoded.addSample(1);
  num_ec_decoded_bytes.addSample(missing.size() * layout.fragmentLen);
  return Void{};
}

/// Verify EC data checksum using CRC combine.
/// dataFragIOCrcs.size() == k. Each element is the IO-returned checksum for that data fragment
/// if available, or nullopt to compute from buffer.
Result<Void> verifyECDataChecksum(uint32_t fragmentLen,
                                  uint64_t dataLength,
                                  uint32_t expectedChecksum,
                                  net::RDMABuf buffer,
                                  std::span<const std::optional<ChecksumInfo>> dataFragIOCrcs,
                                  const ChunkId &blobId,
                                  flat::ChainId chainId) {
  auto k = static_cast<uint8_t>(dataFragIOCrcs.size());
  ChecksumInfo combined{ChecksumType::CRC32C, 0};
  for (uint8_t dataIdx = 0; dataIdx < k; dataIdx++) {
    if (buffer.isCuda() && !dataFragIOCrcs[dataIdx]) {
      return makeError(StorageClientCode::kChecksumMismatch, "missing verified CUDA fragment checksum");
    }
    auto fragCrc = dataFragIOCrcs[dataIdx].has_value()
                       ? *dataFragIOCrcs[dataIdx]
                       : ChecksumInfo::create(ChecksumType::CRC32C, buffer.ptr() + dataIdx * fragmentLen, fragmentLen);
    if (dataIdx == 0) {
      combined = fragCrc;
    } else {
      RETURN_ON_ERROR(combined.combine(fragCrc, fragmentLen));
    }
  }

  // combined covers k*fragmentLen bytes (padded); expectedChecksum covers dataLength bytes.
  // Extend expectedChecksum with zero-padding CRC so both sides match the same byte range.
  auto expected = ChecksumInfo{ChecksumType::CRC32C, expectedChecksum};
  auto padLen = static_cast<size_t>((uint64_t)k * fragmentLen - dataLength);
  if (padLen > 0) {
    uint8_t zeros[256] = {};
    XLOGF_IF(FATAL, padLen > sizeof(zeros), "BUG: padLen {} exceeds zeros buffer", padLen);
    auto zeroCrc = ChecksumInfo::create(ChecksumType::CRC32C, zeros, padLen);
    auto r = expected.combine(zeroCrc, padLen);
    XLOGF_IF(FATAL, !r, "BUG: CRC combine (padding) failed");
  }

  if (combined.value != expected.value) {
    XLOGF(DFATAL,
          "EC blob {}@{} checksum mismatch (combine): combined={}, expected={} (length={}, k={})",
          blobId,
          chainId,
          combined.value,
          expected.value,
          dataLength,
          k);
    return makeError(StorageClientCode::kChecksumMismatch, "EC blob checksum mismatch");
  }

  return Void{};
}

}  // namespace

// ============================================================================
// read — batch read entry point
// Ref: blob batchRead() in blob/BatchRead.cc
// ============================================================================

CoTask<std::vector<Result<std::optional<KvBlobReadRsp>>>> KvCacheClient::read(const std::string &table,
                                                                              std::span<KvBlobReadReq> reqs,
                                                                              bool metaOnly,
                                                                              std::optional<uint64_t> timeout_us,
                                                                              bool skipUpdateAccessTs) {
  auto configResult = validateAndGetConfig(table);
  if (!configResult) {
    std::vector<Result<std::optional<KvBlobReadRsp>>> results(reqs.size(), makeError(configResult.error()));
    co_return results;
  }
  auto &config = **configResult;

  // Fast path for metaOnly (check): bypass transaction framework.
  if (metaOnly && config.enable_check_fast_path) {
    co_return co_await checkFastPath(table, reqs, timeout_us, skipUpdateAccessTs);
  }

  const auto apiType = metaOnly ? KvApiType::kCheck : KvApiType::kRead;
  const auto &tableTagSet = config.ioTagCaches[static_cast<size_t>(apiType)].opTagSet;
  monitor::ScopedLatencyWriter overallLat(overall_latency, tableTagSet);
  num_ops.addSample(1, tableTagSet);
  batch_size.addSample(reqs.size(), tableTagSet);

  // Per-chunk access timestamp control: only update MetaChunk's access time.
  // Full read updates primaryTs; metaOnly updates secondaryTs.
  auto metaReadFlags = ReadFlags{};
  if (!skipUpdateAccessTs) {
    metaReadFlags = metaOnly ? ReadFlags::UPDATE_ACCESS_TS_SECONDARY : ReadFlags::UPDATE_ACCESS_TS_PRIMARY;
  }

  auto readStartTime = RelativeTime::now();
  auto results = co_await startTransactions<KvBlobReadReq, std::optional<KvBlobReadRsp>>(
      reqs,
      [this, &table, metaOnly, metaReadFlags, readStartTime, timeout_us](
          KvExecutionContextWrapper &context,
          KvBlobReadReq &req) -> CoTask<Result<std::optional<KvBlobReadRsp>>> {
        if (timeout_us.has_value() && *timeout_us > 0) {
          context.readDeadline = readStartTime + Duration(std::chrono::microseconds(*timeout_us));
        }
        return readImpl(context, table, req, metaOnly, metaReadFlags);
      },
      [](const KvBlobReadReq &r) { return fmt::format("read {}", r.key); },
      config,
      apiType,
      timeout_us);

  num_blobs.addSample(reqs.size(), tableTagSet);
  int64_t totalDataBytes = 0;
  int64_t notFoundCount = 0;
  for (size_t i = 0; i < results.size(); i++) {
    if (!results[i]) {
      num_failed_blobs.addSample(1, errorTagSet(tableTagSet, results[i].error().code()));
      if (results[i].error().code() == StorageClientCode::kECBlobUnrecoverable) {
        XLOGF(ERR, "read {} blob unrecoverable: key={}", table, reqs[i].key);
      }
    } else if (results[i]->has_value()) {
      totalDataBytes += (*results[i])->dataLength;
    } else {
      notFoundCount++;
    }
  }
  if (totalDataBytes > 0) {
    data_bytes.addSample(totalDataBytes, tableTagSet);
  }
  if (notFoundCount > 0) {
    num_blob_not_found.addSample(notFoundCount, tableTagSet);
  }
  co_return results;
}

// ============================================================================
// readImpl — single blob read
// Ref: blob readImpl() in blob/BatchRead.cc
// ============================================================================

CoTask<Result<std::optional<KvBlobReadRsp>>> KvCacheClient::readImpl(KvExecutionContextWrapper &context,
                                                                     const std::string &table,
                                                                     KvBlobReadReq &req,
                                                                     bool metaOnly,
                                                                     ReadFlags metaReadFlags) {
  const auto &config = context.config;
  CO_RETURN_ON_ERROR(req.validate());
  if (req.buffer.isCuda() && !metaOnly &&
      (storageConfig_.net_client().force_use_tcp() ||
       (config.enable_checksum_on_read && storageConfig_.chunk_checksum_type() != ChecksumType::CRC32C))) {
    co_return makeError(StorageClientCode::kInvalidArg,
                        "GDR reads require RDMA and CRC32C when verification is enabled");
  }

  auto physicalKey = makePhysicalKey(table, req.key.key);

  auto crChainResult = getCRChain(table, req.key, config, *context.crChains);
  CO_RETURN_ON_ERROR(crChainResult);
  auto crChainId = crChainResult->chainId;
  auto blobId = blobKeyToChunkId(physicalKey);
  XLOGF_IF(FATAL, !isKvBlobId(blobId), "BUG: blobId has invalid prefix, key={}", req.key);

  // Read CR state. For metaOnly, only read MetaChunk.
  // GcChunk is not needed on the read path — it is only used by write/remove/GC.
  // When read_cr_buffer_size == 0, skip DataChunk in the initial probe — only read data
  // after confirming the blob is CR (avoids unnecessary DataChunk read for EC blobs).
  bool updateAllReplicas = metaReadFlags != ReadFlags{} && (metaOnly ? config.check_update_all_replicas_access_ts
                                                                     : config.read_update_all_replicas_access_ts);
  uint8_t crReadMask = kReadMeta;
  auto initialDataBuf = net::RDMABuf{};
  // Speculative DataChunk read. Clamp the probe to the buffer size and skip it entirely when there
  // is no buffer: subrange() returns an empty RDMABuf when the requested range exceeds the buffer,
  // which would make readCR fail with "kReadData requires a valid dataBuffer". A zero-length blob
  // has no DataChunk and is read without a buffer at all.
  auto probeLen = std::min<uint64_t>(config.read_cr_buffer_size, req.buffer.size());
  if (!metaOnly && probeLen > 0 && !updateAllReplicas) {
    crReadMask |= kReadData;
    initialDataBuf = req.buffer.subrange(0, static_cast<size_t>(probeLen));
  }

  // Read CR.
  Result<detail::KvCRReadResult> crResult = makeError(StorageClientCode::kNotInitialized);
  if (updateAllReplicas) {
    crResult = co_await readCRMetaAllReplicas(context, crChainId, blobId, req.key, metaReadFlags);
  } else {
    crResult = co_await readCR(context, crChainId, blobId, req.key, crReadMask, initialDataBuf, metaReadFlags);
  }
  CO_RETURN_ON_ERROR(crResult);

  // MetaChunk not found — blob does not exist
  if (!crResult->meta) {
    if (kvConfig_.enable_log_blob_not_found() && !metaOnly) {
      XLOGF(INFO, "read blob not found: key={} chain={}", req.key, crChainId);
    }
    co_return std::optional<KvBlobReadRsp>(std::nullopt);
  }

  auto &meta = *crResult->meta;

  // Reads and slow-path checks both treat per-blob EC data as missing during rollback.
  if (config.per_blob_ec_rollback && meta.isPerBlobEc()) {
    if (kvConfig_.enable_log_blob_not_found() && !metaOnly) {
      XLOGF(INFO, "read per-blob EC blob treated as not-found under rollback: key={} chain={}", req.key, crChainId);
    }
    co_return std::optional<KvBlobReadRsp>(std::nullopt);
  }

  // metaOnly — return meta without data
  if (metaOnly) {
    co_return KvBlobReadRsp{std::move(meta), 0};
  }

  // Validate user buffer size before reading data
  if (meta.storageType == StorageType::CR) {
    num_read_cr.addSample(1, context.ioTagCache.opTagSet);
    // Zero-length blob: by design it has no DataChunk, so there is nothing to read
    // and no buffer is required. Short-circuit before readAndValidateCRData, which would otherwise
    // treat the absent DataChunk as corruption.
    if (meta.length == 0) {
      co_return KvBlobReadRsp{std::move(meta), 0};
    }
    if (req.buffer.size() < meta.length) {
      co_return MAKE_ERROR_F(StorageClientCode::kInvalidArg,
                             "CR read buffer too small: {} < {}",
                             req.buffer.size(),
                             meta.length);
    }
  } else {
    num_read_ec.addSample(1, context.ioTagCache.opTagSet);
    // EC buffer-size validation is done inside readEC, after the EC group is resolved
    // (k+m and fragment length depend on the selected group).
  }

  if (meta.storageType == StorageType::CR) {
    auto dataLen = co_await readAndValidateCRData(context, crChainId, blobId, req.key, meta, *crResult, req.buffer);
    CO_RETURN_ON_ERROR(dataLen);
    co_return KvBlobReadRsp{std::move(meta), *dataLen};
  } else {
    CO_RETURN_ON_ERROR(co_await readEC(context, crChainId, blobId, req.key, meta, req.buffer));
    auto len = meta.length;
    co_return KvBlobReadRsp{std::move(meta), len};
  }
}

// ============================================================================
// readCRMetaAllReplicas — meta-only read sent to both head and tail targets
// Updates access timestamps on all replicas. Data is NOT read here — the caller
// must use readAndValidateCRData afterwards for CR blobs.
// ============================================================================

CoTryTask<detail::KvCRReadResult> KvCacheClient::readCRMetaAllReplicas(KvExecutionContextWrapper &context,
                                                                       flat::ChainId chainId,
                                                                       const ChunkId &blobId,
                                                                       const KvBlobKey &blobKey,
                                                                       ReadFlags metaReadFlags) {
  std::vector<ReadIO> headReads;
  headReads.push_back(
      context.createGet(chainId, blobId, KvMetaChunk, context.maxMetaChunkSize, nullptr, nullptr, metaReadFlags));
  std::vector<ReadIO> tailReads;
  tailReads.push_back(
      context.createGet(chainId, blobId, KvMetaChunk, context.maxMetaChunkSize, nullptr, nullptr, metaReadFlags));

  co_await folly::coro::collectAll(context.multiRead({headReads.begin(), headReads.end()},
                                                     false,
                                                     context.ioTagCache.readCR,
                                                     storage::client::TargetSelectionMode::PreferHead),
                                   context.multiRead({tailReads.begin(), tailReads.end()},
                                                     false,
                                                     context.ioTagCache.readCR,
                                                     storage::client::TargetSelectionMode::PreferTail));

  // Pick head result; fall back to tail if head had a hard error.
  ReadIO *primary = &headReads[0];
  auto headStatus = primary->status();
  if (!headStatus && headStatus.code() != StorageClientCode::kChunkNotFound) {
    auto tailStatus = tailReads[0].status();
    if (tailStatus || tailStatus.code() == StorageClientCode::kChunkNotFound) {
      primary = &tailReads[0];
    }
  }

  auto status = primary->status();
  if (!status && status.code() != StorageClientCode::kChunkNotFound) {
    co_return makeError(status);
  }

  detail::KvCRReadResult result;
  result.readMask = kReadMeta;

  if (!primary->result.lengthInfo) {
    result.meta = std::nullopt;
  } else {
    CO_RETURN_ON_ERROR(result.meta.emplace().deserialize(chainId, blobId, std::move(primary->result)));
  }

  co_return result;
}

// ============================================================================
// readAndValidateCRData — handle CR data: re-read, etag/checksum verify, copy
// ============================================================================

static Result<Void> verifyCRChecksum(const IOResult &data, const net::RDMABuf &buffer, const KvCacheBlobMeta &meta) {
  // StorageClient verifies the received bytes before reporting success. Host
  // configurations can request a transport checksum other than the blob CRC.
  auto crc = data.checksum;
  if (crc.type != ChecksumType::CRC32C && !buffer.isCuda()) {
    crc = ChecksumInfo::create(ChecksumType::CRC32C, buffer.ptr(), *data.lengthInfo);
  }
  if (crc.type != ChecksumType::CRC32C || crc.value != meta.checksum) {
    return makeError(StorageClientCode::kChecksumMismatch, "CR data checksum differs from metadata");
  }
  return Void{};
}

CoTryTask<uint64_t> KvCacheClient::readAndValidateCRData(KvExecutionContextWrapper &context,
                                                         flat::ChainId chainId,
                                                         const ChunkId &blobId,
                                                         const KvBlobKey &blobKey,
                                                         const KvCacheBlobMeta &meta,
                                                         detail::KvCRReadResult &crResult,
                                                         net::RDMABuf buffer) {
  const auto &config = context.config;
  // Zero-length CR blob has no DataChunk by design — nothing to read or validate.
  // readImpl already short-circuits this case; this is a defensive backstop for direct callers.
  if (meta.length == 0) {
    co_return 0;
  }
  // If DataChunk was not read in the initial probe (read_cr_buffer_size == 0) or
  // was truncated (read_cr_buffer_size < actual data length), (re-)read with full buffer.
  if (!crResult.dataResult || static_cast<uint64_t>(*crResult.dataResult->lengthInfo) < meta.length) {
    // Fast path: re-read the DataChunk ONLY. This re-read fires on the common path (every read when
    // read_cr_buffer_size == 0, i.e. data is not pre-probed), so carrying the MetaChunk along on every
    // re-read is pure overhead. The DataChunk carries its own etag; comparing it against the meta we
    // already validated is enough to confirm the data on the happy path, with no second meta read.
    auto reRead = co_await readCR(context, chainId, blobId, blobKey, kReadData, buffer.first(meta.length));
    CO_RETURN_ON_ERROR(reRead);

    const bool dataOk = reRead->dataResult && reRead->dataResult->etag == meta.etag;
    if (!dataOk) {
      // The DataChunk is missing, or its etag disagrees with the meta we validated. This is either a
      // benign concurrent-write race (writeCR flipping to a new version, CR→EC converting/deleting the
      // DataChunk, or a remove landing between the initial meta read and now) or genuine corruption.
      // A data-only read cannot tell them apart, so NOW — and only on this rare failure path — re-read
      // the MetaChunk to disambiguate. Note this meta read is sequenced after the data read rather than
      // atomic with it; that only makes the meta reflect a possibly-later state, which biases the
      // verdict toward "retry" (fewer false corruption reports), never toward masking a real race.
      // metaReadFlags defaults to ReadFlags{} (no access-ts update), so this does not re-bump the
      // access timestamp already updated by the initial meta read.
      auto metaReRead = co_await readCR(context, chainId, blobId, blobKey, kReadMeta, {});
      CO_RETURN_ON_ERROR(metaReRead);

      // meta advanced to a new version, or the blob was removed / converted (CR→EC): the meta we
      // validated is stale. Surface a retriable conflict (kChunkETagMismatch → kTxnWaitAndRetry via
      // toTransactionError) so the transaction re-runs readImpl against a fresh meta+data snapshot
      // (removed → not-found; new CR version → new data; EC → EC path). This is the benign race.
      const bool metaStale = !metaReRead->meta || metaReRead->meta->etag != meta.etag;
      if (metaStale) {
        XLOGF(INFO,
              "CR blob key={} chain={} meta changed on re-read (concurrent overwrite/remove), retrying",
              blobKey,
              chainId);
        co_return makeError(StorageClientCode::kChunkETagMismatch, "CR meta changed on re-read (concurrent write)");
      }
      // The meta is still the SAME version we just validated, yet the DataChunk is missing (or its
      // etag disagrees). This is NOT a write race — it is genuine corruption. Surface it hard instead
      // of looping retries until the txn deadline (which would mask the corruption as a spurious
      // kTxnWaitAndRetry timeout).
      XLOGF(DFATAL,
            "CR blob key={} chain={} stable meta etag={} but DataChunk {} on re-read — corruption",
            blobKey,
            chainId,
            meta.etag,
            reRead->dataResult ? fmt::format("etag={}", reRead->dataResult->etag) : "missing");
      co_return makeError(StorageClientCode::kChunkNotFound,
                          "CR DataChunk missing/etag-mismatch under stable meta (corruption)");
    }

    crResult.dataResult = std::move(*reRead->dataResult);
    if (config.enable_checksum_on_read) {
      CO_RETURN_ON_ERROR(verifyCRChecksum(*crResult.dataResult, buffer, meta));
    }
  }

  auto &dataResult = *crResult.dataResult;
  auto dataLen = static_cast<uint64_t>(*dataResult.lengthInfo);
  if (dataLen != meta.length || dataLen > buffer.size()) {
    co_return makeError(StorageClientCode::kProtocolMismatch, "CR data length differs from metadata");
  }

  // When RDMA read directly into user buffer (non-inline mode), allocatedBuf is empty
  // and data is already at buffer.ptr(). In inline transmission mode (TCP),
  // data is in allocatedBuf regardless of whether user buffer was provided.
  bool directRead = dataResult.allocatedBuf.data.empty();

  // Copy only if RDMA didn't read directly into user's buffer.
  if (!directRead) {
    if (buffer.isCuda()) co_return makeError(StorageClientCode::kProtocolMismatch, "inline CR data for CUDA");
    auto dataPtr = (uint8_t *)dataResult.allocatedBuf.data.data();
    memcpy(buffer.ptr(), dataPtr, dataLen);
  }

  co_return dataLen;
}

// ============================================================================
// readCR — parallel read MetaChunk + DataChunk + optional GcChunk
// All requested chunks are read in a single multiRead call, which provides
// atomicity: MetaChunk and DataChunk are guaranteed to be from the same
// snapshot, so we won't see a stale DataChunk with a newer MetaChunk.
// Ref: blob readCR() in blob/CRRead.cc
// ============================================================================

CoTryTask<detail::KvCRReadResult> KvCacheClient::readCR(KvExecutionContextWrapper &context,
                                                        flat::ChainId chainId,
                                                        const ChunkId &blobId,
                                                        const KvBlobKey &blobKey,
                                                        uint8_t readMask,
                                                        net::RDMABuf dataBuffer,
                                                        ReadFlags metaReadFlags,
                                                        const IOStepTag *ioTag) {
  const auto &config = context.config;
  XLOGF_IF(FATAL, !isKvBlobId(blobId), "BUG: not a kv blob id");

  bool readMeta = readMask & kReadMeta;
  bool readData = readMask & kReadData;
  bool readGc = readMask & kReadGc;

  // Create ReadIOs based on readMask.
  std::vector<ReadIO> reads;
  reads.reserve((readMeta ? 1 : 0) + (readData ? 1 : 0) + (readGc ? 1 : 0));

  int metaIdx = -1;
  int dataIdx = -1;
  int gcIdx = -1;

  // IOBuffer must outlive multiRead — store here so its address stays stable.
  std::optional<IOBuffer> dataIOBuffer;

  if (readMeta) {
    metaIdx = reads.size();
    reads.push_back(
        context.createGet(chainId, blobId, KvMetaChunk, context.maxMetaChunkSize, nullptr, nullptr, metaReadFlags));
  }

  if (readData) {
    if (!dataBuffer) {
      co_return makeError(StorageClientCode::kInvalidArg, "readCR: kReadData requires a valid dataBuffer");
    }
    dataIdx = reads.size();
    if (dataBuffer.size() > UINT32_MAX) co_return makeError(StorageClientCode::kInvalidArg, "oversized CR read");
    auto readLen = static_cast<uint32_t>(dataBuffer.size());
    dataIOBuffer.emplace(dataBuffer);
    reads.push_back(context.createGet(chainId, blobId, KvDataChunk, readLen, dataBuffer.address(), &*dataIOBuffer));
  }

  if (readGc) {
    gcIdx = reads.size();
    reads.push_back(context.createGet(chainId, blobId, KvGcChunk, kMaxGcChunkSize, nullptr, nullptr));
  }

  co_await context.multiRead({reads.begin(), reads.end()}, false, ioTag ? *ioTag : context.ioTagCache.readCR);

  // Check for non-recoverable errors
  for (auto &read : reads) {
    auto status = read.status();
    if (!status && status.code() != StorageClientCode::kChunkNotFound) {
      co_return makeError(status);
    }
  }

  auto crResult = KvCRReadResult();
  crResult.readMask = readMask;

  // Process MetaChunk result
  if (metaIdx >= 0) {
    auto &metaResult = reads[metaIdx].result;
    if (!metaResult.lengthInfo) {
      crResult.meta = std::nullopt;
    } else {
      CO_RETURN_ON_ERROR(crResult.meta.emplace().deserialize(chainId, blobId, std::move(metaResult)));
    }
  }

  // Process DataChunk result
  if (dataIdx >= 0) {
    auto &dataResult = reads[dataIdx].result;
    if (!dataResult.lengthInfo) {
      crResult.dataResult = std::nullopt;
    } else {
      crResult.dataResult = std::move(dataResult);
    }
  }

  // Process GcChunk result
  if (gcIdx >= 0) {
    auto &gcResult = reads[gcIdx].result;
    if (!gcResult.lengthInfo) {
      crResult.gcInfo = std::nullopt;
    } else {
      CO_RETURN_ON_ERROR(crResult.gcInfo.emplace().deserialize(chainId, blobId, std::move(gcResult)));
    }
  }

  // Sanity checks for inconsistent states
  if (crResult.meta) {
    auto &meta = *crResult.meta;
    if (meta.storageType == StorageType::EC && crResult.dataResult) {
      XLOGF(DFATAL,
            "Inconsistent state: blob key={} chain={} meta indicates EC but DataChunk exists",
            blobKey,
            chainId);
      co_return makeError(StorageClientCode::kServerError, "meta indicates EC but DataChunk exists");
    }
    if (meta.storageType == StorageType::CR && crResult.dataResult && crResult.dataResult->etag != meta.etag) {
      XLOGF(DFATAL,
            "Inconsistent state: blob key={} chain={} CR DataChunk etag={} != MetaChunk etag={}",
            blobKey,
            chainId,
            crResult.dataResult->etag,
            meta.etag);
      co_return makeError(StorageClientCode::kServerError, "CR DataChunk etag mismatch");
    }
    // Meta(EC) + GcChunk coexistence — best-effort diagnostic only, NOT an
    // invariant and NEVER a read failure. A GcChunk sharing the live Meta(EC)'s physical chains (an
    // in-progress write or pending-delete sitting on the committed version's fragments) is a latent
    // cleanup hazard, but the data we just read is the valid live version — failing the read here would
    // only convert a background-cleanup concern into a spurious foreground error (and a same-table
    // groupId collision could even make it a false positive). The real safety net is GC's fragment-
    // delete Meta-reference check. We log provable collisions to surface bugs; disjoint-chain
    // out-of-place transitions (migration) are legitimate and intentionally not flagged.
    if (meta.storageType == StorageType::EC && crResult.gcInfo) {
      auto &gc = *crResult.gcInfo;
      if (auto reason = gc.liveMetaChainCollision(meta); !reason.empty()) {
        XLOGF(DFATAL,
              "Meta(EC)+GcChunk same-chain collision (diagnostic, read still served): blob key={} chain={} {} "
              "(gcEtag={}, implicitEtag={}, implicitStarted={}, pending={}, removing={})",
              blobKey,
              chainId,
              reason,
              gc.gcEtag,
              gc.implicitEtag,
              gc.implicitStarted,
              gc.pendingGroups.size(),
              gc.removingGroups.size());
      }
    }
  }

  // Also applies to inspect(). A truncated probe is checked on the full reread.
  if (config.enable_checksum_on_read && crResult.meta && crResult.meta->storageType == StorageType::CR &&
      crResult.dataResult && *crResult.dataResult->lengthInfo >= crResult.meta->length) {
    CO_RETURN_ON_ERROR(verifyCRChecksum(*crResult.dataResult, dataBuffer, *crResult.meta));
  }
  co_return crResult;
}

// ============================================================================
// readEC — normal EC read path
// Ref: blob readEC() in blob/ECRead.cc
// ============================================================================

CoTryTask<void> KvCacheClient::readEC(KvExecutionContextWrapper &context,
                                      flat::ChainId chainId,
                                      const ChunkId &blobId,
                                      const KvBlobKey &blobKey,
                                      const KvCacheBlobMeta &meta,
                                      net::RDMABuf buffer) {
  const auto &config = context.config;
  auto ecGroupResult = resolveReadEcGroup(chainId, meta);
  CO_RETURN_ON_ERROR(ecGroupResult);
  auto ecGroup = std::move(*ecGroupResult);
  auto &ecChains = ecGroup;

  auto k = ecGroup.group.ecDataFragments;
  auto m = ecGroup.group.ecParityFragments;
  XLOGF_IF(FATAL, ecChains.size() != (size_t)(k + m), "BUG: ecChains.size={} != k+m={}", ecChains.size(), k + m);

  detail::ECBuffer layout(std::move(buffer), meta.length, k, m);
  CO_RETURN_ON_ERROR(layout.validate());
  const auto fragmentLen = static_cast<uint32_t>(layout.fragmentLen);
  auto ecResult = erasure_coding::IsalErasureCodeHelper::getOrCreate(ecGroup.encodingArgs());
  CO_RETURN_ON_ERROR(ecResult);
  auto &ecHelper = *ecResult;

  // Check chain availability and select k+extra fragments to read.
  auto routing = txnClient_->getCurrentRoutingInfo();
  auto selectedResult = selectFragmentsToRead(*routing->raw(),
                                              ecChains,
                                              k,
                                              m,
                                              config.ec_read_extra_fragments,
                                              folly::Random::randBool(config.ec_read_prefer_data_fragments),
                                              context.randomSeed);
  CO_RETURN_ON_ERROR(selectedResult);
  auto &selectedIndices = *selectedResult;

  const auto total = static_cast<uint32_t>(k + m);
  std::vector<ECFragmentState> fragmentStates(total);
  std::vector<uint32_t> matchedIndices;
  uint32_t permanentlyBadCount = 0;
  auto ecChunkId = getKvChunkId(blobId, KvECFragmentChunk);
  IOBuffer user(layout.data);

  for (bool fullScan : {false, true}) {
    if (fullScan) {
      num_read_ec_full_scan.addSample(1, context.ioTagCache.opTagSet);
      routing = txnClient_->getCurrentRoutingInfo();
      selectedIndices.clear();
      for (uint32_t i = 0; i < total; ++i) {
        auto status = fragmentStates[i].status;
        if (status == ECFragmentReadStatus::kSuccess || status == ECFragmentReadStatus::kDefinitiveFailure) continue;
        if (storage::client::blob::chainAvailable(*routing->raw(), ecChains[i])) selectedIndices.push_back(i);
      }
      if (selectedIndices.empty()) break;
    }

    // Allocate only for a padded data tail or when reading parity. Preserve
    // scratch across both rounds so earlier good fragments remain available.
    if (layout.needsScratch(selectedIndices)) {
      Result<Void> prepared = Void{};
      co_await context.onGpu([&] { prepared = layout.prepare(); });
      CO_RETURN_ON_ERROR(prepared);
    }

    IOBuffer scratch(layout.scratch);
    std::vector<ReadIO> reads;
    reads.reserve(selectedIndices.size());
    ReadQuorum quorum(k, ecGroup.group.etag, matchedIndices.size());
    for (auto i : selectedIndices) {
      auto io = i < layout.direct ? &user : &scratch;
      auto data = layout.address(i);
      reads.push_back(context.createGet(ecChains[i], ecChunkId, fragmentLen, data, io));
      reads.back().quorum = &quorum;
    }
    co_await context.batchRead(reads,
                               !fullScan || config.ec_read_full_scan_fail_fast_if_chain_unavailable,
                               fullScan ? context.ioTagCache.readECFullScan : context.ioTagCache.readEC,
                               /*failFastIfBandwidthThrottled=*/true);
    for (size_t j = 0; j < reads.size(); ++j) {
      auto i = selectedIndices[j];
      auto &read = reads[j];
      auto &state = fragmentStates[i];
      state.status = classifyFragmentRead(read, ecGroup.group.etag);
      if (state.status == ECFragmentReadStatus::kSuccess) {
        if (read.resultLen() != fragmentLen) {
          state.status = ECFragmentReadStatus::kTransientError;
          continue;
        }
        matchedIndices.push_back(i);
        state.currentEtag = ecGroup.group.etag;
        state.ioChecksum = read.result.checksum;
      } else if (state.status == ECFragmentReadStatus::kDefinitiveFailure) {
        ++permanentlyBadCount;
        state.currentEtag = read.success() ? read.result.etag : ETag();
      }
    }
    if (matchedIndices.size() >= k) break;
  }

  if (matchedIndices.size() < k) {
    if (permanentlyBadCount > m) {
      num_ec_cannot_reconstruct.addSample(1, context.ioTagCache.opTagSet);
      XLOGF(ERR,
            "EC blob key={} chain={} permanently unrecoverable: {} permanently bad fragments > m={}, cleaning up",
            blobKey,
            chainId,
            permanentlyBadCount,
            m);
      auto cleanupResult = co_await cleanupUnrecoverableBlob(context,
                                                             chainId,
                                                             blobId,
                                                             blobKey,
                                                             meta,
                                                             fragmentStates,
                                                             config.read_side_effect_skip_threshold);
      if (!cleanupResult) {
        XLOGF(WARN,
              "Best-effort cleanupUnrecoverableBlob failed for blob key={} chain={}: {}",
              blobKey,
              chainId,
              cleanupResult.error());
      }
      co_return makeError(StorageClientCode::kECBlobUnrecoverable, "not enough matching EC fragments for recovery");
    } else {
      XLOGF(ERR,
            "EC blob key={} chain={} recovery failed: only {} matching fragments, need {} (transient, may retry)",
            blobKey,
            chainId,
            matchedIndices.size(),
            k);
      co_return makeError(StorageClientCode::kServerError, "not enough matching EC fragments for recovery (transient)");
    }
  }

  std::vector<std::optional<ChecksumInfo>> crcs;
  if (config.enable_checksum_on_read) {
    crcs.reserve(k);
    for (uint32_t i = 0; i < k; ++i) crcs.push_back(fragmentStates[i].ioChecksum);
  }
  auto finish = [&]() -> Result<Void> {
    RETURN_ON_ERROR(decodeFragments(matchedIndices, *ecHelper, layout, crcs));
    if (!crcs.empty()) {
      RETURN_ON_ERROR(
          verifyECDataChecksum(fragmentLen, meta.length, meta.checksum, layout.data, crcs, blobId, chainId));
    }
    return layout.copyTail(false);
  };
  if (layout.data.isCuda() && layout.scratch) {
    Result<Void> result = Void{};
    co_await context.onGpu([&] { result = finish(); });
    CO_RETURN_ON_ERROR(result);
  } else {
    CO_RETURN_ON_ERROR(finish());
  }
  layout.scratch = {};
  if (permanentlyBadCount) {
    co_await maybeReconstructOnRead(context, chainId, blobId, blobKey, meta, layout.data, ecGroup, fragmentStates);
  }
  co_return Void{};
}

// ============================================================================
// maybeReconstructOnRead — gated entry to reconstruct-on-read
// Only called when at least one fragment has a confirmed problem (etag mismatch
// or kChunkNotFound). Transient errors (timeout, server error) are unknown state
// and must NOT trigger reconstruct.
// ============================================================================

CoTask<void> KvCacheClient::maybeReconstructOnRead(KvExecutionContextWrapper &context,
                                                   flat::ChainId crChainId,
                                                   const ChunkId &blobId,
                                                   const KvBlobKey &blobKey,
                                                   const KvCacheBlobMeta &meta,
                                                   net::RDMABuf buffer,
                                                   const ResolvedEcGroup &ecGroup,
                                                   const std::vector<ECFragmentState> &fragmentStates) {
  const auto &config = context.config;
  num_ec_reconstruct_needed.addSample(1, context.ioTagCache.opTagSet);
  if (!folly::Random::randBool(config.enable_reconstruct_on_read)) {
    num_reconstruct_skipped_disabled.addSample(1, context.ioTagCache.opTagSet);
    co_return;
  }

  uint32_t numDefinitiveFailures = 0;
  for (auto &fs : fragmentStates) {
    if (fs.status == ECFragmentReadStatus::kDefinitiveFailure) ++numDefinitiveFailures;
  }
  uint64_t reconstructBytes = (uint64_t)meta.fragmentLength(ecGroup.group.ecDataFragments) * numDefinitiveFailures;
  auto bwLimit = kvConfig_.reconstruct_write_bandwidth_limit();
  if (bwLimit > 0 && reconstructWriteLimiter_.tryConsume(reconstructBytes,
                                                         bwLimit,
                                                         kvConfig_.reconstruct_write_bandwidth_burst_seconds()) ==
                         TokenBucketRateLimiter::Outcome::kExhausted) {
    num_reconstruct_skipped_bandwidth.addSample(1, context.ioTagCache.opTagSet);
    co_return;
  }
  if (!context.shouldAttemptSideEffect(config.read_side_effect_skip_threshold)) {
    num_reconstruct_skipped_deadline.addSample(1, context.ioTagCache.opTagSet);
    co_return;
  }

  num_ec_reconstruct.addSample(1, context.ioTagCache.opTagSet);
  num_ec_reconstruct_bytes.addSample(reconstructBytes, context.ioTagCache.opTagSet);
  auto reconstructResult =
      co_await reconstructOnRead(context, crChainId, blobId, blobKey, meta, buffer, ecGroup, fragmentStates);
  if (!reconstructResult) {
    XLOGF(WARN,
          "Best-effort reconstructOnRead failed for blob key={} chain={}: {}",
          blobKey,
          crChainId,
          reconstructResult.error());
  }
}

// ============================================================================
// cleanupUnrecoverableBlob — best-effort cleanup of permanently unrecoverable EC blob
// ============================================================================

CoTryTask<void> KvCacheClient::cleanupUnrecoverableBlob(KvExecutionContextWrapper &context,
                                                        flat::ChainId crChainId,
                                                        const ChunkId &blobId,
                                                        const KvBlobKey &blobKey,
                                                        const KvCacheBlobMeta &meta,
                                                        const std::vector<ECFragmentState> &fragmentStates,
                                                        Duration sideEffectSkipThreshold) {
  XLOGF_IF(FATAL, !isKvBlobId(blobId), "BUG: not a kv blob id");

  // Step 1: Atomic operation — delete MetaChunk (CAS) + create-or-update GcChunk (cleanable).
  // forCleanup records the blob's actual EC location: implicit → implicit slot (mapping chains);
  // per-blob → removingGroups (the group's own chain table). Using create(meta.etag,true)
  // unconditionally would point GC at the mapping chains and leak a per-blob blob's fragments.
  //
  // Under the relaxed coexistence invariant a no-active-writer residual GcChunk (leftover
  // removingGroups / implicit slot from a prior overwrite) may coexist with this live Meta(EC), so a
  // blind FailIfExists create would fail and abort the whole cleanup. Read the GcChunk first and merge
  // its residual, then CAS-update if one exists else FailIfExists-create. Mirrors removeForceImpl's EC path.
  std::optional<KvCacheGcInfo> existingGc;
  {
    auto crResult =
        co_await readCR(context, crChainId, blobId, blobKey, kReadGc, {}, ReadFlags{}, &context.ioTagCache.cleanupBlob);
    CO_RETURN_ON_ERROR(crResult);
    existingGc = std::move(crResult->gcInfo);
  }

  auto gcInfo = KvCacheGcInfo::forCleanup(meta, existingGc);
  {
    std::vector<UpdateOp> updates;
    updates.reserve(2);

    // Delete MetaChunk with CAS (expectedTag = meta.etag)
    updates.push_back(context.createRemoveUpdate(crChainId, blobId, KvMetaChunk, meta.etag));

    // GcChunk: CAS-update if one already exists (relaxed coexistence), else FailIfExists create.
    auto gcOp = context.createInlineWrite(crChainId,
                                          blobId,
                                          KvGcChunk,
                                          gcInfo,
                                          existingGc ? UpdateFlags{} : UpdateFlags::FailIfExists,
                                          existingGc ? existingGc->gcEtag : ETag(),
                                          gcInfo.gcEtag);
    CO_RETURN_ON_ERROR(gcOp);
    updates.push_back(std::move(*gcOp));

    co_await context.multiUpdate({updates.begin(), updates.end()}, false, context.ioTagCache.cleanupBlob);

    // Check results — any failure means concurrent activity, abort cleanup
    for (auto &update : updates) {
      auto status = update.status();
      if (!status) {
        XLOGF(WARN,
              "cleanupUnrecoverableBlob key={} chain={} atomic step failed: {}, aborting cleanup",
              blobKey,
              crChainId,
              status);
        co_return makeError(status);
      }
    }
  }

  XLOGF(INFO,
        "cleanupUnrecoverableBlob key={} chain={}: MetaChunk deleted, GcChunk created, cleaning up EC fragments",
        blobKey,
        crChainId);

  // Side-effect threshold: atomic step done, fragment cleanup can be deferred to background GC.
  if (!context.shouldAttemptSideEffect(sideEffectSkipThreshold)) {
    num_cleanup_skipped_deadline.addSample(1, context.ioTagCache.opTagSet);
    co_return Void{};
  }

  // Step 2-3: Best-effort cleanup of EC fragments (implicit and/or explicit groups) + GcChunk removal.
  // cleanupGcChunk resolves each group's chains correctly (mapping for implicit, the group's own chain
  // table for explicit), so it works for both implicit and per-blob blobs. On failure the GcChunk is
  // kept for the next GC scan.
  auto cleaned = co_await cleanupGcChunk(context, crChainId, blobId, gcInfo);
  if (!cleaned || !*cleaned) {
    XLOGF(WARN,
          "cleanupUnrecoverableBlob key={} chain={}: cleanup incomplete, keeping GcChunk for later GC",
          blobKey,
          crChainId);
  }

  co_return Void{};
}

}  // namespace hf3fs::kvcache
