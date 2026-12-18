#include <atomic>
#include <chrono>
#include <future>
#include <gtest/gtest.h>
#include <thread>

#include "fuse/FuseNotifier.h"

namespace hf3fs::test {
namespace {
using namespace std::chrono_literals;

TEST(FuseNotifier, CloseWithoutInitialization) {
  fuse::FuseNotifier notifier;
  int calls = 0;
  notifier.notify([&](fuse_session *) { ++calls; });
  notifier.close();
  notifier.close();
  notifier.notify([&](fuse_session *) { ++calls; });
  EXPECT_EQ(calls, 0);
}

TEST(FuseNotifier, CloseDrainsRepliesAndTheirNotificationTails) {
  fuse::FuseNotifier notifier;
  notifier.start(1);
  int sessionStorage = 0;
  auto *session = reinterpret_cast<fuse_session *>(&sessionStorage);
  notifier.setSession(session);

  std::promise<void> replied, resume, closing;
  auto resumed = resume.get_future();
  std::atomic<int> replies = 0, notifications = 0;
  notifier.add([&] {
    ++replies;
    replied.set_value();
    resumed.wait();
    notifier.notify([&](fuse_session *current) {
      EXPECT_EQ(current, session);
      ++notifications;
    });
  });
  // This accepted task owns another reply, even though its producer returned.
  notifier.add([&] { ++replies; });
  replied.get_future().wait();

  auto closed = std::async(std::launch::async, [&] {
    closing.set_value();
    notifier.close();
  });
  closing.get_future().wait();
  EXPECT_EQ(closed.wait_for(50ms), std::future_status::timeout);
  resume.set_value();
  closed.get();

  EXPECT_EQ(replies, 2);
  EXPECT_EQ(notifications, 1);
  notifier.notify([&](fuse_session *) { ++notifications; });
  EXPECT_EQ(notifications, 1);
}

TEST(FuseNotifier, CloseWaitsForDirectBackgroundNotifications) {
  fuse::FuseNotifier notifier;
  int sessionStorage = 0;
  notifier.setSession(reinterpret_cast<fuse_session *>(&sessionStorage));

  std::promise<void> entered, resume, closing;
  auto resumed = resume.get_future();
  auto notification = std::async(std::launch::async, [&] {
    notifier.notify([&](fuse_session *) {
      entered.set_value();
      resumed.wait();
    });
  });
  entered.get_future().wait();
  auto closed = std::async(std::launch::async, [&] {
    closing.set_value();
    notifier.close();
  });
  closing.get_future().wait();
  EXPECT_EQ(closed.wait_for(50ms), std::future_status::timeout);
  resume.set_value();
  notification.get();
  closed.get();

  notifier.notify([](fuse_session *) { ADD_FAILURE() << "notification after session detach"; });
}

TEST(FuseNotifier, ConcurrentCloseWaitsForTheSameDrain) {
  fuse::FuseNotifier notifier;
  notifier.start(1);
  std::promise<void> entered, resume, closing1, closing2;
  auto resumed = resume.get_future();
  notifier.add([&] {
    entered.set_value();
    resumed.wait();
  });
  entered.get_future().wait();
  auto close1 = std::async(std::launch::async, [&] {
    closing1.set_value();
    notifier.close();
  });
  auto close2 = std::async(std::launch::async, [&] {
    closing2.set_value();
    notifier.close();
  });
  closing1.get_future().wait();
  closing2.get_future().wait();
  EXPECT_EQ(close1.wait_for(50ms), std::future_status::timeout);
  EXPECT_EQ(close2.wait_for(50ms), std::future_status::timeout);
  resume.set_value();
  close1.get();
  close2.get();
}

}  // namespace
}  // namespace hf3fs::test
