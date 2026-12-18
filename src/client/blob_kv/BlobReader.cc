#include "client/blob_kv/BlobReader.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <folly/ScopeGuard.h>
#include <utility>
#include <vector>

#include "client/blob_kv/BlobKVClient.h"
#include "client/blob_kv/CandidateMaintenance.h"
#include "client/blob_kv/Deadline.h"
#include "client/blob_kv/Metrics.h"
#include "client/blob_kv/ReadPlanner.h"
#include "common/utils/Crc32c.h"

static_assert(hf3fs::blob_kv::kDefaultBlobReaderRefreshInterval < hf3fs::blob_kv::kDefaultBlobReaderReadGrace);
static_assert(hf3fs::blob_kv::kDefaultBlobReaderReadGrace <
              std::chrono::nanoseconds(hf3fs::blob_kv::maintenance::kCandidateReclaimGrace.count()));

namespace hf3fs::blob_kv {

namespace {

uint64_t nsToTimeoutUs(int64_t ns) { return static_cast<uint64_t>(std::max<int64_t>(1, (ns + 999) / 1000)); }

template <typename T>
bool hasOverlappingIntervals(std::vector<std::pair<T, T>> *intervals) {
  if (intervals->size() <= 1) {
    return false;
  }
  std::sort(intervals->begin(), intervals->end());
  for (size_t i = 1; i < intervals->size(); ++i) {
    if ((*intervals)[i - 1].second > (*intervals)[i].first) {
      return true;
    }
  }
  return false;
}

CoTryTask<std::optional<GetRsp>> getSingleMeta(Client &client,
                                               Uuid tableId,
                                               std::string_view blobKey,
                                               std::optional<uint64_t> timeoutUs,
                                               const TableConfig &tableConfig) {
  const GetReq metaReq{.key = std::string(blobKey)};
  auto batch = co_await client.batchGet(tableId, {&metaReq, 1}, /*metaOnly=*/true, timeoutUs, tableConfig);
  co_return std::move(batch.front());
}

}  // namespace

struct BlobReader::Impl {
  SteadyClock::time_point now() const { return clock_ ? clock_() : SteadyClock::now(); }

  bool isGraceExpired(SteadyClock::time_point currentTime) const {
    return currentTime >= lastVerifiedAt_ + kDefaultBlobReaderReadGrace;
  }

  bool isCompactionRelocation(const GetRsp &probedRsp) const {
    return !probedRsp.meta.tombstone && !probedRsp.meta.locations.empty() && !snapshot_.meta.locations.empty() &&
           probedRsp.meta.createTimestampUs == snapshot_.meta.createTimestampUs &&
           probedRsp.logicalSize == snapshot_.logicalSize && probedRsp.meta.crc32 == snapshot_.meta.crc32 &&
           probedRsp.meta.tags == snapshot_.meta.tags;
  }

  CoTryTask<std::optional<GetRsp>> lookupCurrentMeta(Deadline deadline) const {
    const GetReq metaReq{.key = blobKey_};
    GetResults results(1, std::optional<GetRsp>(std::nullopt));
    CO_RETURN_ON_ERROR(co_await client_.lookupKeyRecords(tableId_,
                                                         {&metaReq, 1},
                                                         ReadPayloadMode::kMetadataOnly,
                                                         tableConfig_,
                                                         /*maxLogicalBytes=*/0,
                                                         results,
                                                         deadline));
    co_return std::move(results.front());
  }

  CoTryTask<void> refreshSnapshotIfDue(uint64_t resolvedTimeoutUs) {
    const auto probeStart = now();
    if (stale_ || probeStart - lastVerifiedAt_ < kDefaultBlobReaderRefreshInterval) {
      co_return Void{};
    }
    auto probed = co_await getSingleMeta(client_, tableId_, blobKey_, resolvedTimeoutUs, tableConfig_);
    if (probed.hasError()) {
      if (isGraceExpired(now())) {
        co_return makeError(std::move(probed.error()));
      }
      co_return Void{};
    }
    if (!probed->has_value()) {
      stale_ = true;
      co_return Void{};
    }
    auto &probedRsp = **probed;
    if (probedRsp.etag == snapshot_.etag) {
      lastVerifiedAt_ = probeStart;
    } else if (isCompactionRelocation(probedRsp)) {
      snapshot_.meta.locations = std::move(probedRsp.meta.locations);
      snapshot_.meta.chunkChainTableId = probedRsp.meta.chunkChainTableId;
      snapshot_.meta.chunkChainTableVersion = probedRsp.meta.chunkChainTableVersion;
      snapshot_.etag = std::move(probedRsp.etag);
      lastVerifiedAt_ = probeStart;
    } else {
      stale_ = true;
    }
    co_return Void{};
  }

