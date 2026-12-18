#include "common/net/EventLoop.h"

#include <algorithm>
#include <chrono>
#include <folly/logging/xlog.h>
#include <limits>
#include <sys/epoll.h>
#include <sys/eventfd.h>

#include "common/net/Network.h"
#include "common/utils/Size.h"

namespace hf3fs::net {

Result<Void> EventLoop::start(const std::string &threadName, IntervalGetter periodicPollIntervalGetter) {
  if (!periodicPollIntervalGetter) {
    return makeError(StatusCode::kInvalidArg, "periodic poll interval getter must be set");
  }
  periodicPollIntervalGetter_ = std::move(periodicPollIntervalGetter);
  auto result = start(threadName, periodicPollIntervalGetter_());
  if (!result) {
    periodicPollIntervalGetter_ = {};
  }
  return result;
}

Result<Void> EventLoop::start(const std::string &threadName, Duration periodicPollInterval) {
  if (periodicPollInterval < Duration::zero()) {
    return makeError(StatusCode::kInvalidArg, "periodic poll interval must be non-negative");
  }
  periodicPollInterval_ = periodicPollInterval;

  // 1. init epoll fd.
  epfd_ = ::epoll_create(16_KB);
  if (UNLIKELY(!epfd_.valid())) {
    XLOGF(ERR, "create epoll failed");
    return makeError(RPCCode::kEpollInitError, "create epoll failed");
  }

  // 2. init event fd for notify.
  eventfd_ = ::eventfd(0, EFD_NONBLOCK);
  if (UNLIKELY(!eventfd_.valid())) {
    XLOGF(ERR, "create eventfd failed");
    return makeError(RPCCode::kEpollInitError, "create eventfd failed");
  }

  // 3. add event fd into epoll.
  struct epoll_event evt = {EPOLLIN | EPOLLET, {nullptr}};
  int ret = ::epoll_ctl(epfd_, EPOLL_CTL_ADD, eventfd_, &evt);
  if (UNLIKELY(ret == -1)) {
    auto msg = fmt::format("add eventfd into epoll failed, epoll {}, eventfd {}, errno {}", epfd_, eventfd_, errno);
    XLOG(ERR, msg);
    return makeError(RPCCode::kEpollAddError, std::move(msg));
  }

  // 4. start loop in background thread.
  thread_ = std::jthread(&EventLoop::loop, this);
  folly::setThreadName(thread_.get_id(), threadName);
  return Void{};
}

Result<Void> EventLoop::wakeUp() {
  uint64_t val = 1;
  int ret = ::write(eventfd_, &val, sizeof(val));
  if (ret == -1) {
    auto msg = fmt::format("wake up epoll loop failed, eventfd {}, errno {}", eventfd_, errno);
    XLOG(ERR, msg);
    return makeError(RPCCode::kEpollWakeUpError, std::move(msg));
  }
  return Void{};
}

void EventLoop::stopAndJoin() {
  if (thread_.joinable()) {
    stop_ = true;
    wakeUp();
    thread_.join();
  }
}

Result<Void> EventLoop::add(const std::shared_ptr<EventHandler> &handler, uint32_t interestEvents, bool periodicPoll) {
  // Serialize publication with both periodic snapshots and removal from callbacks.
  auto lock = std::unique_lock(mutex_);
  auto bucketIndex = periodicPoll ? nextRegistrationBucket_ : kNonPeriodicBucketIndex;
  auto &bucket = handlerBuckets_[bucketIndex];
  bucket.emplace_front(handler, bucketIndex);
  handler->it_ = bucket.begin();
  handler->eventLoop_ = weak_from_this();
  auto *wrapper = &bucket.front();

  struct epoll_event event;
  event.events = interestEvents;
  event.data.ptr = wrapper;
  int ret = ::epoll_ctl(epfd_, EPOLL_CTL_ADD, handler->fd(), &event);
  if (ret == 0) {
    wrapper->periodicPoll.store(periodicPoll, std::memory_order_release);
    if (periodicPoll) {
      nextRegistrationBucket_ = (nextRegistrationBucket_ + 1) % kPeriodicPollBucketCount;
    }
    return Void{};
  }

  // remove from list if fail to add.
  bucket.erase(handler->it_);
  handler->it_ = std::list<HandlerWrapper>::iterator{};
  handler->eventLoop_.reset();
  auto msg = fmt::format("add fd into epoll failed, epoll {}, fd {}, errno {}", epfd_, handler->fd(), errno);
  XLOG(ERR, msg);
  return makeError(RPCCode::kEpollAddError, std::move(msg));
}

Result<Void> EventLoop::remove(EventHandler *handler) {
  auto lock = std::unique_lock(mutex_);
  if (handler->it_ == std::list<HandlerWrapper>::iterator{}) {
    XLOGF(DBG, "try to remove a invalid event handler, epoll {}, fd {}", epfd_, handler->fd());
    return Void{};
  }

  int ret = ::epoll_ctl(epfd_, EPOLL_CTL_DEL, handler->fd(), nullptr);
  if (ret == -1) {
    auto msg = fmt::format("remove fd from epoll failed, epoll {}, fd {}, errno {}", epfd_, handler->fd(), errno);
    XLOG(ERR, msg);
    return makeError(RPCCode::kEpollDelError, std::move(msg));
  }

  handler->it_->periodicPoll.store(false, std::memory_order_release);
  deleteQueue_.enqueue(handler->it_);
  handler->it_ = std::list<HandlerWrapper>::iterator{};
  lock.unlock();

  // wake up event loop if size of delete queue is greater than threshold.
  if (deleteQueue_.size() >= kDeleteQueueWakeUpLoopThreshold) {
    wakeUp();
  }
  return Void{};
}

void EventLoop::loop() {
  XLOGF(INFO, "EventLoop::loop() started.");

  auto periodicPollInterval = periodicPollInterval_;
  auto nextPoll = std::chrono::steady_clock::now() + periodicPollInterval;
  while (true) {
    // 1. wait events.
    constexpr int kMaxEvents = 64;
    struct epoll_event events[kMaxEvents];
    // While dynamically disabled, recheck at low frequency so idle loops can be enabled again.
    int timeout = periodicPollIntervalGetter_ ? 1000 : -1;
    if (periodicPollInterval > Duration::zero()) {
      auto remaining =
          std::chrono::ceil<std::chrono::milliseconds>(nextPoll - std::chrono::steady_clock::now()).count();
      timeout = std::clamp<int64_t>(remaining, 0, std::numeric_limits<int>::max());
    }
    int n = ::epoll_wait(epfd_, events, kMaxEvents, timeout);
    if (n == -1) {
      XLOGF_IF(ERR, errno != EINTR, "epoll_wait failed, errno {}, retry", errno);
      // Still check the deadline when interrupted, so signals cannot starve polling.
    }
    if (stop_) {
      break;
    }

    // 2. handle events.
    for (int i = 0; i < n; ++i) {
      auto &evt = events[i];
      if (evt.data.ptr == nullptr) {
        // waked up by event fd. read all.
        uint64_t val;
        while (::read(eventfd_, &val, sizeof(val)) > 0) {
        }
        continue;
      }

      auto wrapper = reinterpret_cast<HandlerWrapper *>(evt.data.ptr);
      if (auto handler = wrapper->handler.lock()) {
        handler->handleEvents(evt.events);
      }
    }

    // 3. handle remove.
    if (!deleteQueue_.empty()) {
      auto lock = std::unique_lock(mutex_);
      std::list<HandlerWrapper>::iterator it;
      // limit the number of deletions in a single iteration.
      for (auto i = 0ul; i < kDeleteQueueWakeUpLoopThreshold && deleteQueue_.try_dequeue(it); ++i) {
        handlerBuckets_[it->bucketIndex].erase(it);
      }
    }

    if (periodicPollIntervalGetter_) {
      auto interval = periodicPollIntervalGetter_();
      if (interval != periodicPollInterval) {
        periodicPollInterval = interval;
        nextPoll = std::chrono::steady_clock::now() + periodicPollInterval;
      }
    }

    // Check after every batch, including when other fds keep epoll continuously ready.
    if (periodicPollInterval > Duration::zero() && std::chrono::steady_clock::now() >= nextPoll) {
      pollNextBucket();
      // This is a per-bucket delay. Do not catch up by scanning multiple buckets at once.
      nextPoll = std::chrono::steady_clock::now() + periodicPollInterval;
    }
  }

  XLOGF(INFO, "EventLoop::loop() stopped.");
}

void EventLoop::pollNextBucket() {
  std::vector<std::pair<HandlerWrapper *, std::shared_ptr<EventHandler>>> handlers;
  {
    auto lock = std::unique_lock(mutex_);
    auto &bucket = handlerBuckets_[nextPollBucket_];
    nextPollBucket_ = (nextPollBucket_ + 1) % kPeriodicPollBucketCount;
    handlers.reserve(bucket.size());
    for (auto &wrapper : bucket) {
      if (wrapper.periodicPoll.load(std::memory_order_acquire)) {
        if (auto handler = wrapper.handler.lock()) {
          handlers.emplace_back(&wrapper, std::move(handler));
        }
      }
    }
  }

  // Callbacks and shared_ptr destruction must run outside mutex_: either may remove
  // a handler. Wrappers remain alive until this thread next consumes deleteQueue_.
  for (auto &[wrapper, handler] : handlers) {
    if (wrapper->periodicPoll.load(std::memory_order_acquire)) {
      handler->handleEvents(0);
    }
  }
}

EventLoopPool::EventLoopPool(size_t numThreads)
    : eventLoops_(numThreads, nullptr) {
  for (auto &eventLoop : eventLoops_) {
    eventLoop = EventLoop::create();
  }
}

Result<Void> EventLoopPool::start(const std::string &threadName, Duration periodicPollInterval) {
  int idx = 0;
  for (auto &eventLoop : eventLoops_) {
    RETURN_AND_LOG_ON_ERROR(eventLoop->start(threadName + std::to_string(idx++), periodicPollInterval));
  }
  return Void{};
}

Result<Void> EventLoopPool::start(const std::string &threadName, EventLoop::IntervalGetter periodicPollIntervalGetter) {
  int idx = 0;
  for (auto &eventLoop : eventLoops_) {
    RETURN_AND_LOG_ON_ERROR(eventLoop->start(threadName + std::to_string(idx++), periodicPollIntervalGetter));
  }
  return Void{};
}

void EventLoopPool::stopAndJoin() {
  for (auto &eventLoop : eventLoops_) {
    eventLoop->stopAndJoin();
  }
}

Result<Void> EventLoopPool::add(const std::shared_ptr<EventLoop::EventHandler> &handler,
                                uint32_t interestEvents,
                                bool periodicPoll) {
  auto &eventLoop = eventLoops_[next_.fetch_add(1, std::memory_order_relaxed) % eventLoops_.size()];
  return eventLoop->add(handler, interestEvents, periodicPoll);
}

}  // namespace hf3fs::net
