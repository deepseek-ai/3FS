#include "client/blob_kv/BlobWriter.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <folly/ScopeGuard.h>
#include <folly/logging/xlog.h>
#include <utility>
#include <vector>

#include "client/blob_kv/BlobKVClient.h"
#include "client/blob_kv/BlobKVTypes.h"
#include "client/blob_kv/BufferRounds.h"
#include "client/blob_kv/ChunkStore.h"
#include "client/blob_kv/Deadline.h"
#include "client/blob_kv/KeyStore.h"
#include "client/blob_kv/LWW.h"
#include "client/blob_kv/Metrics.h"
#include "client/blob_kv/PackEngine.h"
#include "common/serde/Serde.h"
#include "common/utils/Crc32c.h"
#include "common/utils/StatusCode.h"

namespace hf3fs::blob_kv {

namespace {

CoTryTask<ETag> writePendingRecord(KeyStore &keyStore,
                                   Uuid tableId,
                                   Uuid pendingGroupId,
                                   const PendingRecord &record,
                                   const std::optional<ETag> &expectedTag,
                                   const flat::UserInfo &userInfo,
                                   Deadline deadline) {
  std::string serialized = serde::serialize(record);
  KeyStore::WriteOp op{
      .chunkId = makePendingChunkId(tableId, pendingGroupId),
      .data = std::span<const uint8_t>(reinterpret_cast<const uint8_t *>(serialized.data()), serialized.size()),
      .expectedTag = expectedTag.value_or(ETag{}),
      .failIfExists = !expectedTag.has_value(),
  };
  auto res = co_await keyStore.batchWrite(tableId, {&op, 1}, userInfo, deadline);
  Status status = res ? std::move(op.result) : std::move(res.error());
  if (!status.isOK()) {
    co_return makeError(std::move(status));
  }
  if (op.resultEtag.empty()) {
    co_return makeError(StatusCode::kDataCorruption, "Allocation write returned no ETag");
  }
  co_return std::move(op.resultEtag);
}

}  // namespace

struct BlobWriter::Impl {
  enum class State : uint8_t { kOpen, kCommitted, kAborted, kFailed };

  ~Impl() {
    if (state_ == State::kOpen && allocEtag_.has_value()) {
      XLOGF(WARN,
            "BlobWriter destroyed without commit() or abort(): table={} chunks={} "
            "(unclosed Allocation will be settled by maintenance)",
            tableId_,
            group_.chunks.size());
    }
  }

  SteadyClock::time_point now() const { return clock_ ? clock_() : SteadyClock::now(); }

  /// Shared end-to-end deadline: caps the per-call deadline (`callEnd`) by `firstFlushAt_ + kBlobWriterMaxUploadWindow`
  /// once the first HDD flush starts.
  Result<Deadline> computeUploadDeadline(SteadyClock::time_point callEnd) const {
    auto effectiveEnd = callEnd;
    const auto currentTime = now();
    if (firstFlushAt_.has_value()) {
      const auto windowEnd = *firstFlushAt_ + kBlobWriterMaxUploadWindow;
      if (currentTime >= windowEnd) {
        const auto elapsedS = std::chrono::duration_cast<std::chrono::seconds>(currentTime - *firstFlushAt_).count();
        const auto limitS = std::chrono::duration_cast<std::chrono::seconds>(kBlobWriterMaxUploadWindow).count();
        const auto nowUtc = UtcTime::now();
        const auto startUtc = allocTimestampUs_ != 0 ? UtcTime::fromMicroseconds(allocTimestampUs_) : nowUtc;
        return makeError(
            StorageClientCode::kTimeout,
            fmt::format("BlobWriter exceeded {}s upload window (elapsed={}s, startTime={}, currentTime={})",
                        limitS,
                        elapsedS,
                        startUtc.YmdHMS(),
                        nowUtc.YmdHMS()));
      }
      effectiveEnd = std::min(effectiveEnd, windowEnd);
    }
    if (currentTime >= effectiveEnd) {
      return makeError(StorageClientCode::kTimeout, "BlobWriter call timeout exceeded");
    }
    const auto remainingUs = std::chrono::duration_cast<std::chrono::microseconds>(effectiveEnd - currentTime).count();
    return Deadline::fromTimeout(static_cast<uint64_t>(std::max<int64_t>(1, remainingUs)));
  }