  Result<Deadline> computeHddDeadline(const Deadline &callDeadline) const {
    const auto currentTime = now();
    if (isGraceExpired(currentTime)) {
      return makeError(StorageClientCode::kStaleVersion, "blob version is stale and read grace period has expired");
    }
    const auto remainingCall = callDeadline.remaining();
    if (remainingCall.has_value() && remainingCall->count() == 0) {
      return makeError(deadlineExceeded("HDD slice read"));
    }
    const auto graceRemainingNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                      (lastVerifiedAt_ + kDefaultBlobReaderReadGrace) - currentTime)
                                      .count();
    const uint64_t graceRemainingUs = nsToTimeoutUs(graceRemainingNs);
    if (!remainingCall.has_value()) {
      return Deadline::fromTimeout(graceRemainingUs);
    }
    return Deadline::fromTimeout(std::min(nsToTimeoutUs(remainingCall->count()), graceRemainingUs));
  }

  /// Read `ranges` from HDD and return the combined CRC32C of all requests in step/request order.
  CoTryTask<uint32_t> readRangesFromHdd(std::span<const BlobReadRange> ranges,
                                        Deadline hddDeadline,
                                        const monitor::TagSet &readTag) {
    const uint64_t maxStepBytes = client_.config_.max_batch_get_bytes();
    if (maxStepBytes == 0) {
      co_return makeError(StatusCode::kInvalidArg, "max_batch_get_bytes must be positive");
    }
    const uint32_t maxStepCount = std::max<uint32_t>(1, client_.config_.max_batch_get_count());
    if (client_.testBeforeGetHddRead_) [[unlikely]] {
      client_.testBeforeGetHddRead_();
    }

    uint32_t runningCrc = 0;
    size_t rangeIdx = 0;
    uint64_t rangePos = 0;
    auto skipFinishedRanges = [&] {
      while (rangeIdx < ranges.size() && rangePos >= ranges[rangeIdx].size) {
        ++rangeIdx;
        rangePos = 0;
      }
    };

    skipFinishedRanges();
    while (rangeIdx < ranges.size()) {
      ReadBatchRuntime batch;
      uint64_t stepBytes = 0;
      while (rangeIdx < ranges.size() && stepBytes < maxStepBytes && batch.requests.size() < maxStepCount) {
        const auto &range = ranges[rangeIdx];
        const uint64_t remainingInRange = range.size - rangePos;
        const uint64_t sliceLen = std::min(remainingInRange, maxStepBytes - stepBytes);
        const size_t reqIndex = batch.requests.size();
        batch.requests.emplace_back();
        auto &req = batch.requests.back();
        req.logicalSize = sliceLen;
        req.attachOutput(std::span<uint8_t>(range.dst + rangePos, sliceLen));
        appendReadParts(tableId_, /*requestIndex=*/reqIndex, snapshot_.meta, range.offset + rangePos, sliceLen, &batch);
        stepBytes += sliceLen;
        rangePos += sliceLen;
        skipFinishedRanges();
      }

      GetResults stepResults(batch.requests.size(), std::optional<GetRsp>(std::nullopt));
      co_await client_.readPhysicalParts(tableId_, batch, stepResults, hddDeadline);

      std::optional<Status> firstError;
      std::optional<Status> chunkNotFoundError;
      for (auto &res : stepResults) {
        if (res.hasError()) {
          if (res.error().code() == StorageClientCode::kChunkNotFound) {
            if (!chunkNotFoundError.has_value()) {
              chunkNotFoundError = std::move(res.error());
            }
          } else if (!firstError.has_value()) {
            firstError = std::move(res.error());
          }
        }
      }

      if (chunkNotFoundError.has_value()) {
        auto err = std::move(*chunkNotFoundError);
        if (auto reread = co_await lookupCurrentMeta(hddDeadline); reread.hasValue()) {
          // Inside `kDefaultBlobReaderReadGrace < kCandidateReclaimGrace`, Compaction cannot have reclaimed a
          // still-referenced old chunk yet, so any missing chunk paired with a changed ETag is a superseded or
          // deleted version.
          const bool tombstoneOrMissing = !reread->has_value();
          const bool etagChanged = !tombstoneOrMissing && (**reread).etag != snapshot_.etag;
          if (tombstoneOrMissing || etagChanged) {
            get_reread.addSample(
                /*val=*/1,
                readTag.newTagSet(monitor::TagKey::kIo, tombstoneOrMissing ? "tombstone" : "changed"));
            stale_ = true;
            err = Status(StorageClientCode::kStaleVersion, "blob version changed during read");
          } else {
            get_reread.addSample(/*val=*/1, readTag.newTagSet(monitor::TagKey::kIo, "unchanged"));
            err = Status(StatusCode::kDataCorruption, "BlobKV KeyRecord references a missing Blob");
          }
        }
        co_return makeError(std::move(err));
      }
      if (firstError.has_value()) {
        co_return makeError(std::move(*firstError));
      }
      for (const auto &req : batch.requests) {
        runningCrc = crc32c::combine(runningCrc, req.computeCombinedCrc32c(), req.logicalSize);
      }
    }

    co_return runningCrc;
  }

