#pragma once

#include <folly/synchronization/ThrottledLifoSem.h>
#include <folly/synchronization/WaitOptions.h>

namespace hf3fs {
// Adapts the no-argument wait interface used by UnboundedBlockingQueue to
// Folly's per-wait options, without changing the semaphore algorithm.
class ConfigurableThrottledLifoSem {
 public:
  struct Options {
    folly::ThrottledLifoSem::Options semaphore;
    folly::WaitOptions wait;
  };

  explicit ConfigurableThrottledLifoSem(const Options &options)
      : semaphore_(options.semaphore),
        waitOptions_(options.wait) {}

  bool post() { return semaphore_.post(); }
  bool try_wait() { return semaphore_.try_wait(); }
  void wait() { semaphore_.wait(waitOptions_); }
  bool try_wait_for(std::chrono::milliseconds timeout) { return semaphore_.try_wait_for(timeout, waitOptions_); }

 private:
  folly::ThrottledLifoSem semaphore_;
  const folly::WaitOptions waitOptions_;
};
}  // namespace hf3fs
