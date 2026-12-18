#pragma once

#include <folly/experimental/coro/Baton.h>
#include <folly/small_vector.h>
#include <utility>

#include "chunk_engine/src/cxx.rs.h"
#include "common/net/ib/IBSocket.h"
#include "common/serde/CallContext.h"
#include "common/utils/Duration.h"
#include "fbs/storage/Common.h"
#include "storage/store/ChunkHolder.h"

namespace hf3fs::storage {

class BatchReadJob;
class StorageTarget;
struct HotChunkCacheEntry;

class AioReadJob {
 public:
  AioReadJob(const ReadIO &readIO, IOResult &result, BatchReadJob &batch);

  auto &readIO() { return readIO_; }
  auto &result() { return result_; }
  auto &batch() { return batch_; }
  auto &state() { return state_; }

  // Each segment owns one SQE/CQE. The parent and its ChunkHolder remain alive
  // until every segment completes, including when another segment fails.
  struct ReadSegment {
    AioReadJob *job = nullptr;
    int fd = -1;
    uint64_t offset = 0;
    uint32_t bufferOffset = 0;
    uint32_t length = 0;
    uint32_t requiredLength = 0;
    struct iovec iovec {};
  };

  void updateReadLength();
  // Called after the final read range and buffer are known (including cache expansion).
  Result<Void> prepareReadSegments();
  // The requested bytes, valid after the read completes and before cache entries are released.
  std::string_view buffer() const;
  net::RDMABuf rdmaBuffer(uint32_t length) const;

  void setResult(Result<uint32_t> lengthInfo);
  void setInlineResult(std::string_view inlineData);
  void setCachedResult();

  // Expand the aligned read range to cover the whole chunk (for hot chunk cache population):
  // the AioReadWorker then reads the full chunk into the local buffer in one shot, while the
  // client-visible data range is unchanged. Must be called after `updateReadLength` and
  // before buffer allocation. `setResult` verifies the full content against the whole-chunk
  // checksum instead of the per-fragment checksums.
  void expandForCachePopulate();

  // valid after `updateReadLength`
  uint32_t alignedOffset() const { return readIO_.offset - state_.headLength; }
  // valid after `updateReadLength`
  uint32_t alignedLength() const { return state_.headLength + state_.dataLength + state_.tailLength; }

  auto startTime() const { return startTime_; }
  void resetStartTime() { startTime_ = RelativeTime::now(); }

  // The returned view borrows the inline data held by this job.
  std::optional<std::string_view> inlineData() const {
    if (auto chunk = state_.chunkHolder.chunk()) {
      auto inlineData = chunk->raw_inline_data();
      if (!inlineData.empty()) {
        return std::string_view{(const char *)inlineData.data(), inlineData.size()};
      }
    }
    return std::nullopt;
  }

  bool hasFragmentChecksums() const {
    if (auto chunk = state_.chunkHolder.chunk()) {
      return !chunk->raw_fragment_checksums().empty();
    }
    return false;
  }

 private:
  std::string_view alignedBuffer() const;
  void checkFragmentChecksums(Result<uint32_t> &lengthInfo, bool verifyAllFragments, std::string_view buf);
  void reportChecksumMismatch(std::string_view scope,
                              const ChecksumInfo &expectedChecksum,
                              const ChecksumInfo &actualChecksum) noexcept;
  void reportChecksumMismatch(std::string_view scope, uint32_t expectedChecksum, uint32_t actualChecksum) noexcept;

