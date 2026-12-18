#include <chrono>
#include <cstdlib>
#include <fmt/chrono.h>
#include <folly/logging/LoggerDB.h>
#include <gtest/gtest.h>
#include <string>
#include <thread>

#include "common/logging/LogFormatter.h"

namespace hf3fs::test {
namespace {

std::string formatAt(std::chrono::system_clock::time_point time) {
  folly::LoggerDB logger(folly::LoggerDB::TESTING);
  folly::LogMessage message(logger.getCategory("test.formatter"),
                            folly::LogLevel::INFO,
                            time,
                            "exit.cc",
                            42,
                            "formatAt",
                            std::string("shutdown log"));
  logging::LogFormatter formatter;
  return formatter.formatMessage(message, message.getCategory());
}

std::string formatAt(int seconds) {
  return formatAt(std::chrono::system_clock::time_point(std::chrono::seconds(seconds)));
}

// The per-thread cache must produce the same local time a fresh localtime would, both on a
// hit within one second and when the second changes, including going backwards. The zone
// suffix is fixed by the process's first message, so it is not compared.
TEST(TestLogFormatter, CachedLocalTime) {
  using namespace std::chrono;
  const auto base = system_clock::time_point(seconds(1700000000));
  for (auto time : {base,
                    base + nanoseconds(123456789),
                    base + seconds(1),
                    base + seconds(1) + nanoseconds(999999999),
                    base,
                    base + hours(24 * 180) + nanoseconds(1)}) {
    const auto local = fmt::localtime(system_clock::to_time_t(time));
    const auto nsecs = duration_cast<nanoseconds>(time.time_since_epoch() % seconds(1)).count();
    const auto expected = fmt::format("[{:%FT%H:%M:%S}.{:09d}", local, nsecs);
    EXPECT_EQ(formatAt(time).substr(0, expected.size()), expected);
  }
}

TEST(TestLogFormatter, FormatsDuringThreadLocalDestruction) {
  std::string output;
  std::thread worker([&] {
    struct LogOnExit {
      std::string &output;
      ~LogOnExit() { output = formatAt(2); }
    };
    // Register this destructor before initializing the formatter's cache, so
    // it logs after the formatter's ordinary C++ TLS destructors would run.
    thread_local LogOnExit onExit{output};
    (void)formatAt(1);
  });
  worker.join();
  EXPECT_NE(output.find(":02.000000000"), std::string::npos);
  EXPECT_NE(output.find("exit.cc:42 INFO] shutdown log\n"), std::string::npos);
}

TEST(TestLogFormatterDeathTest, FormatsAfterMainThreadLocalDestruction) {
  ::testing::FLAGS_gtest_death_test_style = "threadsafe";
  EXPECT_EXIT(
      {
        if (std::atexit([] {
              auto output = formatAt(2);
              // Finish before unrelated global destructors run in this child.
              std::_Exit(output.find(":02.000000000") != std::string::npos &&
                                 output.find("exit.cc:42 INFO] shutdown log\n") != std::string::npos
                             ? EXIT_SUCCESS
                             : EXIT_FAILURE);
            }) != 0) {
          std::_Exit(EXIT_FAILURE);
        }
        (void)formatAt(1);
        // Unlike _Exit(), exit() runs the main thread's TLS destructors before
        // the registered callback. Advancing the timestamp forces a cache update.
        std::exit(EXIT_SUCCESS);
      },
      ::testing::ExitedWithCode(EXIT_SUCCESS),
      "");
}

}  // namespace
}  // namespace hf3fs::test
