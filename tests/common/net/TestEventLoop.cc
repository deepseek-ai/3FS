#include <condition_variable>
#include <functional>
#include <future>
#include <gtest/gtest.h>
#include <set>
#include <sys/eventfd.h>
#include <thread>
#include <unordered_map>

#include "common/net/EventLoop.h"
#include "common/net/Network.h"
#include "common/utils/Duration.h"
#include "common/utils/FdWrapper.h"

namespace hf3fs::net::test {
namespace {

class PollHandler : public EventLoop::EventHandler {
 public:
  explicit PollHandler(int fd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC))
      : fd_(fd) {}

  int fd() const final { return fd_; }

  void handleEvents(uint32_t epollEvents) final {
    if (epollEvents == 0) {
      if (onPeriodicPoll) {
        onPeriodicPoll(*this);
      }
    } else {
      if (drainFd) {
        uint64_t value;
        EXPECT_EQ(::read(fd_, &value, sizeof(value)), sizeof(value));
      }
      if (onFdEvent) {
        onFdEvent(*this);
      }
    }
    {
      auto lock = std::unique_lock(mutex_);
      if (epollEvents == 0) {
        ++periodicCalls_;
      } else {
        ++fdCalls_;
      }
    }
    cv_.notify_all();
  }

  void signal() {
    uint64_t value = 1;
    ASSERT_EQ(::write(fd_, &value, sizeof(value)), sizeof(value));
  }

  bool waitFor(size_t periodicCalls, size_t fdCalls = 0, std::chrono::milliseconds timeout = 2s) {
    auto lock = std::unique_lock(mutex_);
    return cv_.wait_for(lock, timeout, [&] { return periodicCalls_ >= periodicCalls && fdCalls_ >= fdCalls; });
  }

  size_t periodicCalls() {
    auto lock = std::unique_lock(mutex_);
    return periodicCalls_;
  }

  size_t fdCalls() {
    auto lock = std::unique_lock(mutex_);
    return fdCalls_;
  }

  bool drainFd = true;
  std::function<void(PollHandler &)> onPeriodicPoll;
  std::function<void(PollHandler &)> onFdEvent;

 private:
  FdWrapper fd_;
  std::mutex mutex_;
  std::condition_variable cv_;
  size_t periodicCalls_ = 0;
  size_t fdCalls_ = 0;
};

class MutablePollInterval {
 public:
  explicit MutablePollInterval(Duration interval)
      : interval_(interval) {}

  Duration get() {
    auto lock = std::unique_lock(mutex_);
    if (std::this_thread::get_id() != creator_) {
      observedVersions_[std::this_thread::get_id()] = version_;
      cv_.notify_all();
    }
    return interval_;
  }

  size_t set(Duration interval) {
    auto lock = std::unique_lock(mutex_);
    interval_ = interval;
    return ++version_;
  }

  bool waitForVersion(size_t version, size_t numLoops = 1) {
    auto lock = std::unique_lock(mutex_);
    return cv_.wait_for(lock, 2s, [&] {
      size_t readers = 0;
      for (auto &[thread, observed] : observedVersions_) {
        readers += observed >= version;
      }
      return readers >= numLoops;
    });
  }

