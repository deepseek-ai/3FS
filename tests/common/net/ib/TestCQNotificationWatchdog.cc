#include <gtest/gtest.h>

#include "common/net/ib/CQNotificationWatchdog.h"

namespace hf3fs::net::test {
namespace {

TEST(TestCQNotificationWatchdog, RetiresAfterConsecutiveProductivePolls) {
  CQNotificationWatchdog watchdog;
  EXPECT_FALSE(watchdog.observe(3, false, true, true));
  EXPECT_FALSE(watchdog.observe(3, false, true, true));
  EXPECT_TRUE(watchdog.observe(3, false, true, true));
}

TEST(TestCQNotificationWatchdog, ConfigurableThreshold) {
  CQNotificationWatchdog watchdog;
  EXPECT_FALSE(watchdog.observe(2, false, true, true));
  EXPECT_TRUE(watchdog.observe(2, false, true, true));

  CQNotificationWatchdog five;
  for (int i = 0; i < 4; ++i) {
    EXPECT_FALSE(five.observe(5, false, true, true));
  }
  EXPECT_TRUE(five.observe(5, false, true, true));
}

TEST(TestCQNotificationWatchdog, LoweringThresholdUsesAccumulatedEvidence) {
  CQNotificationWatchdog watchdog;
  for (int i = 0; i < 4; ++i) {
    EXPECT_FALSE(watchdog.observe(8, false, true, true));
  }
  EXPECT_TRUE(watchdog.observe(3, false, true, true));
}

TEST(TestCQNotificationWatchdog, ConsumedEventResetsEvidence) {
  CQNotificationWatchdog watchdog;
  EXPECT_FALSE(watchdog.observe(3, false, true, true));
  EXPECT_FALSE(watchdog.observe(3, false, true, true));
  EXPECT_FALSE(watchdog.observe(3, true, true, true));
  // The two earlier polls are discarded: the count restarts from zero.
  EXPECT_FALSE(watchdog.observe(3, false, true, true));
  EXPECT_FALSE(watchdog.observe(3, false, true, true));
  EXPECT_TRUE(watchdog.observe(3, false, true, true));
}

TEST(TestCQNotificationWatchdog, EmptyPeriodicPollResetsEvidence) {
  CQNotificationWatchdog watchdog;
  EXPECT_FALSE(watchdog.observe(3, false, true, true));
  EXPECT_FALSE(watchdog.observe(3, false, true, true));
  EXPECT_FALSE(watchdog.observe(3, false, true, false));
  EXPECT_FALSE(watchdog.observe(3, false, true, true));
  EXPECT_FALSE(watchdog.observe(3, false, true, true));
  EXPECT_TRUE(watchdog.observe(3, false, true, true));
}

TEST(TestCQNotificationWatchdog, EpollCallbacksDoNotCountAsFallbackPolls) {
  CQNotificationWatchdog watchdog;
  for (int i = 0; i < 100; ++i) {
    EXPECT_FALSE(watchdog.observe(3, false, false, true));
  }
  EXPECT_FALSE(watchdog.observe(3, false, true, true));
  EXPECT_FALSE(watchdog.observe(3, false, true, true));
  EXPECT_TRUE(watchdog.observe(3, false, true, true));
}

TEST(TestCQNotificationWatchdog, ZeroAndOneDisableDetection) {
  CQNotificationWatchdog watchdog;
  for (int i = 0; i < 10; ++i) {
    EXPECT_FALSE(watchdog.observe(0, false, true, true));
    EXPECT_FALSE(watchdog.observe(1, false, true, true));
  }
}

TEST(TestCQNotificationWatchdog, DisabledAndReenabledStartsFresh) {
  CQNotificationWatchdog watchdog;
  EXPECT_FALSE(watchdog.observe(3, false, true, true));
  EXPECT_FALSE(watchdog.observe(3, false, true, true));
  EXPECT_FALSE(watchdog.observe(0, false, true, true));
  EXPECT_FALSE(watchdog.observe(3, false, true, true));
  EXPECT_FALSE(watchdog.observe(3, false, true, true));
  EXPECT_TRUE(watchdog.observe(3, false, true, true));
}

}  // namespace
}  // namespace hf3fs::net::test
