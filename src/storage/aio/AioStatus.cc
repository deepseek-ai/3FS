#include "storage/aio/AioStatus.h"

#include <chrono>
#include <thread>

#include "common/monitor/Recorder.h"
#include "common/utils/Duration.h"
#include "storage/aio/BatchReadJob.h"

namespace hf3fs::storage {
namespace {

monitor::DistributionRecorder inflightNum("storage.aio.inflight");
monitor::CountRecorder aioReadFailCount{"storage.aio.fail_count"};
monitor::CountRecorder aioReadEIOCount{"storage.aio.eio_count"};
monitor::CountRecorder aioReadEAGAINCount{"storage.aio.eagain_count"};

monitor::OperationRecorder ioCollectRecorder{"storage.io_collect"};

monitor::OperationRecorder ioSubmitRecorder{"storage.io_submit"};
monitor::DistributionRecorder ioSubmitSize("storage.io_submit.size");
monitor::DistributionRecorder ioSubmitLoop("storage.io_submit.loop");
monitor::CountRecorder ioSubmitBadFd("storage.io_submit.badfd_count");
monitor::CountRecorder ioSubmitError("storage.io_submit.error_count");
monitor::OperationRecorder ioGetEventsRecorder{"storage.io_getevents"};
monitor::DistributionRecorder ioGetEventsSize("storage.io_getevents.size");

void finishReadSegment(AioReadJob &job) {
  auto &state = job.state();
  if (++state.finishedReadSegments == state.readSegments.size()) {
    if (state.readResult) {
      job.setResult(state.dataLength);
    } else {
      job.setResult(makeError(std::move(state.readResult.error())));
    }
    // The final completion can destroy the entire batch, including this segment.
  }
}

void setReadSegmentResult(AioReadJob::ReadSegment &segment, int64_t res) {
  auto &job = *segment.job;
  auto &state = job.state();
  auto storageTarget = state.storageTarget;
  if (res >= segment.requiredLength) {
    if (storageTarget != nullptr) {
      storageTarget->recordRealRead(res, RelativeTime::now() - job.startTime());
    }
  } else {
    if (storageTarget == nullptr) {
      aioReadFailCount.addSample(1);
    } else {
      aioReadFailCount.addSample(1, storageTarget->tag());
    }
    XLOGF(ERR,
          "read segment failed: {}, state: {}, fd: {}, offset: {}, length: {}, result: {}",
          job.readIO(),
          state,
          segment.fd,
          segment.offset,
          segment.length,
          res);
    aioReadEIOCount.addSample(1, monitor::instanceTagSet(std::to_string(-res)));
    if (state.readResult || state.readResult.error().code() != StorageCode::kChunkReadFailed) {
      state.readResult = makeError(StorageCode::kChunkReadFailed,
                                   fmt::format("read result: {}, required: {}", res, segment.requiredLength));
    }
  }
  finishReadSegment(job);
}

}  // namespace

IoUringStatus::~IoUringStatus() {
  if (ringInitialized_) {
    ::io_uring_queue_exit(&ring_);
  }
}

int IoUringStatus::openRing() {
  ring_ = {};
  auto ret = ::io_uring_queue_init(maxEvents_, &ring_, 0);
  ringInitialized_ = ret == 0;
  return ret;
}

Result<Void> IoUringStatus::init(uint32_t maxEvents) {
  maxEvents_ = maxEvents;
  auto ret = openRing();
  if (UNLIKELY(ret != 0)) {
    auto msg = fmt::format("init io uring failed: {}, maxEvents {}", ret, maxEvents);
    XLOG(ERR, msg);
    return makeError(StatusCode::kInvalidConfig, std::move(msg));
  }
  submittingSegments_.reserve(maxEvents_);

  return Void{};
}

void IoUringStatus::prepareSegment(AioReadJob::ReadSegment &segment) {
  ++inflight_;
  submittingSegments_.push_back(&segment);
  if (submissionError_ != 0) {
    return;
  }
  auto *sqe = ::io_uring_get_sqe(&ring_);
  assert(sqe != nullptr);
  segment.iovec.iov_base = segment.job->state().localbuf.ptr() + segment.bufferOffset;
  segment.iovec.iov_len = segment.length;
  ::io_uring_prep_readv(sqe, segment.fd, &segment.iovec, 1, segment.offset);
  ::io_uring_sqe_set_data(sqe, &segment);
}

void IoUringStatus::collect() {
  auto recordGuard = ioCollectRecorder.record();
  if (UNLIKELY(!ringInitialized_)) {
    // Retry initialization before assigning any new segments to a previously failed ring.
    submissionError_ = openRing();
    if (submissionError_ != 0) {
      XLOGF(ERR, "io_uring reinitialization failed: {}", submissionError_);
    }
  }
  while (availableToSubmit() && hasUnfinishedBatchReadJob()) {
    if (pendingJob_ == nullptr) {
      auto &job = *iterator_++;
      if (UNLIKELY(!job.state().preparedResult)) {
        job.setResult(makeError(std::move(job.state().preparedResult.error())));
        continue;
      }
      if (auto inlineData = job.inlineData()) {
        job.setInlineResult(*inlineData);
        continue;
      }
      if (job.state().cacheEntry) {
        job.setCachedResult();
        continue;
      }
      if (job.state().dataLength == 0) {
        job.setResult(0);
        continue;
      }
      auto prepared = job.prepareReadSegments();
      if (UNLIKELY(!prepared)) {
        job.setResult(makeError(std::move(prepared.error())));
        continue;
      }
      job.resetStartTime();
      pendingJob_ = &job;
      nextSegment_ = 0;
    }

    prepareSegment(pendingJob_->state().readSegments[nextSegment_++]);
    if (nextSegment_ == pendingJob_->state().readSegments.size()) {
      pendingJob_ = nullptr;
    }
  }
  recordGuard.succ();
}

void IoUringStatus::finishFailedSubmission() {
  if (submissionError_ == 0 || inflight_ != submittingSegments_.size()) {
    return;
  }
  // A terminal submit error may leave published SQEs in the ring. First drain
  // every successfully submitted request, then close the ring before releasing
  // any queued segment or its owning job. A later batch must use a fresh ring.
  if (ringInitialized_) {
    ::io_uring_queue_exit(&ring_);
    ringInitialized_ = false;
  }
  ioSubmitError.addSample(1);
  inflight_ = 0;
  for (auto segment : submittingSegments_) {
    auto &job = *segment->job;
    if (job.state().readResult) {
      job.state().readResult =
          makeError(StorageClientCode::kResourceBusy, fmt::format("io_uring unavailable: {}", submissionError_));
    }
    finishReadSegment(job);
  }
  submittingSegments_.clear();
  submissionError_ = 0;
  noProgressSubmits_ = 0;
}

void IoUringStatus::handleSubmitResult(int ret) {
  if (ret > 0) {
    noProgressSubmits_ = 0;
    ioSubmitSize.addSample(ret);
    if (UNLIKELY(ret != static_cast<int>(submittingSegments_.size()))) {
      XLOGF(WARNING,
            "io_uring partial submit: submitted {} of {}, inflight {}",
            ret,
            submittingSegments_.size(),
            inflight_);
    }
    submittingSegments_.erase(submittingSegments_.begin(), submittingSegments_.begin() + ret);
    return;
  }
  if (ret == 0 || ret == -EINTR || ret == -EAGAIN || ret == -EBUSY) {
    // If the kernel accepted earlier SQEs, reap them first. With none in flight
    // there is nothing to wait on, so back off before retrying the queued SQEs.
    constexpr unsigned kMaxNoProgressSubmits = 8;
    if (++noProgressSubmits_ < kMaxNoProgressSubmits) {
      if (inflight_ == submittingSegments_.size()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1u << (noProgressSubmits_ - 1)));
      }
      return;
    }
  }
  XLOGF(ERR, "io_uring submission failed: {}, queued {}", ret, submittingSegments_.size());
  submissionError_ = ret == 0 ? -EAGAIN : ret;
  finishFailedSubmission();
}