  /// Create the single SSD Allocation covering all planned chunks before the first HDD flush.
  CoTryTask<void> ensureAllocationCreated(const flat::UserInfo &userInfo, Deadline deadline) {
    if (allocEtag_.has_value()) {
      co_return Void{};
    }
    allocTimestampUs_ = UtcTime(UtcClock::now()).toMicroseconds();
    const PendingRecord record = group_.buildPendingRecord(allocTimestampUs_,
                                                           client_.tableConfig_.chunk_chain_table_id(),
                                                           client_.tableConfig_.chunk_chain_table_version());
    monitor::ScopedLatencyWriter lat(step_latency, tagCache().stepTag(BlobKvStepType::kPending));
    auto etag = co_await writePendingRecord(*client_.keyStore_,
                                            tableId_,
                                            group_.pendingGroupId,
                                            record,
                                            std::nullopt,
                                            userInfo,
                                            deadline);
    if (etag.hasError()) {
      StatusCodeCounts failures;
      failures.add(etag.error().code());
      failures.record(pending_write_failed);
      co_return makeError(std::move(etag.error()));
    }
    allocEtag_ = std::move(*etag);
    co_return Void{};
  }

  /// Close the SSD Allocation via CAS; if `publication` is `kUncertain`, clears `allocEtag_` and leaves the
  /// Allocation unclosed for maintenance to settle by reference.
  CoTryTask<void> closeAllocation(Publication publication, const flat::UserInfo &userInfo, Deadline deadline) {
    if (!allocEtag_.has_value()) {
      co_return Void{};
    }
    const auto outcome = group_.buildOutcome({&publication, 1}, client_.config_.allocation_entry_lengths_max_entries());
    if (!outcome.has_value()) {
      allocEtag_.reset();
      allocation_unclosed.addSample(1);
      co_return Void{};
    }
    PendingRecord record = group_.buildPendingRecord(allocTimestampUs_,
                                                     client_.tableConfig_.chunk_chain_table_id(),
                                                     client_.tableConfig_.chunk_chain_table_version());
    record.outcome = std::move(*outcome);
    monitor::ScopedLatencyWriter lat(step_latency, tagCache().stepTag(BlobKvStepType::kClose));
    auto res = co_await writePendingRecord(*client_.keyStore_,
                                           tableId_,
                                           group_.pendingGroupId,
                                           record,
                                           allocEtag_,
                                           userInfo,
                                           deadline);
    if (res.hasError()) {
      allocation_unclosed.addSample(1);
      co_return makeError(std::move(res.error()));
    }
    allocEtag_.reset();
    co_return Void{};
  }

