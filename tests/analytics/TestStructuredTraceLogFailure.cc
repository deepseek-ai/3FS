#include <boost/filesystem.hpp>
#include <chrono>
#include <fstream>
#include <future>
#include <mutex>
#include <stdexcept>
#include <string_view>
#include <unistd.h>

#include "analytics/SerdeObjectReader.h"
#include "analytics/StructuredTraceLog.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::analytics {
namespace {

using namespace std::chrono_literals;

// A blocked serializer owns a writer, making exhaustion and an in-flight flush
// reproducible without relying on slow filesystem operations.
struct SerializationGate {
  uint64_t value;
  std::promise<void> entered;
  std::promise<void> release;
  std::shared_future<void> released = release.get_future().share();
  std::once_flag once;

  void wait() {
    std::call_once(once, [&] {
      entered.set_value();
      released.wait();
    });
  }
};

struct TraceFailurePayload {
  SERDE_STRUCT_FIELD(value, uint64_t{});

 public:
  static inline SerializationGate *gate = nullptr;
  static inline bool failSerialization = false;

  std::string serdeToReadable() const {
    if (gate != nullptr && gate->value == value) gate->wait();
    if (failSerialization) throw std::runtime_error("injected trace serialization failure");
    return std::to_string(value);
  }

  static Result<TraceFailurePayload> serdeFromReadable(const std::string &value) {
    return TraceFailurePayload{.value = std::stoull(value)};
  }
};

struct FailureTraceMeta {
  SERDE_STRUCT_FIELD(timestamp, std::time_t{});
  SERDE_STRUCT_FIELD(hostname, String{});
};

struct FailureTraceRow {
  SERDE_STRUCT_FIELD(trace_meta, FailureTraceMeta{});
  SERDE_STRUCT_FIELD(_, TraceFailurePayload{});
};

using TraceLog = StructuredTraceLog<TraceFailurePayload>;

TraceLog::Config makeConfig(const Path &dir) {
  TraceLog::Config config;
  config.set_enabled(true);
  config.set_trace_file_dir(dir);
  config.set_max_num_writers(1);
  config.set_dump_interval(60_min);
  return config;
}

std::vector<uint64_t> readValues(const Path &dir) {
  std::vector<uint64_t> values;
  for (const auto &entry : boost::filesystem::recursive_directory_iterator(dir)) {
    if (entry.path().extension() != ".parquet") continue;
    auto reader = SerdeObjectReader<FailureTraceRow>::open(entry.path());
    EXPECT_NE(reader, nullptr);
    if (reader == nullptr) continue;
    FailureTraceRow row;
    while (*reader >> row) {
      if (row._.value != 0) values.push_back(row._.value);
    }
    EXPECT_TRUE(reader->ok());
  }
  std::sort(values.begin(), values.end());
  return values;
}

void makeBlockingFile(const Path &path) {
  std::ofstream file(path.string());
  ASSERT_TRUE(file.is_open());
  file << "not a directory";
}

// The broken implementation can block forever in append/open/close. Keep every
// scenario in a bounded child, including destruction and joins after assertions.
template <typename Fn>
void runBounded(Fn fn) {
  alarm(10);
  fn();
  _exit(::testing::Test::HasFailure() ? 1 : 0);
}

class TestStructuredTraceLogFailure : public ::testing::Test {
 protected:
  void SetUp() override {
    // Other analytics tests may have started worker threads. Re-exec the child
    // instead of inheriting their locks through fork.
    ::testing::FLAGS_gtest_death_test_style = "threadsafe";
  }
};

}  // namespace

TEST_F(TestStructuredTraceLogFailure, FailedOpenReleasesReservation) {
  EXPECT_EXIT((runBounded([] {
                folly::test::TemporaryDirectory temp;
                auto dir = temp.path() / "traces";
                makeBlockingFile(dir);
                auto config = makeConfig(dir);
                TraceLog log(config);
                EXPECT_FALSE(log.open());
                EXPECT_FALSE(log.open());

                boost::filesystem::remove(dir);
                ASSERT_OK(config.update(std::string_view{"enabled = true"}, true));
                ASSERT_TRUE(log.open());
                log.append(TraceFailurePayload{.value = 1});
                log.close();
                EXPECT_EQ(readValues(dir), (std::vector<uint64_t>{1}));
              })),
              ::testing::ExitedWithCode(0),
              "");
}

