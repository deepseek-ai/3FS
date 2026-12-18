#pragma once

#include <array>
#include <atomic>
#include <folly/concurrency/UnboundedQueue.h>
#include <functional>
#include <list>
#include <memory>
#include <sys/epoll.h>
#include <thread>

#include "common/utils/Duration.h"
#include "common/utils/FdWrapper.h"
#include "common/utils/Result.h"
#include "common/utils/TypeTraits.h"

namespace hf3fs::net {

// EventLoop provides a main loop that notifies EventHandler callback objects when I/O is ready on a file descriptor.
class EventLoop : public hf3fs::enable_shared_from_this<EventLoop> {
  struct HandlerWrapper;

 protected:
  EventLoop() = default;

 public:
  using IntervalGetter = std::function<Duration()>;

  ~EventLoop() { stopAndJoin(); }

  // Each interval polls one of eight buckets; zero disables periodic polling.
  Result<Void> start(const std::string &threadName = "EventLoop", Duration periodicPollInterval = Duration::zero());
  // Read updated intervals after epoll_wait returns. Captures must outlive stopAndJoin().
  Result<Void> start(const std::string &threadName, IntervalGetter periodicPollIntervalGetter);
  Result<Void> wakeUp();
  void stopAndJoin();

  class EventHandler {
   public:
    virtual ~EventHandler() = default;
    virtual int fd() const = 0;
    virtual void handleEvents(uint32_t epollEvents) = 0;

   protected:
    friend class EventLoop;
    std::weak_ptr<EventLoop> eventLoop_;
    std::list<HandlerWrapper>::iterator it_;
  };

  // Opted-in handlers also receive handleEvents(0) periodically on this loop's thread.
  // Their callback must be non-blocking even when the fd is not ready.
  Result<Void> add(const std::shared_ptr<EventHandler> &handler, uint32_t interestEvents, bool periodicPoll = false);

  // Remove a handler from the loop. Already-dispatched callbacks may still run.
  Result<Void> remove(EventHandler *handler);

 private:
  static constexpr size_t kPeriodicPollBucketCount = 8;
  static constexpr size_t kNonPeriodicBucketIndex = kPeriodicPollBucketCount;

  struct HandlerWrapper {
    HandlerWrapper(const std::shared_ptr<EventHandler> &handler, size_t bucketIndex)
        : handler(handler),
          bucketIndex(bucketIndex) {}

    std::weak_ptr<EventHandler> handler;
    // Wrappers never move between buckets, including while awaiting deferred deletion.
    const size_t bucketIndex;
    // Published after successful registration and cleared before queuing removal.
    std::atomic<bool> periodicPoll{false};
  };

  void loop();
  void pollNextBucket();

 private:
  FdWrapper epfd_;
  FdWrapper eventfd_;
  Duration periodicPollInterval_;
  IntervalGetter periodicPollIntervalGetter_;

  std::atomic<bool> stop_{false};
  std::jthread thread_;

  std::mutex mutex_;
  // The last list owns non-periodic handlers and is never scanned for periodic polling.
  std::array<std::list<HandlerWrapper>, kPeriodicPollBucketCount + 1> handlerBuckets_;
  size_t nextRegistrationBucket_ = 0;  // Protected by mutex_.
  size_t nextPollBucket_ = 0;          // Used only by the loop thread.

  // wake up the event loop to do deletion if the size of delete queue greater than this threshold.
  constexpr static size_t kDeleteQueueWakeUpLoopThreshold = 128u;
  // deletion of the wrapper object is done in the loop thread.
  folly::UMPSCQueue<std::list<HandlerWrapper>::iterator, true> deleteQueue_;
};

class EventLoopPool {
 public:
  EventLoopPool(size_t numThreads);

  // start and stop.
  Result<Void> start(const std::string &threadName, Duration periodicPollInterval = Duration::zero());
  Result<Void> start(const std::string &threadName, EventLoop::IntervalGetter periodicPollIntervalGetter);
  void stopAndJoin();

  // add a event handler with interest events into event loop. Handlers go to the loops in turn, so N handlers
  // (connections) use min(N, numThreads) loops.
  Result<Void> add(const std::shared_ptr<EventLoop::EventHandler> &handler,
                   uint32_t interestEvents,
                   bool periodicPoll = false);

 private:
  std::vector<std::shared_ptr<EventLoop>> eventLoops_;
  std::atomic<size_t> next_{0};
};

}  // namespace hf3fs::net