  /// Flush `stagingBuf_` into the next pre-planned chunks in `group_.chunks`.
  CoTryTask<void> flushStaged(Deadline deadline) {
    if (stagingBuf_.empty()) {
      co_return Void{};
    }
    const auto userInfo = Client::makeUserInfo();
    CO_RETURN_ON_ERROR(co_await ensureAllocationCreated(userInfo, deadline));

    const PackEngine packEngine(tableConfig_);
    const uint64_t capacity = tableConfig_.chunkDataCapacity();
    const size_t chunkCount = 1 + (stagingBuf_.size() - 1) / static_cast<size_t>(capacity);
    assert(nextChunkIndex_ + chunkCount <= group_.chunks.size());

    const PutReq req{.key = blobKey_, .data = stagingBuf_.data(), .size = stagingBuf_.size(), .tags = tags_};
    const uint64_t flushUs = UtcTime(UtcClock::now()).toMicroseconds();
    std::optional<Status> flushError;
    auto rounds = co_await runBufferedRounds(
        *client_.allocator_,
        deadline,
        chunkCount,
        [&](size_t cursor, uint32_t round, std::vector<net::RDMABuf> bufs) -> CoTask<DispatchResult> {
          if (flushError.has_value()) {
            co_return DispatchResult::notDispatched(*flushError);
          }
          std::vector<ChunkStore::WriteOp> ops;
          std::vector<uint32_t> partCrcs;
          ops.reserve(bufs.size());
          partCrcs.reserve(bufs.size());
          for (size_t i = 0; i < bufs.size(); ++i) {
            batch_buf_rounds.addSample(round);
            PhysicalChunkPlan localPlan = group_.chunks[nextChunkIndex_ + cursor + i];
            // `req.data` points to `stagingBuf_` (current flush batch), so rewrite valueOffset relative to it.
            localPlan.entries[0].valueOffset = (cursor + i) * capacity;
            auto packed = packEngine.fillChunk(tableId_, {&req, 1}, localPlan, flushUs, std::move(bufs[i]));
            if (packed.hasError()) {
              co_return DispatchResult::notDispatched(std::move(packed.error()));
            }
            chunk_data_bytes.addSample(packed->usedDataBytes);
            chunk_num_blobs.addSample(1);
            const auto sealedLen = static_cast<uint32_t>(packed->chunkSize);
            ops.push_back(
                ChunkStore::WriteOp{packed->chunkUuid, std::move(packed->buf), sealedLen, sealedLen, Status::OK});
            partCrcs.push_back(packed->entries[0].crc32c);
          }

          Result<Void> dispatchRes = Void{};
          {
            monitor::ScopedLatencyWriter lat(step_latency, tagCache().stepTag(BlobKvStepType::kHddWrite));
            dispatchRes = co_await client_.chunkStore_->batchWrite(tableId_, ops, userInfo, deadline);
          }
          StatusCodeCounts failures;
          if (dispatchRes.hasError()) {
            failures.add(dispatchRes.error().code());
            failures.record(hdd_write_failed);
            co_return DispatchResult::notDispatched(std::move(dispatchRes.error()));
          }
          for (size_t i = 0; i < ops.size(); ++i) {
            if (!ops[i].result.isOK()) {
              failures.add(ops[i].result.code());
              if (!flushError.has_value()) {
                flushError = ops[i].result;
              }
            }
          }
          failures.record(hdd_write_failed);
          if (flushError.has_value()) {
            // The batch was dispatched and every op reached a terminal result; report resolved() per DispatchResult.
            co_return DispatchResult::resolved();
          }
          for (size_t i = 0; i < ops.size(); ++i) {
            partCrcs_.push_back(partCrcs[i]);
          }
          co_return DispatchResult::resolved();
        });

    if (flushError.has_value()) {
      co_return makeError(std::move(*flushError));
    }
    if (rounds.notDispatchedError.has_value()) {
      co_return makeError(std::move(*rounds.notDispatchedError));
    }
    if (rounds.resolvedPrefix < chunkCount) {
      batch_buf_exhausted.addSample(chunkCount - rounds.resolvedPrefix);
      co_return makeError(deadlineExceeded("BlobWriter buffer allocation"));
    }
    nextChunkIndex_ += chunkCount;
    stagingBuf_.clear();
    co_return Void{};
  }