void IoUringStatus::submit() {
  if (submissionError_ != 0) {
    finishFailedSubmission();
    return;
  }
  if (submittingSegments_.empty()) {
    return;
  }
  auto recordGuard = ioSubmitRecorder.record();
  const auto ret = ::io_uring_submit(&ring_);
  if (ret > 0) {
    recordGuard.succ();
  }
  handleSubmitResult(ret);
}

void IoUringStatus::reap(uint32_t minCompleteIn) {
  // A partial submit leaves SQEs queued. They are not completion candidates
  // until a subsequent submit succeeds, so exclude them from the wait count.
  if (!submittingSegments_.empty() && inflight_ == submittingSegments_.size()) {
    submit();
  }
  const auto submitted = inflight_ - submittingSegments_.size();
  if (submitted == 0) {
    return;
  }
  auto recordGuard = ioGetEventsRecorder.record();
  io_uring_cqe *cqe = nullptr;
  int ret = ::io_uring_wait_cqes(&ring_, &cqe, std::min<uint32_t>(submitted, minCompleteIn), nullptr, nullptr);
  if (LIKELY(ret >= 0)) {
    recordGuard.succ();
    uint32_t cnt = 0;
    unsigned head = 0;
    std::vector<AioReadJob::ReadSegment *> retrySegments;
    io_uring_for_each_cqe(&ring_, head, cqe) {
      ++cnt;
      auto segment = reinterpret_cast<AioReadJob::ReadSegment *>(::io_uring_cqe_get_data(cqe));
      if (cqe->res == -EAGAIN) {
        retrySegments.push_back(segment);
        aioReadEAGAINCount.addSample(1);
        XLOGF(WARNING, "io_uring EAGAIN: {}, state: {}", segment->job->readIO(), segment->job->state());
      } else {
        setReadSegmentResult(*segment, cqe->res);
      }
    }
    ioGetEventsSize.addSample(cnt);
    inflight_ -= cnt;
    ::io_uring_cq_advance(&ring_, cnt);
    if (cnt > 0) {
      noProgressSubmits_ = 0;
    }

    if (!retrySegments.empty()) {
      for (auto segment : retrySegments) {
        prepareSegment(*segment);
      }
      submit();
    }
    finishFailedSubmission();
  } else if (ret == -EINTR) {
    XLOGF(INFO, "io_uring is interrupted by a signal handler");
    return;
  } else {
    XLOGF(ERR, "io_uring wait_cqes error: {}", ret);
    return;
  }
}

}  // namespace hf3fs::storage
