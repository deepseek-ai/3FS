#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <fcntl.h>
#include <folly/ScopeGuard.h>
#include <folly/experimental/symbolizer/SignalHandler.h>
#include <gtest/gtest.h>
#include <pthread.h>
#include <tuple>
#include <unistd.h>

#define FUSE_USE_VERSION 312
#include <fuse_lowlevel.h>

#include "common/app/Thread.h"
#include "fuse/FuseSessionLoop.h"

namespace hf3fs::fuse::tests {
namespace {

struct SessionIo {
  pthread_t mainThread = pthread_self();
  int signal = 0;
  int error = 0;
  std::atomic<bool> signaled = false;
};

ssize_t readRequest(int, void *, size_t, void *userdata) {
  auto &io = *static_cast<SessionIo *>(userdata);
  if (io.signal) {
    if (!io.signaled.exchange(true)) {
      if (pthread_kill(io.mainThread, io.signal) != 0) {
        _exit(2);
      }
    }
    errno = EINTR;
    return -1;
  }
  // The kernel reports ENODEV when a FUSE connection is unmounted.
  errno = io.error ? io.error : ENODEV;
  return -1;
}

void checkSessionLoop(bool singlethread, int signal, bool pending, int error = 0) {
  alarm(10);
  ASSERT_TRUE(Thread::blockInterruptSignals());
  folly::symbolizer::installFatalSignalHandler();
  struct sigaction oldTerm = {};
  ASSERT_EQ(sigaction(SIGTERM, nullptr, &oldTerm), 0);
  ASSERT_NE(oldTerm.sa_handler, SIG_DFL);
  ASSERT_NE(oldTerm.sa_handler, SIG_IGN);
  if (pending) {
    ASSERT_EQ(raise(signal), 0);
  }

  SessionIo io;
  io.signal = pending ? 0 : signal;
  io.error = error;
  char name[] = "test-fuse-shutdown";
  char *argv[] = {name};
  fuse_args args = FUSE_ARGS_INIT(1, argv);
  SCOPE_EXIT { fuse_opt_free_args(&args); };
  fuse_lowlevel_ops ops = {};
  auto *session = fuse_session_new(&args, &ops, sizeof(ops), &io);
  ASSERT_NE(session, nullptr);
  SCOPE_EXIT { fuse_session_destroy(session); };
  ASSERT_TRUE(installFuseSignalHandlers(session));
  SCOPE_EXIT { fuse_remove_signal_handlers(session); };

  fuse_custom_io customIo = {};
  customIo.read = readRequest;
  customIo.writev = [](int, iovec *, int, void *) -> ssize_t { return 0; };
  const int fd = open("/dev/null", O_RDWR | O_CLOEXEC);
  ASSERT_GE(fd, 0);
  ASSERT_EQ(fuse_session_custom_io(session, &customIo, fd), 0);
  auto *config = fuse_loop_cfg_create();
  ASSERT_NE(config, nullptr);
  SCOPE_EXIT { fuse_loop_cfg_destroy(config); };
  fuse_loop_cfg_set_clone_fd(config, 0);
  fuse_loop_cfg_set_max_threads(config, 1);

  EXPECT_EQ(runFuseSessionLoop(session, config, singlethread), error ? 1 : 0);
  EXPECT_FALSE(folly::symbolizer::fatalSignalReceived());
  if (signal && !pending) {
    EXPECT_TRUE(io.signaled.load());
  }

  // Returning to the caller must be safe even if systemd sends another stop
  // request while the mount and clients are being cleaned up.
  sigset_t mask;
  ASSERT_EQ(pthread_sigmask(SIG_SETMASK, nullptr, &mask), 0);
  EXPECT_EQ(sigismember(&mask, SIGINT), 1);
  EXPECT_EQ(sigismember(&mask, SIGTERM), 1);
  ASSERT_EQ(raise(SIGTERM), 0);
  ASSERT_EQ(raise(SIGINT), 0);
}

class FuseSessionLoopDeathTest : public ::testing::TestWithParam<std::tuple<bool, int, bool>> {};

TEST_P(FuseSessionLoopDeathTest, SignalRunsCleanupAndReturnsSuccess) {
  const auto [singlethread, signal, pending] = GetParam();
  ::testing::FLAGS_gtest_death_test_style = "threadsafe";
  ASSERT_EXIT(
      {
        checkSessionLoop(singlethread, signal, pending);
        _exit(::testing::Test::HasFailure() ? EXIT_FAILURE : EXIT_SUCCESS);
      },
      ::testing::ExitedWithCode(EXIT_SUCCESS),
      "");
}

INSTANTIATE_TEST_SUITE_P(Shutdown,
                         FuseSessionLoopDeathTest,
                         ::testing::Combine(::testing::Bool(), ::testing::Values(SIGTERM, SIGINT), ::testing::Bool()));

TEST(FuseSessionLoopResultDeathTest, HangupUnmountAndIoError) {
  ::testing::FLAGS_gtest_death_test_style = "threadsafe";
  for (bool singlethread : {false, true}) {
    for (int signal : {0, SIGHUP}) {
      for (int error : {0, EIO}) {
        if (signal && error) continue;
        ASSERT_EXIT(
            {
              checkSessionLoop(singlethread, signal, false, error);
              _exit(::testing::Test::HasFailure() ? EXIT_FAILURE : EXIT_SUCCESS);
            },
            ::testing::ExitedWithCode(EXIT_SUCCESS),
            "");
      }
    }
  }
}

}  // namespace
}  // namespace hf3fs::fuse::tests