  CoTryTask<void> writeImpl(std::span<const uint8_t> data, std::optional<uint64_t> timeoutUs) {
    if (inFlight_.exchange(true, std::memory_order_acq_rel)) {
      co_return makeError(StatusCode::kInvalidArg, "BlobWriter does not support concurrent operations");
    }
    SCOPE_EXIT { inFlight_.store(false, std::memory_order_release); };

    if (state_ != State::kOpen) {
      co_return makeError(StatusCode::kInvalidArg, "BlobWriter is no longer open");
    }
    if (data.empty()) {
      co_return Void{};
    }
    if (data.size() > totalSize_ - totalWrittenBytes_) {
      co_return makeError(
          StatusCode::kInvalidArg,
          fmt::format("written bytes {} + {} exceeds declared size {}", totalWrittenBytes_, data.size(), totalSize_));
    }

    // Empty / inline / single-chunk values stay in memory until commit() delegates to batchPut.
    if (group_.chunks.empty()) {
      stagingBuf_.insert(stagingBuf_.end(), data.begin(), data.end());
      totalWrittenBytes_ += data.size();
      co_return Void{};
    }

    auto failWrite = [&](Status status) -> Status {
      state_ = State::kFailed;
      const auto writeTag = tableMetricTag(tableId_, "blob_write");
      num_ops.addSample(1, writeTag);
      num_blobs.addSample(1, writeTag);
      num_failed_blobs.addSample(1,
                                 writeTag.newTagSet(monitor::TagKey::kStatusCode, StatusCode::toString(status.code())));
      return status;
    };

    const auto callEnd = now() + std::chrono::microseconds(client_.config_.resolveTimeout(timeoutUs));
    const size_t flushThreshold = static_cast<size_t>(kBlobWriterFlushChunks * tableConfig_.chunkDataCapacity());
    while (!data.empty()) {
      if (stagingBuf_.size() == flushThreshold) {
        if (!firstFlushAt_.has_value()) {
          firstFlushAt_ = now();
        }
        auto deadline = computeUploadDeadline(callEnd);
        if (deadline.hasError()) {
          co_return makeError(failWrite(std::move(deadline.error())));
        }
        if (auto res = co_await flushStaged(*deadline); res.hasError()) {
          co_return makeError(failWrite(std::move(res.error())));
        }
      }
      const size_t take = std::min(flushThreshold - stagingBuf_.size(), data.size());
      stagingBuf_.insert(stagingBuf_.end(), data.begin(), data.begin() + take);
      data = data.subspan(take);
      totalWrittenBytes_ += take;
    }
    co_return Void{};
  }