 private:
  const std::thread::id creator_ = std::this_thread::get_id();
  std::mutex mutex_;
  std::condition_variable cv_;
  Duration interval_;
  size_t version_ = 0;
  std::unordered_map<std::thread::id, size_t> observedVersions_;
};

void addPeriodicHandlers(const std::shared_ptr<EventLoop> &eventLoop,
                         const std::vector<std::shared_ptr<PollHandler>> &handlers) {
  // Register the whole group on the loop thread so polling cannot start midway through registration.
  auto setup = std::make_shared<PollHandler>();
  setup->onFdEvent = [eventLoop, handlers](PollHandler &) {
    for (auto &handler : handlers) {
      ASSERT_TRUE(eventLoop->add(handler, EPOLLIN | EPOLLET, true));
    }
  };
  ASSERT_TRUE(eventLoop->add(setup, EPOLLIN | EPOLLET));
  setup->signal();
  ASSERT_TRUE(setup->waitFor(0, 1));
  ASSERT_TRUE(eventLoop->remove(setup.get()));
}

TEST(TestEventLoop, Normal) {
  auto eventLoop = EventLoop::create();
  ASSERT_TRUE(eventLoop->start());
  eventLoop->stopAndJoin();
}

TEST(TestEventLoop, AddObject) {
  auto eventLoop = EventLoop::create();
  ASSERT_TRUE(eventLoop->start());

  class PipeReader : public EventLoop::EventHandler {
   public:
    PipeReader(int fd)
        : fd_(fd) {}

    int fd() const final { return fd_; }
    void handleEvents(uint32_t epollEvents) final {
      ASSERT_TRUE(epollEvents & EPOLLIN);
      uint32_t val;
      ASSERT_EQ(::read(fd_, &val, sizeof(val)), sizeof(val));
      val_ = val;
    }

    auto &val() const { return val_; }

   private:
    FdWrapper fd_;
    std::atomic<uint32_t> val_{0};
  };

  int p[2];
  ASSERT_EQ(::pipe(p), 0);
  auto pipeReader = std::make_shared<PipeReader>(p[0]);
  ASSERT_TRUE(eventLoop->add(pipeReader, EPOLLIN | EPOLLET));
  ASSERT_EQ(pipeReader->val().load(), 0);

  uint32_t val = rand();
  ASSERT_EQ(::write(p[1], &val, sizeof(val)), sizeof(val));
  while (pipeReader->val().load() == 0) {
    std::this_thread::sleep_for(10ms);
  }
  ASSERT_EQ(pipeReader->val().load(), val);

  ASSERT_TRUE(eventLoop->remove(pipeReader.get()));
  std::this_thread::sleep_for(10ms);
}

TEST(TestEventLoop, PeriodicPollWithoutNotifications) {
  auto eventLoop = EventLoop::create();
  ASSERT_TRUE(eventLoop->start("PeriodicPoll", 5_ms));

  auto periodic = std::make_shared<PollHandler>();
  auto normal = std::make_shared<PollHandler>();
  ASSERT_TRUE(eventLoop->add(periodic, EPOLLIN | EPOLLET, true));
  ASSERT_TRUE(eventLoop->add(normal, EPOLLIN | EPOLLET));
  ASSERT_TRUE(periodic->waitFor(3));
  EXPECT_EQ(normal->periodicCalls(), 0);
  EXPECT_EQ(normal->fdCalls(), 0);

  normal->signal();
  ASSERT_TRUE(normal->waitFor(0, 1));
  eventLoop->stopAndJoin();
  EXPECT_EQ(periodic->fdCalls(), 0);
  EXPECT_EQ(normal->periodicCalls(), 0);
}

TEST(TestEventLoop, PeriodicPollRotatesEightBucketsBetweenFdEvents) {
  auto eventLoop = EventLoop::create();
  ASSERT_TRUE(eventLoop->start("PeriodicPoll", 5_ms));

  struct State {
    size_t generation = 0;
    std::vector<std::pair<size_t, size_t>> polls;
  };
  auto state = std::make_shared<State>();
  auto marker = std::make_shared<PollHandler>();
  marker->onFdEvent = [state](PollHandler &) { ++state->generation; };
  ASSERT_TRUE(eventLoop->add(marker, EPOLLIN | EPOLLET));

  std::vector<std::shared_ptr<PollHandler>> handlers;
  for (size_t i = 0; i < 16; ++i) {
    auto handler = std::make_shared<PollHandler>();
    handler->onPeriodicPoll = [state, marker, i](PollHandler &) {
      state->polls.emplace_back(state->generation, i);
      marker->signal();
    };
    handlers.push_back(std::move(handler));
  }
  addPeriodicHandlers(eventLoop, handlers);
  for (auto &handler : handlers) {
    ASSERT_TRUE(handler->waitFor(2));
  }
  eventLoop->stopAndJoin();

  // The marker is handled between buckets. A whole-list scan would give every handler
  // the same generation, regardless of wall-clock scheduling or how long callbacks take.
  ASSERT_GE(state->polls.size(), 32);
  ASSERT_EQ(state->polls.size() % 2, 0);
  auto firstBucket = state->polls.front().second % 8;
  for (size_t i = 0; i < state->polls.size(); i += 2) {
    auto [generation, first] = state->polls[i];
    auto [nextGeneration, second] = state->polls[i + 1];
    EXPECT_EQ(generation, i / 2);
    EXPECT_EQ(nextGeneration, generation);
    EXPECT_NE(first, second);
    EXPECT_EQ(first % 8, second % 8);
    EXPECT_EQ(first % 8, (firstBucket + i / 2) % 8);
  }
}

TEST(TestEventLoop, ZeroIntervalDisablesPeriodicPoll) {
  auto eventLoop = EventLoop::create();
  ASSERT_TRUE(eventLoop->start("PeriodicPoll", Duration::zero()));

  auto handler = std::make_shared<PollHandler>();
  ASSERT_TRUE(eventLoop->add(handler, EPOLLIN | EPOLLET, true));
  handler->signal();
  ASSERT_TRUE(handler->waitFor(0, 1));
  EXPECT_FALSE(handler->waitFor(1, 0, 30ms));
  eventLoop->stopAndJoin();
  EXPECT_EQ(handler->periodicCalls(), 0);
}

TEST(TestEventLoop, PeriodicPollIntervalCanChangeWhileRunning) {
  auto eventLoop = EventLoop::create();
  auto interval = std::make_shared<MutablePollInterval>(Duration::zero());
  ASSERT_TRUE(eventLoop->start("PeriodicPoll", [interval] { return interval->get(); }));

  auto periodic = std::make_shared<PollHandler>();
  auto marker = std::make_shared<PollHandler>();
  ASSERT_TRUE(eventLoop->add(periodic, EPOLLIN | EPOLLET, true));
  ASSERT_TRUE(eventLoop->add(marker, EPOLLIN | EPOLLET));
  marker->signal();
  ASSERT_TRUE(marker->waitFor(0, 1));
  ASSERT_TRUE(interval->waitForVersion(0));
  EXPECT_FALSE(periodic->waitFor(1, 0, 30ms));

  // An idle loop must notice re-enabling even without a connection notification or explicit wakeup.
  auto version = interval->set(5_ms);
  ASSERT_TRUE(interval->waitForVersion(version));
  ASSERT_TRUE(periodic->waitFor(2));

  // Updates need not interrupt the current epoll wait. Wake it explicitly to observe the new interval.
  version = interval->set(10_s);
  ASSERT_TRUE(eventLoop->wakeUp());
  ASSERT_TRUE(interval->waitForVersion(version));
  marker->signal();
  ASSERT_TRUE(marker->waitFor(0, 2));
  auto calls = periodic->periodicCalls();
  EXPECT_FALSE(periodic->waitFor(calls + 1, 0, 80ms));

  version = interval->set(5_ms);
  ASSERT_TRUE(eventLoop->wakeUp());
  ASSERT_TRUE(interval->waitForVersion(version));
  ASSERT_TRUE(periodic->waitFor(calls + 2));

  version = interval->set(Duration::zero());
  ASSERT_TRUE(eventLoop->wakeUp());
  ASSERT_TRUE(interval->waitForVersion(version));
  // The marker crosses the boundary after the getter returned, so an earlier callback cannot race this assertion.
  marker->signal();
  ASSERT_TRUE(marker->waitFor(0, 3));
  calls = periodic->periodicCalls();
  EXPECT_FALSE(periodic->waitFor(calls + 1, 0, 80ms));

  version = interval->set(5_ms);
  ASSERT_TRUE(interval->waitForVersion(version));
  ASSERT_TRUE(periodic->waitFor(calls + 2));
  eventLoop->stopAndJoin();
  EXPECT_EQ(periodic->fdCalls(), 0);
}

TEST(TestEventLoop, PeriodicPollWhileAnotherFdStaysReady) {
  auto eventLoop = EventLoop::create();
  ASSERT_TRUE(eventLoop->start("PeriodicPoll", 5_ms));

  auto busy = std::make_shared<PollHandler>();
  busy->drainFd = false;
  // Level-triggered and never drained: epoll_wait must keep returning ready events.
  ASSERT_TRUE(eventLoop->add(busy, EPOLLIN));
  busy->signal();
  ASSERT_TRUE(busy->waitFor(0, 1));

  auto periodic = std::make_shared<PollHandler>();
  ASSERT_TRUE(eventLoop->add(periodic, EPOLLIN | EPOLLET, true));
  ASSERT_TRUE(periodic->waitFor(3));
  eventLoop->stopAndJoin();
  EXPECT_EQ(periodic->fdCalls(), 0);
  EXPECT_EQ(busy->periodicCalls(), 0);
}

TEST(TestEventLoop, PeriodicPollCanRemoveItself) {
  auto eventLoop = EventLoop::create();
  ASSERT_TRUE(eventLoop->start("PeriodicPoll", 5_ms));

  auto observer = std::make_shared<PollHandler>();
  ASSERT_TRUE(eventLoop->add(observer, EPOLLIN | EPOLLET, true));
  auto handler = std::make_shared<PollHandler>();
  handler->onPeriodicPoll = [loop = std::weak_ptr<EventLoop>(eventLoop)](PollHandler &self) {
    auto eventLoop = loop.lock();
    ASSERT_TRUE(eventLoop);
    EXPECT_TRUE(eventLoop->remove(&self));
  };
  ASSERT_TRUE(eventLoop->add(handler, EPOLLIN | EPOLLET, true));
  ASSERT_TRUE(handler->waitFor(1));
  ASSERT_TRUE(observer->waitFor(observer->periodicCalls() + 3));
  eventLoop->stopAndJoin();
  EXPECT_EQ(handler->periodicCalls(), 1);
}

TEST(TestEventLoop, RemoveStopsPeriodicPollAndReleasesHandler) {
  auto eventLoop = EventLoop::create();
  ASSERT_TRUE(eventLoop->start("PeriodicPoll", 5_ms));

  auto observer = std::make_shared<PollHandler>();
  ASSERT_TRUE(eventLoop->add(observer, EPOLLIN | EPOLLET, true));
  auto handler = std::make_shared<PollHandler>();
  ASSERT_TRUE(eventLoop->add(handler, EPOLLIN | EPOLLET, true));
  ASSERT_TRUE(handler->waitFor(1));
  ASSERT_TRUE(eventLoop->remove(handler.get()));

  // Wait for an in-progress callback to finish before checking that the count stays unchanged.
  ASSERT_TRUE(observer->waitFor(observer->periodicCalls() + 2));
  auto callsAfterRemoval = handler->periodicCalls();
  ASSERT_TRUE(observer->waitFor(observer->periodicCalls() + 3));
  EXPECT_EQ(handler->periodicCalls(), callsAfterRemoval);

  auto weak = std::weak_ptr<PollHandler>(handler);
  handler.reset();
  ASSERT_TRUE(observer->waitFor(observer->periodicCalls() + 2));
  EXPECT_TRUE(weak.expired());
}

TEST(TestEventLoop, PeriodicPollCanRemoveAnotherHandlerInTheSameRound) {
  auto eventLoop = EventLoop::create();
  ASSERT_TRUE(eventLoop->start("PeriodicPoll", 5_ms));

  auto victim = std::make_shared<PollHandler>();
  std::vector<std::shared_ptr<PollHandler>> handlers{victim};
  for (size_t i = 0; i < 7; ++i) {
    handlers.push_back(std::make_shared<PollHandler>());
  }
  auto callsAtRemoval = std::make_shared<size_t>(0);
  auto remover = std::make_shared<PollHandler>();
  remover->onPeriodicPoll = [loop = std::weak_ptr<EventLoop>(eventLoop), victim, callsAtRemoval](PollHandler &self) {
    if (self.periodicCalls() != 0) {
      return;
    }
    auto eventLoop = loop.lock();
    ASSERT_TRUE(eventLoop);
    *callsAtRemoval = victim->periodicCalls();
    EXPECT_TRUE(eventLoop->remove(victim.get()));
  };
  // The ninth handler shares the victim's bucket and precedes it in that bucket's snapshot.
  handlers.push_back(remover);
  addPeriodicHandlers(eventLoop, handlers);
  ASSERT_TRUE(remover->waitFor(3));
  eventLoop->stopAndJoin();
  EXPECT_EQ(victim->periodicCalls(), *callsAtRemoval);
}

TEST(TestEventLoop, ReaddedHandlerDoesNotRunFromOldPeriodicSnapshot) {
  auto eventLoop = EventLoop::create();
  ASSERT_TRUE(eventLoop->start("PeriodicPoll", 5_ms));

  auto victim = std::make_shared<PollHandler>();
  auto callsAtRemoval = std::make_shared<size_t>(0);
  auto marker = std::make_shared<PollHandler>();
  marker->onFdEvent = [victim, callsAtRemoval](PollHandler &) { EXPECT_EQ(victim->periodicCalls(), *callsAtRemoval); };
  ASSERT_TRUE(eventLoop->add(marker, EPOLLIN | EPOLLET));

  std::vector<std::shared_ptr<PollHandler>> handlers{victim};
  for (size_t i = 0; i < 7; ++i) {
    handlers.push_back(std::make_shared<PollHandler>());
  }
  auto remover = std::make_shared<PollHandler>();
  remover->onPeriodicPoll =
      [loop = std::weak_ptr<EventLoop>(eventLoop), victim, marker, callsAtRemoval](PollHandler &self) {
        if (self.periodicCalls() != 0) {
          return;
        }
        auto eventLoop = loop.lock();
        ASSERT_TRUE(eventLoop);
        *callsAtRemoval = victim->periodicCalls();
        ASSERT_TRUE(eventLoop->remove(victim.get()));
        ASSERT_TRUE(eventLoop->add(victim, EPOLLIN | EPOLLET, true));
        marker->signal();
      };
  handlers.push_back(remover);
  addPeriodicHandlers(eventLoop, handlers);
  ASSERT_TRUE(marker->waitFor(0, 1));
  ASSERT_TRUE(victim->waitFor(2));
  eventLoop->stopAndJoin();
  EXPECT_EQ(marker->fdCalls(), 1);
}

TEST(TestEventLoop, ConcurrentRemovalKeepsSnapshotAliveUntilCallbacksFinish) {
  auto eventLoop = EventLoop::create();
  ASSERT_TRUE(eventLoop->start("PeriodicPoll", 5_ms));

  auto entered = std::make_shared<std::promise<void>>();
  auto enteredFuture = entered->get_future();
  auto release = std::make_shared<std::promise<void>>();
  auto releaseFuture = release->get_future().share();
  auto blocker = std::make_shared<PollHandler>();
  blocker->onPeriodicPoll = [entered, releaseFuture](PollHandler &self) {
    if (self.periodicCalls() == 0) {
      entered->set_value();
      EXPECT_EQ(releaseFuture.wait_for(2s), std::future_status::ready);
    }
  };

  auto victim = std::make_shared<PollHandler>();
  std::vector<std::shared_ptr<PollHandler>> handlers{victim};
  for (size_t i = 0; i < 7; ++i) {
    handlers.push_back(std::make_shared<PollHandler>());
  }
  handlers.push_back(blocker);
  addPeriodicHandlers(eventLoop, handlers);
  ASSERT_EQ(enteredFuture.wait_for(2s), std::future_status::ready);
  ASSERT_TRUE(eventLoop->remove(victim.get()));
  auto weak = std::weak_ptr<PollHandler>(victim);
  victim.reset();
  handlers.front().reset();
  // The current bucket's snapshot still owns the removed handler while blocker is running.
  EXPECT_FALSE(weak.expired());
  release->set_value();
  ASSERT_TRUE(blocker->waitFor(2));
  EXPECT_TRUE(weak.expired());
  eventLoop->stopAndJoin();
}

TEST(TestEventLoop, PeriodicSnapshotCanReleaseHandlerWhoseDestructorRemovesItself) {
  auto eventLoop = EventLoop::create();
  ASSERT_TRUE(eventLoop->start("PeriodicPoll", 5_ms));

  class RemovingPollHandler final : public PollHandler {
   public:
    RemovingPollHandler(const std::shared_ptr<EventLoop> &eventLoop, std::shared_ptr<std::promise<void>> destroyed)
        : loop_(eventLoop),
          destroyed_(std::move(destroyed)) {}

    ~RemovingPollHandler() final {
      if (auto eventLoop = loop_.lock()) {
        EXPECT_TRUE(eventLoop->remove(this));
      }
      destroyed_->set_value();
    }

   private:
    std::weak_ptr<EventLoop> loop_;
    std::shared_ptr<std::promise<void>> destroyed_;
  };

  auto destroyed = std::make_shared<std::promise<void>>();
  auto destroyedFuture = destroyed->get_future();
  auto owner =
      std::make_shared<std::shared_ptr<PollHandler>>(std::make_shared<RemovingPollHandler>(eventLoop, destroyed));
  (*owner)->onPeriodicPoll = [owner](PollHandler &) { owner->reset(); };
  ASSERT_TRUE(eventLoop->add(*owner, EPOLLIN | EPOLLET, true));
  // The callback releases external ownership; snapshot destruction must call remove without holding the loop mutex.
  ASSERT_EQ(destroyedFuture.wait_for(2s), std::future_status::ready);
  eventLoop->stopAndJoin();
}

TEST(TestEventLoop, FailedRegistrationDoesNotEnablePeriodicPoll) {
  auto eventLoop = EventLoop::create();
  ASSERT_TRUE(eventLoop->start("PeriodicPoll", 5_ms));

  auto observer = std::make_shared<PollHandler>();
  ASSERT_TRUE(eventLoop->add(observer, EPOLLIN | EPOLLET, true));
  auto invalid = std::make_shared<PollHandler>(-1);
  ASSERT_FALSE(eventLoop->add(invalid, EPOLLIN | EPOLLET, true));
  ASSERT_TRUE(observer->waitFor(3));
  eventLoop->stopAndJoin();
  EXPECT_EQ(invalid->periodicCalls(), 0);
}

TEST(TestEventLoop, PoolAssignsHandlersToLoopsInTurn) {
  constexpr size_t kLoops = 4;
  std::vector<std::thread::id> threads(2 * kLoops);
  std::vector<std::shared_ptr<PollHandler>> handlers;
  EventLoopPool pool(kLoops);
  ASSERT_TRUE(pool.start("InTurn"));
  for (size_t i = 0; i < threads.size(); ++i) {
    auto handler = std::make_shared<PollHandler>();
    handler->onFdEvent = [&threads, i](PollHandler &) { threads[i] = std::this_thread::get_id(); };
    ASSERT_TRUE(pool.add(handler, EPOLLIN | EPOLLET));
    handlers.push_back(std::move(handler));
  }
  for (auto &handler : handlers) {
    handler->signal();
    ASSERT_TRUE(handler->waitFor(0, 1));
  }
  pool.stopAndJoin();

  // The first kLoops handlers each get their own loop; the next kLoops wrap around in the same order.
  EXPECT_EQ(std::set<std::thread::id>(threads.begin(), threads.begin() + kLoops).size(), kLoops);
  for (size_t i = kLoops; i < threads.size(); ++i) {
    EXPECT_EQ(threads[i], threads[i - kLoops]) << i;
  }
}

TEST(TestEventLoop, PoolForwardsPeriodicPollSettings) {
  EventLoopPool pool(2);
  ASSERT_TRUE(pool.start("PeriodicPoll", 5_ms));

  auto handler = std::make_shared<PollHandler>();
  ASSERT_TRUE(pool.add(handler, EPOLLIN | EPOLLET, true));
  ASSERT_TRUE(handler->waitFor(3));
  pool.stopAndJoin();
  EXPECT_EQ(handler->fdCalls(), 0);
}

TEST(TestEventLoop, PoolForwardsUpdatedPeriodicPollIntervalToEveryLoop) {
  auto interval = std::make_shared<MutablePollInterval>(Duration::zero());
  EventLoopPool pool(2);
  ASSERT_TRUE(pool.start("PeriodicPoll", [interval] { return interval->get(); }));

  auto handler = std::make_shared<PollHandler>();
  ASSERT_TRUE(pool.add(handler, EPOLLIN | EPOLLET, true));
  ASSERT_TRUE(interval->waitForVersion(0, 2));
  EXPECT_EQ(handler->periodicCalls(), 0);

  auto version = interval->set(5_ms);
  ASSERT_TRUE(interval->waitForVersion(version, 2));
  ASSERT_TRUE(handler->waitFor(2));
  version = interval->set(Duration::zero());
  ASSERT_TRUE(interval->waitForVersion(version, 2));
  pool.stopAndJoin();
  EXPECT_EQ(handler->fdCalls(), 0);
}

}  // namespace
}  // namespace hf3fs::net::test