TEST_F(TestStructuredTraceLogFailure, FailedOpenCanClose) {
  EXPECT_EXIT((runBounded([] {
                folly::test::TemporaryDirectory temp;
                auto dir = temp.path() / "traces";
                makeBlockingFile(dir);
                auto config = makeConfig(dir);
                TraceLog log(config);
                EXPECT_FALSE(log.open());
                log.close();
              })),
              ::testing::ExitedWithCode(0),
              "");
}

TEST_F(TestStructuredTraceLogFailure, RotationFailureCanBeReenabled) {
  EXPECT_EXIT((runBounded([] {
                folly::test::TemporaryDirectory temp;
                auto dir = temp.path() / "traces";
                auto saved = temp.path() / "saved";
                auto config = makeConfig(dir);
                TraceLog log(config);
                ASSERT_TRUE(log.open());
                log.append(TraceFailurePayload{.value = 1});

                boost::filesystem::rename(dir, saved);
                makeBlockingFile(dir);
                log.flush(false);
                log.append(TraceFailurePayload{.value = 2});  // disabled after replacement fails

                boost::filesystem::remove(dir);
                ASSERT_OK(config.update(std::string_view{"enabled = true"}, true));
                log.append(TraceFailurePayload{.value = 3});
                log.close();
                EXPECT_EQ(readValues(saved), (std::vector<uint64_t>{1}));
                EXPECT_EQ(readValues(dir), (std::vector<uint64_t>{3}));
              })),
              ::testing::ExitedWithCode(0),
              "");
}

TEST_F(TestStructuredTraceLogFailure, SerializationFailureCanBeReenabled) {
  EXPECT_EXIT((runBounded([] {
                folly::test::TemporaryDirectory temp;
                auto dir = temp.path() / "traces";
                auto config = makeConfig(dir);
                TraceLog log(config);
                ASSERT_TRUE(log.open());
                TraceFailurePayload::failSerialization = true;
                log.append(TraceFailurePayload{.value = 1});
                TraceFailurePayload::failSerialization = false;
                boost::filesystem::rename(dir, temp.path() / "failed");

                ASSERT_OK(config.update(std::string_view{"enabled = true"}, true));
                log.append(TraceFailurePayload{.value = 2});
                log.close();
                EXPECT_EQ(readValues(dir), (std::vector<uint64_t>{2}));
              })),
              ::testing::ExitedWithCode(0),
              "");
}

TEST_F(TestStructuredTraceLogFailure, DisableWakesAppendWaiters) {
  EXPECT_EXIT(
      (runBounded([] {
        folly::test::TemporaryDirectory temp;
        auto config = makeConfig(temp.path() / "traces");
        TraceLog log(config);
        ASSERT_TRUE(log.open());
        SerializationGate gate{.value = 1};
        TraceFailurePayload::gate = &gate;
        auto entered = gate.entered.get_future();
        auto holder = std::async(std::launch::async, [&] { log.append(TraceFailurePayload{.value = 1}); });
        ASSERT_EQ(entered.wait_for(1s), std::future_status::ready);

        std::vector<std::future<void>> waiters;
        for (size_t i = 0; i < 4; ++i) {
          waiters.push_back(std::async(std::launch::async, [&] { log.append(TraceFailurePayload{.value = 2}); }));
        }
        for (auto &waiter : waiters) EXPECT_EQ(waiter.wait_for(20ms), std::future_status::timeout);
        auto disable = std::async(std::launch::async,
                                  [&] { EXPECT_TRUE(config.update(std::string_view{"enabled = false"}, true)); });
        for (auto &waiter : waiters) EXPECT_EQ(waiter.wait_for(1s), std::future_status::ready);
        // The disable-triggered flush must still wait for the borrowed writer.
        EXPECT_EQ(disable.wait_for(20ms), std::future_status::timeout);
        gate.release.set_value();
        holder.get();
        for (auto &waiter : waiters) waiter.get();
        disable.get();
        TraceFailurePayload::gate = nullptr;
        log.close();
        EXPECT_EQ(readValues(config.trace_file_dir()), (std::vector<uint64_t>{1}));
      })),
      ::testing::ExitedWithCode(0),
      "");
}

