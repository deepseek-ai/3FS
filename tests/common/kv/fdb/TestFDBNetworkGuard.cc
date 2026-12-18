#include <atomic>
#include <cstdlib>
#include <gtest/gtest.h>

#include "fdb/FDBContext.h"

namespace hf3fs::kv::fdb {
namespace {
// Stopping the network is final, so each case runs in a re-executed child,
// whose main already holds the process guard.
class FDBNetworkGuardDeathTest : public ::testing::Test {
 protected:
  void SetUp() override { GTEST_FLAG_SET(death_test_style, "threadsafe"); }
};

std::atomic<bool> networkCompleted{false};

TEST_F(FDBNetworkGuardDeathTest, StopsAndJoinsTheNetwork) {
  EXPECT_EXIT(
      {
        auto context = FDBContext::create(FDBConfig{});
        if (fdb_add_network_thread_completion_hook([](void *) { networkCompleted = true; }, nullptr)) std::_Exit(2);
        // Releasing every context leaves the network running for later ones.
        context.reset();
        context = FDBContext::create(FDBConfig{});
        context.reset();
        if (networkCompleted) std::_Exit(3);
        FDBNetworkGuard::stop();
        // Static destruction no longer finds a running network thread.
        std::exit(networkCompleted ? 0 : 4);
      },
      ::testing::ExitedWithCode(0),
      "");
}

TEST_F(FDBNetworkGuardDeathTest, RejectsStopWithLiveContext) {
  EXPECT_DEATH(
      {
        auto context = FDBContext::create(FDBConfig{});
        FDBNetworkGuard::stop();
      },
      "1 live FDBContext");
}

TEST_F(FDBNetworkGuardDeathTest, RejectsContextAfterStop) {
  EXPECT_DEATH(
      {
        FDBNetworkGuard::stop();
        FDBContext::create(FDBConfig{});
      },
      "needs a live FDBNetworkGuard");
}

TEST_F(FDBNetworkGuardDeathTest, RejectsSecondGuard) { EXPECT_DEATH(FDBNetworkGuard{}, "only one FDBNetworkGuard"); }
}  // namespace
}  // namespace hf3fs::kv::fdb
