#include <cerrno>
#include <chrono>
#include <future>
#include <gtest/gtest.h>
#include <thread>

#include "fuse/IoRingPoll.h"

namespace hf3fs::test {
TEST(IoRingPoll, RegistrationAndPartialConsumption) {
  fuse::IoRingPoll state;
  ASSERT_TRUE(state.attach());
  EXPECT_FALSE(state.attach());
  int available = 0, wakeups = 0;
  auto ready = [&] { return available != 0; };
  EXPECT_EQ(state.poll(
                [&] {
                  ++wakeups;
                  return 0;
                },
                ready),
            0);
  available = 3;
  state.publish();
  EXPECT_EQ(wakeups, 1);
  state.publish();
  EXPECT_EQ(wakeups, 1);
  EXPECT_EQ(state.poll(
                [&] {
                  ++wakeups;
                  return 0;
                },
                ready),
            POLLIN | POLLRDNORM);
  --available;
  EXPECT_EQ(state.poll({}, ready), POLLIN | POLLRDNORM);
  available = 0;
  EXPECT_EQ(state.poll({}, ready), 0);
  available = 1;
  state.publish();
  EXPECT_EQ(wakeups, 2);  // A status-only poll must retain the existing subscription.
}

TEST(IoRingPoll, AlreadyReadyAndRearm) {
  fuse::IoRingPoll state;
  ASSERT_TRUE(state.attach());
  state.publish();
  int wakeups = 0;
  EXPECT_NE(state.poll(
                [&] {
                  ++wakeups;
                  return 0;
                },
                [] { return true; }) &
                POLLIN,
            0);
  state.publish();
  EXPECT_EQ(wakeups, 1);
  EXPECT_EQ(state.poll(
                [&] {
                  ++wakeups;
                  return 0;
                },
                [] { return false; }),
            0);
  state.publish();
  EXPECT_EQ(wakeups, 2);
}

TEST(IoRingPoll, ReplacedAndClosedSubscriptionsReleaseResources) {
  fuse::IoRingPoll state;
  ASSERT_TRUE(state.attach());
  int live = 0;
  auto subscription = [&] {
    ++live;
    return std::shared_ptr<int>(new int(0), [&](int *p) {
      --live;
      delete p;
    });
  };
  state.poll([p = subscription()] { return 0; }, [] { return false; });
  EXPECT_EQ(live, 1);
  state.poll([p = subscription()] { return 0; }, [] { return false; });
  EXPECT_EQ(live, 1);
  state.publish();
  EXPECT_EQ(live, 0);
  state.poll([p = subscription()] { return 0; }, [] { return false; });
  state.detach();
  EXPECT_EQ(live, 0);
  EXPECT_TRUE(state.attach());
}

TEST(IoRingPoll, RemovalWakesPollerAndPreventsRebinding) {
  fuse::IoRingPoll state;
  ASSERT_TRUE(state.attach());
  int wakeups = 0;
  state.poll(
      [&] {
        ++wakeups;
        return 0;
      },
      [] { return false; });
  state.shutdown();
  EXPECT_EQ(wakeups, 1);
  EXPECT_EQ(state.poll({}, [] { return true; }), POLLHUP | POLLERR);
  state.detach();
  EXPECT_FALSE(state.attach());
  state.shutdown();
  EXPECT_EQ(wakeups, 1);
}

TEST(IoRingPoll, CallbackRunsOutsideStateLock) {
  fuse::IoRingPoll state;
  ASSERT_TRUE(state.attach());
  state.poll(
      [&] {
        state.detach();
        return 0;
      },
      [] { return false; });
  state.publish();
  EXPECT_TRUE(state.attach());
}

TEST(IoRingPoll, RegistrationRacesWithPublication) {
  fuse::IoRingPoll state;
  ASSERT_TRUE(state.attach());
  constexpr int count = 10000;
  std::atomic<int> phase{0}, completed{0}, published{0}, notified{0};
  std::thread publisher([&] {
    for (int i = 1; i <= count; ++i) {
      while (phase.load() < i) std::this_thread::yield();
      completed.store(i);
      state.publish();
      published.store(i);
    }
  });
  for (int i = 1; i <= count; ++i) {
    phase.store(i);
    auto events = state.poll(
        [&, i] {
          notified.store(i);
          return 0;
        },
        [&] { return completed.load() >= i; });
    while (published.load() < i) std::this_thread::yield();
    EXPECT_TRUE((events & POLLIN) || notified.load() == i) << "iteration " << i;
  }
  phase.store(count + 1);
  publisher.join();
}
TEST(IoRingPoll, FailedCallbackCannotRestoreReplacedSubscription) {
  fuse::IoRingPoll state;
  ASSERT_TRUE(state.attach());
  int wakeups = 0;
  state.poll(
      [&] {
        state.poll(
            [&] {
              ++wakeups;
              return 0;
            },
            [] { return false; });
        return -EIO;
      },
      [] { return false; });
  state.publish();
  state.publish();
  EXPECT_EQ(wakeups, 1);
}

TEST(IoRingPoll, ShutdownKeepsInFlightFailedSubscription) {
  fuse::IoRingPoll state;
  ASSERT_TRUE(state.attach());
  int calls = 0;
  state.poll(
      [&] {
        if (++calls == 1) {
          state.shutdown();
          return -EIO;
        }
        return 0;
      },
      [] { return false; });
  state.publish();
  EXPECT_EQ(state.poll({}, [] { return false; }), POLLHUP | POLLERR);
  state.publish();
  EXPECT_EQ(calls, 2);
}

TEST(IoRingPoll, SessionCloseStopsPersistentFailure) {
  auto session = std::make_shared<fuse::IoRingPollSession>();
  fuse::IoRingPoll state;
  ASSERT_TRUE(state.attach());
  std::atomic<int> calls{0};
  std::promise<void> retried;
  state.poll(session->subscribe([&] {
    if (++calls == 2) retried.set_value();
    return -EAGAIN;
  }),
             [] { return false; });
  state.publish();
  EXPECT_EQ(retried.get_future().wait_for(std::chrono::seconds(2)), std::future_status::ready);
  session->close();
  auto before = calls.load();
  state.publish();
  EXPECT_EQ(calls.load(), before);
}

TEST(IoRingPoll, DetachAndReplacementCancelQueuedNotification) {
  for (bool detach : {false, true}) {
    auto session = std::make_shared<fuse::IoRingPollSession>();
    fuse::IoRingPoll state;
    ASSERT_TRUE(state.attach());
    std::promise<void> released;
    auto resource = std::shared_ptr<int>(new int, [&](int *p) {
      delete p;
      released.set_value();
    });
    state.poll(session->subscribe([resource = std::move(resource)] { return -EAGAIN; }), [] { return false; });
    state.publish();
    if (detach)
      state.detach();
    else
      state.poll([] { return 0; }, [] { return false; });
    EXPECT_EQ(released.get_future().wait_for(std::chrono::seconds(2)), std::future_status::ready);
    session->close();
  }
}

TEST(IoRingPoll, SharedRetryWorkerDoesNotBlockOtherRings) {
  auto session = std::make_shared<fuse::IoRingPollSession>();
  fuse::IoRingPoll failing, recovering;
  ASSERT_TRUE(failing.attach());
  ASSERT_TRUE(recovering.attach());
  std::atomic<int> calls{0};
  std::promise<void> recovered;
  failing.poll(session->subscribe([] { return -EAGAIN; }), [] { return false; });
  recovering.poll(session->subscribe([&] {
    if (++calls == 1) return -EINTR;
    recovered.set_value();
    return 0;
  }),
                  [] { return false; });
  failing.publish();
  recovering.publish();
  EXPECT_EQ(recovered.get_future().wait_for(std::chrono::seconds(2)), std::future_status::ready);
  session->close();
  EXPECT_EQ(calls.load(), 2);
}

TEST(IoRingPoll, RetriesUseExponentialBackoff) {
  auto session = std::make_shared<fuse::IoRingPollSession>();
  fuse::IoRingPoll state;
  ASSERT_TRUE(state.attach());
  std::atomic<int> calls{0};
  std::promise<std::chrono::steady_clock::time_point> fourthCall;
  auto start = std::chrono::steady_clock::now();
  state.poll(session->subscribe([&] {
    if (++calls == 4) fourthCall.set_value(std::chrono::steady_clock::now());
    return -EAGAIN;
  }),
             [] { return false; });
  state.publish();
  auto fourth = fourthCall.get_future();
  ASSERT_EQ(fourth.wait_for(std::chrono::seconds(2)), std::future_status::ready);
  EXPECT_GE(fourth.get() - start, std::chrono::milliseconds(50));
  session->close();
}
}  // namespace hf3fs::test