  CoTryTask<void> commitImpl(std::optional<uint64_t> timeoutUs) {
    if (inFlight_.exchange(true, std::memory_order_acq_rel)) {
      co_return makeError(StatusCode::kInvalidArg, "BlobWriter does not support concurrent operations");
    }
    SCOPE_EXIT { inFlight_.store(false, std::memory_order_release); };

    if (state_ != State::kOpen) {
      co_return makeError(StatusCode::kInvalidArg, "BlobWriter is no longer open");
    }
    if (totalWrittenBytes_ != totalSize_) {
      co_return makeError(
          StatusCode::kInvalidArg,
          fmt::format("written bytes {} does not match declared size {}", totalWrittenBytes_, totalSize_));
    }

    // Fast path: empty, SSD-inline, or single-chunk value -> reuse batchPut directly.
    if (group_.chunks.empty()) {
      const PutReq req{
          .key = blobKey_,
          .data = stagingBuf_.empty() ? nullptr : stagingBuf_.data(),
          .size = stagingBuf_.size(),
          .tags = tags_,
      };
      auto results = co_await client_.batchPut(tableId_, {&req, 1}, overwrite_, timeoutUs, tableConfig_);
      if (results[0].hasError()) {
        state_ = State::kFailed;
        co_return makeError(std::move(results[0].error()));
      }
      stagingBuf_.clear();
      state_ = State::kCommitted;
      co_return Void{};
    }

    // Multipart path: flush tail and publish KeyRecord under the shared upload window.
    const auto writeTag = tableMetricTag(tableId_, "blob_write");
    monitor::ScopedLatencyWriter latTotal(overall_latency, writeTag);
    num_ops.addSample(1, writeTag);
    num_blobs.addSample(1, writeTag);
    blob_data_size.addSample(totalSize_);

    auto failCommit = [&](Status status) -> Status {
      state_ = State::kFailed;
      num_failed_blobs.addSample(1,
                                 writeTag.newTagSet(monitor::TagKey::kStatusCode, StatusCode::toString(status.code())));
      return status;
    };

    if (!firstFlushAt_.has_value()) {
      firstFlushAt_ = now();
    }
    auto deadline = computeUploadDeadline(now() + std::chrono::microseconds(client_.config_.resolveTimeout(timeoutUs)));
    if (deadline.hasError()) {
      co_return makeError(failCommit(std::move(deadline.error())));
    }
    if (auto flushRes = co_await flushStaged(*deadline); flushRes.hasError()) {
      co_return makeError(failCommit(std::move(flushRes.error())));
    }
    assert(nextChunkIndex_ == group_.chunks.size());

    const uint64_t commitUs = UtcTime(UtcClock::now()).toMicroseconds();
    const KeyRecord keyRecord = group_.buildMultipartKeyRecord(partCrcs_,
                                                               tags_,
                                                               client_.tableConfig_.chunk_chain_table_id(),
                                                               client_.tableConfig_.chunk_chain_table_version(),
                                                               commitUs);
    std::string keyRecordBytes = serde::serialize(keyRecord);

    const auto userInfo = Client::makeUserInfo();
    const LWWWriteEntry lwwEntry{
        .chunkId = makeMetaChunkId(tableId_, blobKey_),
        .data =
            std::span<const uint8_t>(reinterpret_cast<const uint8_t *>(keyRecordBytes.data()), keyRecordBytes.size()),
        .timestampUs = commitUs,
    };
    RemoveRefHints hints;
    std::vector<Result<LWWOutcome>> published;
    {
      monitor::ScopedLatencyWriter lat(step_latency, tagCache().stepTag(BlobKvStepType::kPublish));
      published = co_await executeLWWProtocol(*client_.keyStore_,
                                              tableId_,
                                              tableConfig_,
                                              {&lwwEntry, 1},
                                              putLWWPolicy(overwrite_),
                                              userInfo,
                                              *deadline,
                                              hints);
    }

    const Publication pub = published[0].hasError()
                                ? Publication::kUncertain
                                : (lwwWroteRecord(*published[0]) ? Publication::kPublished : Publication::kUnpublished);
    if (auto closeRes = co_await closeAllocation(pub, userInfo, *deadline); closeRes.hasError()) {
      XLOGF(WARN,
            "BlobWriter Allocation closure failed: table={} group={} err={}",
            tableId_,
            group_.pendingGroupId,
            closeRes.error());
    }
    co_await writeRemoveRefHints(*client_.keyStore_, tableId_, std::move(hints.records), userInfo, *deadline);

    Status finalStatus = published[0] ? lwwStatus(*published[0]) : std::move(published[0].error());
    if (!finalStatus.isOK()) {
      StatusCodeCounts failures;
      failures.add(finalStatus.code());
      failures.record(publication_failed);
      co_return makeError(failCommit(std::move(finalStatus)));
    }
    if (pub == Publication::kPublished) {
      data_bytes.addSample(totalSize_, writeTag);
    }
    state_ = State::kCommitted;
    co_return Void{};
  }

  CoTryTask<void> abortImpl(std::optional<uint64_t> timeoutUs) {
    if (inFlight_.exchange(true, std::memory_order_acq_rel)) {
      co_return makeError(StatusCode::kInvalidArg, "BlobWriter does not support concurrent operations");
    }
    SCOPE_EXIT { inFlight_.store(false, std::memory_order_release); };

    if (state_ == State::kCommitted || state_ == State::kAborted) {
      co_return Void{};
    }
    stagingBuf_.clear();
    const auto deadline = Deadline::fromTimeout(client_.config_.resolveTimeout(timeoutUs));
    if (auto res = co_await closeAllocation(Publication::kUnpublished, Client::makeUserInfo(), deadline);
        res.hasError()) {
      state_ = State::kFailed;
      co_return makeError(std::move(res.error()));
    }
    state_ = State::kAborted;
    co_return Void{};
  }