TEST_F(TestStructuredTraceLogFailure, RotationFailureWakesAppendWaiters) {
  EXPECT_EXIT(
      (runBounded([] {
        folly::test::TemporaryDirectory temp;
        auto dir = temp.path() / "traces";
        auto config = makeConfig(dir);
        TraceLog log(config);
        ASSERT_TRUE(log.open());
        log.append(TraceFailurePayload{.value = 1});
        boost::filesystem::rename(dir, temp.path() / "saved");
        makeBlockingFile(dir);

        SerializationGate gate{.value = 0};  // hold flush while it writes the trailing row
        TraceFailurePayload::gate = &gate;
        auto entered = gate.entered.get_future();
        log.flush(true);
        ASSERT_EQ(entered.wait_for(1s), std::future_status::ready);
        std::vector<std::future<void>> waiters;
        for (size_t i = 0; i < 4; ++i) {
          waiters.push_back(std::async(std::launch::async, [&] { log.append(TraceFailurePayload{.value = 2}); }));
        }
        for (auto &waiter : waiters) EXPECT_EQ(waiter.wait_for(20ms), std::future_status::timeout);
        gate.release.set_value();
        for (auto &waiter : waiters) {
          EXPECT_EQ(waiter.wait_for(1s), std::future_status::ready);
          waiter.get();
        }
        log.close();
        TraceFailurePayload::gate = nullptr;
        EXPECT_EQ(readValues(temp.path() / "saved"), (std::vector<uint64_t>{1}));
      })),
      ::testing::ExitedWithCode(0),
      "");
}

TEST_F(TestStructuredTraceLogFailure, WriterLimitShrinkAndGrow) {
  EXPECT_EXIT((runBounded([] {
                folly::test::TemporaryDirectory temp;
                auto config = makeConfig(temp.path() / "traces");
                config.set_max_num_writers(2);
                TraceLog log(config);
                ASSERT_TRUE(log.open());

                SerializationGate firstGate{.value = 1};
                TraceFailurePayload::gate = &firstGate;
                auto firstEntered = firstGate.entered.get_future();
                auto first = std::async(std::launch::async, [&] { log.append(TraceFailurePayload{.value = 1}); });
                ASSERT_EQ(firstEntered.wait_for(1s), std::future_status::ready);
                log.append(TraceFailurePayload{.value = 2});  // create the second writer
                auto shrink = std::async(std::launch::async, [&] {
                  EXPECT_TRUE(config.update(std::string_view{"max_num_writers = 1"}, true));
                });
                EXPECT_EQ(shrink.wait_for(100ms), std::future_status::timeout);
                firstGate.release.set_value();
                first.get();
                EXPECT_EQ(shrink.wait_for(1s), std::future_status::ready);
                shrink.get();

                SerializationGate secondGate{.value = 3};
                TraceFailurePayload::gate = &secondGate;
                auto secondEntered = secondGate.entered.get_future();
                auto third = std::async(std::launch::async, [&] { log.append(TraceFailurePayload{.value = 3}); });
                ASSERT_EQ(secondEntered.wait_for(1s), std::future_status::ready);
                auto fourth = std::async(std::launch::async, [&] { log.append(TraceFailurePayload{.value = 4}); });
                EXPECT_EQ(fourth.wait_for(100ms), std::future_status::timeout);
                EXPECT_TRUE(config.update(std::string_view{"max_num_writers = 2"}, true));
                // Increasing the limit must wake a waiter while the sole writer is held.
                EXPECT_EQ(fourth.wait_for(1s), std::future_status::ready);
                secondGate.release.set_value();
                third.get();
                fourth.get();
                TraceFailurePayload::gate = nullptr;
                log.close();
                EXPECT_EQ(readValues(config.trace_file_dir()), (std::vector<uint64_t>{1, 2, 3, 4}));
              })),
              ::testing::ExitedWithCode(0),
              "");
}

TEST_F(TestStructuredTraceLogFailure, CloseWaitsForOngoingFlush) {
  EXPECT_EXIT((runBounded([] {
                folly::test::TemporaryDirectory temp;
                auto config = makeConfig(temp.path() / "traces");
                TraceLog log(config);
                ASSERT_TRUE(log.open());
                log.append(TraceFailurePayload{.value = 1});
                SerializationGate gate{.value = 0};
                TraceFailurePayload::gate = &gate;
                auto entered = gate.entered.get_future();
                log.flush(true);
                ASSERT_EQ(entered.wait_for(1s), std::future_status::ready);

                auto close = std::async(std::launch::async, [&] { log.close(); });
                EXPECT_EQ(close.wait_for(100ms), std::future_status::timeout);
                gate.release.set_value();
                EXPECT_EQ(close.wait_for(1s), std::future_status::ready);
                close.get();
                TraceFailurePayload::gate = nullptr;
                // Files are readable immediately after close(), before the destructor.
                EXPECT_EQ(readValues(config.trace_file_dir()), (std::vector<uint64_t>{1}));
              })),
              ::testing::ExitedWithCode(0),
              "");
}

}  // namespace hf3fs::analytics