  Status recordFailedRead(const monitor::TagSet &readTag, Status status) const {
    num_failed_blobs.addSample(
        /*val=*/1,
        readTag.newTagSet(monitor::TagKey::kStatusCode, StatusCode::toString(status.code())));
    return status;
  }

  CoTryTask<uint32_t> fetchRangesPayload(std::span<const BlobReadRange> ranges,
                                         std::optional<uint64_t> timeoutUs,
                                         const monitor::TagSet &readTag) {
    if (snapshot_.meta.isInlineValue()) {
      assert(snapshot_.data.size() == snapshot_.logicalSize);
      for (const auto &range : ranges) {
        if (range.size != 0) {
          std::memcpy(range.dst, snapshot_.data.data() + range.offset, range.size);
        }
      }
      co_return 0;
    }

    const uint64_t resolvedTimeoutUs = client_.config_.resolveTimeout(timeoutUs);
    const auto callDeadline = Deadline::fromTimeout(resolvedTimeoutUs);
    CO_RETURN_ON_ERROR(co_await refreshSnapshotIfDue(resolvedTimeoutUs));
    auto hddDeadline = computeHddDeadline(callDeadline);
    CO_RETURN_ON_ERROR(hddDeadline);
    co_return co_await readRangesFromHdd(ranges, *hddDeadline, readTag);
  }

  CoTryTask<uint64_t> readNextImpl(std::span<uint8_t> dst, std::optional<uint64_t> timeoutUs) {
    if (inFlight_.exchange(true, std::memory_order_acq_rel)) {
      co_return makeError(StatusCode::kInvalidArg, "BlobReader does not support concurrent reads");
    }
    SCOPE_EXIT { inFlight_.store(false, std::memory_order_release); };

    if (cursor_ >= snapshot_.logicalSize || dst.empty()) {
      co_return 0;
    }
    const uint64_t toRead = std::min<uint64_t>(dst.size(), snapshot_.logicalSize - cursor_);

    const auto readTag = tableMetricTag(tableId_, "blob_read");
    monitor::ScopedLatencyWriter latTotal(overall_latency, readTag);
    num_ops.addSample(/*val=*/1, readTag);
    num_blobs.addSample(/*val=*/1, readTag);

    const BlobReadRange range{.offset = cursor_, .dst = dst.data(), .size = toRead};
    auto sliceCrc = co_await fetchRangesPayload({&range, 1}, timeoutUs, readTag);
    if (sliceCrc.hasError()) {
      co_return makeError(recordFailedRead(readTag, std::move(sliceCrc.error())));
    }

    const uint64_t nextCursor = cursor_ + toRead;
    if (!snapshot_.meta.isInlineValue()) {
      const uint32_t nextCrc32c = crc32c::combine(runningCrc32c_, *sliceCrc, toRead);
      if (nextCursor == snapshot_.logicalSize && client_.config_.verify_read_crc() &&
          nextCrc32c != snapshot_.meta.crc32) {
        co_return makeError(
            recordFailedRead(readTag,
                             Status(StatusCode::kDataCorruption,
                                    fmt::format("BlobKV CRC32C mismatch: actual={:08x}, expected={:08x}",
                                                nextCrc32c,
                                                snapshot_.meta.crc32))));
      }
      runningCrc32c_ = nextCrc32c;
    }

    cursor_ = nextCursor;
    data_bytes.addSample(toRead, readTag);
    co_return toRead;
  }