  Client &client_;
  const Uuid tableId_;
  const TableConfig tableConfig_;
  const std::string blobKey_;
  const uint64_t totalSize_ = 0;
  const std::map<std::string, std::string> tags_;
  const bool overwrite_ = true;
  WriteGroupPlan group_{};
  size_t nextChunkIndex_ = 0;
  uint64_t allocTimestampUs_ = 0;
  std::optional<ETag> allocEtag_;
  std::optional<SteadyClock::time_point> firstFlushAt_;
  std::function<SteadyClock::time_point()> clock_;
  std::vector<uint8_t> stagingBuf_;
  uint64_t totalWrittenBytes_ = 0;
  std::vector<uint32_t> partCrcs_;
  State state_ = State::kOpen;
  std::atomic<bool> inFlight_{false};
};

BlobWriter::BlobWriter(std::unique_ptr<Impl> impl)
    : impl_(std::move(impl)) {}

BlobWriter::~BlobWriter() = default;
BlobWriter::BlobWriter(BlobWriter &&) noexcept = default;
BlobWriter &BlobWriter::operator=(BlobWriter &&) noexcept = default;

uint64_t BlobWriter::size() const noexcept { return impl_->totalSize_; }
uint64_t BlobWriter::writtenBytes() const noexcept { return impl_->totalWrittenBytes_; }
bool BlobWriter::isFinished() const noexcept {
  return impl_->state_ == Impl::State::kCommitted || impl_->state_ == Impl::State::kAborted;
}

CoTryTask<void> BlobWriter::write(std::span<const uint8_t> data, std::optional<uint64_t> timeoutUs) {
  return impl_->writeImpl(data, timeoutUs);
}
CoTryTask<void> BlobWriter::commit(std::optional<uint64_t> timeoutUs) { return impl_->commitImpl(timeoutUs); }
CoTryTask<void> BlobWriter::abort(std::optional<uint64_t> timeoutUs) { return impl_->abortImpl(timeoutUs); }

void BlobWriter::TEST_setClock(std::function<SteadyClock::time_point()> clock) { impl_->clock_ = std::move(clock); }

CoTryTask<BlobWriter> Client::openWrite(Uuid table,
                                        std::string_view key,
                                        uint64_t totalSize,
                                        const BlobWriteOptions &options,
                                        std::optional<uint64_t> timeout_us,
                                        const TableConfig &tableConfig) {
  CO_RETURN_ON_ERROR(validateTableId(table));
  CO_RETURN_ON_ERROR(validateTableConfig(tableConfig));

  // `planPack` only inspects key/size/tags (never dereferences `data`), so a 1-byte sentinel suffices for planning.
  static constexpr uint8_t kSentinelByte = 0;
  const PutReq probeReq{
      .key = std::string(key),
      .data = totalSize == 0 ? nullptr : &kSentinelByte,
      .size = totalSize,
      .tags = options.tags,
  };
  PackPlan plan = PackEngine(tableConfig).planPack(table, {&probeReq, 1}, config_.adaptive_chunk_size());
  if (!plan.rejected.empty()) {
    co_return makeError(std::move(plan.rejected[0].status));
  }

  if (!options.overwrite) {
    const GetReq metaReq{.key = std::string(key)};
    std::vector<Result<std::optional<GetRsp>>> results(1, std::optional<GetRsp>(std::nullopt));
    const auto deadline = Deadline::fromTimeout(config_.resolveTimeout(timeout_us));
    CO_RETURN_ON_ERROR(co_await lookupKeyRecords(table,
                                                 {&metaReq, 1},
                                                 ReadPayloadMode::kMetadataOnly,
                                                 tableConfig,
                                                 /*maxLogicalBytes=*/0,
                                                 results,
                                                 deadline));
    CO_RETURN_ON_ERROR(results.front());
    if (results.front()->has_value()) {
      co_return makeError(StorageClientCode::kChunkAlreadyExists, "key already exists");
    }
  }

  WriteGroupPlan group{};
  if (!plan.writeGroups.empty() && plan.writeGroups[0].shape == WriteGroupShape::kMultipart) {
    assert(plan.writeGroups.size() == 1);
    chunkStore_->assignChunkUuids(table, plan.writeGroups);
    group = std::move(plan.writeGroups[0]);
  }

  std::unique_ptr<BlobWriter::Impl> writerImpl(new BlobWriter::Impl{
      .client_ = *this,
      .tableId_ = table,
      .tableConfig_ = tableConfig,
      .blobKey_ = std::string(key),
      .totalSize_ = totalSize,
      .tags_ = options.tags,
      .overwrite_ = options.overwrite,
      .group_ = std::move(group),
  });
  co_return BlobWriter(std::move(writerImpl));
}

}  // namespace hf3fs::blob_kv
