#pragma once

#include <liburing.h>
#include <vector>

#include "storage/aio/BatchReadJob.h"
#include "storage/store/StorageTargets.h"

namespace hf3fs::test {
struct AioStatusTestHelper;
}

namespace hf3fs::storage {

class IoStatus {
 public:
  virtual ~IoStatus() = default;

  bool hasUnfinishedBatchReadJob() const { return iterator_ || pendingJob_ != nullptr; }

  void setAioReadJobIterator(AioReadJobIterator it) { iterator_ = it; }

  bool availableToSubmit() const { return inflight_ < maxEvents_; }

  uint32_t inflight() const { return inflight_; }

  virtual void collect() = 0;

  virtual void submit() = 0;

  virtual void reap(uint32_t minCompleteIn) = 0;

 protected:
  AioReadJobIterator iterator_;
  AioReadJob *pendingJob_ = nullptr;
  size_t nextSegment_ = 0;
  uint32_t maxEvents_ = 0;
  uint32_t inflight_ = 0;
};

class IoUringStatus : public IoStatus {
 public:
  ~IoUringStatus() override;

  Result<Void> init(uint32_t maxEvents);

  void collect() override;

  void submit() override;

  void reap(uint32_t minCompleteIn) override;

 private:
  friend struct hf3fs::test::AioStatusTestHelper;

  int openRing();
  void prepareSegment(AioReadJob::ReadSegment &segment);
  void handleSubmitResult(int result);
  void finishFailedSubmission();

  struct io_uring ring_ {};
  bool ringInitialized_ = false;
  int submissionError_ = 0;
  unsigned noProgressSubmits_ = 0;
  std::vector<AioReadJob::ReadSegment *> submittingSegments_;
};

}  // namespace hf3fs::storage
