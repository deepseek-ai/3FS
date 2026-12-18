#pragma once

#include <cstddef>
#include <folly/Function.h>
#include <folly/executors/IOThreadPoolExecutor.h>
#include <folly/executors/thread_factory/NamedThreadFactory.h>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <utility>

#include "common/monitor/Recorder.h"

struct fuse_session;

namespace hf3fs::fuse {

class FuseNotifier {
 public:
  ~FuseNotifier() { close(); }

  void start(size_t threads) {
    executor_ =
        std::make_unique<folly::IOThreadPoolExecutor>(threads,
                                                      std::make_shared<folly::NamedThreadFactory>("NotifyInvalThread"));
  }

  void setSession(fuse_session *session) {
    std::unique_lock lock(mutex_);
    session_ = session;
  }

  // fuse.notifier.task.current counts queued plus running tasks and stays above
  // zero while a task is stuck; succ_latency is enqueue to completion.
  void add(folly::Func task) {
    static monitor::OperationRecorder recorder("fuse.notifier.task");
    executor_->add([task = std::move(task), guard = recorder.record()]() mutable {
      task();
      guard.succ();
    });
  }

  template <typename Notify>
  void notify(Notify &&send) {
    std::shared_lock lock(mutex_);
    if (session_) std::forward<Notify>(send)(session_);
  }

  // Producers of queued work must stop first. Direct notifications may race
  // close(), but none can access the session after it returns.
  void close() {
    std::call_once(closed_, [&] {
      // Queued tasks may own a FUSE reply or wake a waiting coroutine.
      if (executor_) executor_->join();
      {
        std::unique_lock lock(mutex_);
        session_ = nullptr;
      }
      executor_.reset();
    });
  }

 private:
  std::unique_ptr<folly::IOThreadPoolExecutor> executor_;
  std::shared_mutex mutex_;
  fuse_session *session_ = nullptr;
  std::once_flag closed_;
};

}  // namespace hf3fs::fuse