  CoTryTask<Void> readRangesImpl(std::span<const BlobReadRange> ranges, std::optional<uint64_t> timeoutUs) {
    if (inFlight_.exchange(true, std::memory_order_acq_rel)) {
      co_return makeError(StatusCode::kInvalidArg, "BlobReader does not support concurrent reads");
    }
    SCOPE_EXIT { inFlight_.store(false, std::memory_order_release); };

    std::vector<std::pair<uint64_t, uint64_t>> sourceSpans;
    std::vector<std::pair<uintptr_t, uintptr_t>> outputSpans;
    sourceSpans.reserve(ranges.size());
    outputSpans.reserve(ranges.size());

    uint64_t totalBytes = 0;
    for (const auto &range : ranges) {
      if (range.offset > snapshot_.logicalSize || range.size > snapshot_.logicalSize - range.offset) {
        co_return makeError(StatusCode::kInvalidArg,
                            fmt::format("readRanges range offset={} length={} exceeds blob size {}",
                                        range.offset,
                                        range.size,
                                        snapshot_.logicalSize));
      }
      if (range.dst == nullptr && range.size != 0) {
        co_return makeError(StatusCode::kInvalidArg, "readRanges non-empty destination buffer has null data");
      }
      totalBytes += range.size;
      if (range.size != 0) {
        sourceSpans.emplace_back(range.offset, range.offset + range.size);
        const auto begin = reinterpret_cast<uintptr_t>(range.dst);
        outputSpans.emplace_back(begin, begin + range.size);
      }
    }
    if (hasOverlappingIntervals(&sourceSpans)) {
      co_return makeError(StatusCode::kInvalidArg, "readRanges source ranges must not overlap");
    }
    if (hasOverlappingIntervals(&outputSpans)) {
      co_return makeError(StatusCode::kInvalidArg, "readRanges destination buffers must not overlap");
    }

    if (totalBytes == 0) {
      co_return Void{};
    }

    const auto readTag = tableMetricTag(tableId_, "blob_read");
    monitor::ScopedLatencyWriter latTotal(overall_latency, readTag);
    num_ops.addSample(/*val=*/1, readTag);
    num_blobs.addSample(/*val=*/1, readTag);

    auto res = co_await fetchRangesPayload(ranges, timeoutUs, readTag);
    if (res.hasError()) {
      co_return makeError(recordFailedRead(readTag, std::move(res.error())));
    }

    data_bytes.addSample(totalBytes, readTag);
    co_return Void{};
  }

  Client &client_;
  const Uuid tableId_;
  const TableConfig tableConfig_;
  const std::string blobKey_;
  GetRsp snapshot_;
  SteadyClock::time_point lastVerifiedAt_{};
  bool stale_ = false;
  std::function<SteadyClock::time_point()> clock_;
  uint64_t cursor_ = 0;
  uint32_t runningCrc32c_ = 0;
  std::atomic<bool> inFlight_{false};
};

BlobReader::BlobReader(std::unique_ptr<Impl> impl)
    : impl_(std::move(impl)) {}

BlobReader::~BlobReader() = default;
BlobReader::BlobReader(BlobReader &&) noexcept = default;
BlobReader &BlobReader::operator=(BlobReader &&) noexcept = default;

uint64_t BlobReader::size() const noexcept { return impl_->snapshot_.logicalSize; }
uint64_t BlobReader::remaining() const noexcept { return impl_->snapshot_.logicalSize - impl_->cursor_; }
uint32_t BlobReader::crc32c() const noexcept { return impl_->snapshot_.meta.crc32; }
const std::map<std::string, std::string> &BlobReader::tags() const noexcept { return impl_->snapshot_.meta.tags; }

CoTryTask<uint64_t> BlobReader::readNext(std::span<uint8_t> dst, std::optional<uint64_t> timeoutUs) {
  return impl_->readNextImpl(dst, timeoutUs);
}

CoTryTask<Void> BlobReader::readRanges(std::span<const BlobReadRange> ranges, std::optional<uint64_t> timeoutUs) {
  return impl_->readRangesImpl(ranges, timeoutUs);
}

void BlobReader::TEST_setClock(std::function<SteadyClock::time_point()> clock) {
  impl_->clock_ = std::move(clock);
  impl_->lastVerifiedAt_ = impl_->now();
}

CoTryTask<std::optional<BlobReader>> Client::openBlob(Uuid table,
                                                      std::string_view key,
                                                      std::optional<uint64_t> timeout_us,
                                                      const TableConfig &tableConfig) {
  const auto probeStart = SteadyClock::now();
  const GetReq req{.key = std::string(key)};
  auto prepared = co_await prepareBatchGetImpl(table, {&req, 1}, ReadPayloadMode::kInlineOnly, timeout_us, tableConfig);
  auto results = tryCompleteBatchGetLocally(&prepared);
  assert(results.has_value());
  CO_RETURN_ON_ERROR(results->front());
  if (!results->front()->has_value()) {
    co_return std::nullopt;
  }
  std::unique_ptr<BlobReader::Impl> readerImpl(new BlobReader::Impl{
      .client_ = *this,
      .tableId_ = table,
      .tableConfig_ = tableConfig,
      .blobKey_ = std::string(key),
      .snapshot_ = std::move(**results->front()),
      .lastVerifiedAt_ = probeStart,
  });
  co_return BlobReader(std::move(readerImpl));
}

}  // namespace hf3fs::blob_kv