  const ReadIO &readIO_;
  IOResult &result_;
  BatchReadJob &batch_;
  struct State {
    net::RDMABuf localbuf{};
    StorageTarget *storageTarget = nullptr;
    ChunkHolder chunkHolder{};
    // set when the read hits the hot chunk cache; the shared_ptr keeps the cached data alive
    // even if the entry is evicted from the cache while this job is in flight.
    std::shared_ptr<const HotChunkCacheEntry> cacheEntry{};
    folly::small_vector<ReadSegment, 1> readSegments{};
    size_t finishedReadSegments = 0;
    Result<Void> readResult{Void{}};
    SERDE_STRUCT_FIELD(headLength, uint32_t{});
    SERDE_STRUCT_FIELD(dataLength, uint32_t{});
    SERDE_STRUCT_FIELD(tailLength, uint32_t{});
    SERDE_STRUCT_FIELD(useBufferIO, false);
    SERDE_STRUCT_FIELD(chunkLen, uint32_t{});
    SERDE_STRUCT_FIELD(chunkChecksum, ChecksumInfo{});
    SERDE_STRUCT_FIELD(cachePopulate, false);
    SERDE_STRUCT_FIELD(preparedResult, Result<Void>{Void{}});
  } state_;
  static_assert(serde::Serializable<State>);
  // A single read may span many corrupt fragments. One structured incident is
  // enough to identify the affected read and avoids an event burst.
  bool checksumMismatchReported_ = false;
  RelativeTime startTime_{};
};

class BatchReadJob {
 public:
  BatchReadJob(std::span<const ReadIO> readIOs, std::span<IOResult> results, ChecksumType checksumType);
  BatchReadJob(const ReadIO &readIO, StorageTarget *target, IOResult &result, ChecksumType checksumType)
      : BatchReadJob(std::span(&readIO, 1), std::span(&result, 1), checksumType) {
    jobs_.back().state().storageTarget = target;
  }
  CoTask<void> complete() { co_await baton_; }
  size_t size() const { return jobs_.size(); }
  void copyToAllocatedBuffers();
  size_t addBufferToBatch(serde::CallContext::RDMATransmission &batch);
  // Call after completion and once all response buffers and RDMA sources are prepared.
  void releaseCacheEntries();
  void finish(AioReadJob *job);
  auto checksumType() const { return checksumType_; }
  bool recalculateChecksum() const { return recalculateChecksum_; }
  void setRecalculateChecksum(bool value = true) { recalculateChecksum_ = value; }
  bool verifyAllFragments() const { return verifyAllFragments_; }
  void setVerifyAllFragments(bool value = true) { verifyAllFragments_ = value; }
  bool checkFragmentChecksums() const { return checkFragmentChecksums_; }
  void setCheckFragmentChecksums(bool value = true) { checkFragmentChecksums_ = value; }
  auto &front() { return jobs_.front(); }
  auto &front() const { return jobs_.front(); }
  auto startTime() const { return startTime_.load(); }
  void resetStartTime() { startTime_ = RelativeTime::now(); }

 private:
  friend class AioReadJobIterator;
  std::vector<AioReadJob> jobs_;
  folly::coro::Baton baton_;
  std::atomic<uint64_t> finishedCount_{};
  std::atomic<RelativeTime> startTime_ = RelativeTime::now();
  const ChecksumType checksumType_;
  bool recalculateChecksum_ = false;
  bool verifyAllFragments_ = false;
  bool checkFragmentChecksums_ = true;
};

class AioReadJobIterator {
 public:
  enum class Filter { All, Uncached };

  AioReadJobIterator() = default;
  AioReadJobIterator(BatchReadJob *batch)
      : batch_(batch),
        end_(batch->jobs_.size()) {}
  AioReadJobIterator(BatchReadJob *batch, uint32_t start, uint32_t size, Filter filter = Filter::All)
      : batch_(batch),
        begin_(start),
        end_(std::min((uint32_t)batch->jobs_.size(), start + size)),
        filter_(filter) {
    skipCachedJobs();
  }

  operator bool() const { return begin_ < end_; }
  bool isNull() const { return batch_ == nullptr; }
  AioReadJob &operator*() { return batch_->jobs_[begin_]; }
  AioReadJob *operator->() { return &batch_->jobs_[begin_]; }
  AioReadJob *operator++(int) {
    auto *job = &batch_->jobs_[begin_++];
    skipCachedJobs();
    return job;
  }

  auto startTime() const { return startTime_; }
  auto resetStartTime() { startTime_ = RelativeTime::now(); }

 private:
  void skipCachedJobs() {
    if (filter_ == Filter::Uncached) {
      while (begin_ < end_ && batch_->jobs_[begin_].state().cacheEntry) {
        ++begin_;
      }
    }
  }

  BatchReadJob *batch_ = nullptr;
  uint32_t begin_ = 0;
  uint32_t end_ = 0;
  Filter filter_ = Filter::All;
  RelativeTime startTime_ = RelativeTime::now();
};

}  // namespace hf3fs::storage
