#include <gtest/gtest.h>
#include <map>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "common/monitor/Monitor.h"
#include "common/utils/Result.h"
#include "common/utils/Status.h"
#include "fbs/meta/Utils.h"

namespace hf3fs::meta {
namespace {

// Every case runs with per-thread and with shared counting.
class TestMetaOperationRecorder : public ::testing::TestWithParam<bool> {};
INSTANTIATE_TEST_SUITE_P(PerThread, TestMetaOperationRecorder, ::testing::Bool());

using Tags = std::map<String, String>;

// Numeric samples recorded since the previous call, summed per name and tag
// set (host and pod removed). Collecting drains every recorder, so a test
// collects once and reads all its series from the result.
std::map<String, std::map<Tags, int64_t>> collect() {
  std::vector<monitor::Sample> samples;
  monitor::Monitor::getDefaultInstance().getCollector().collectAll(0, samples, false);
  std::map<String, std::map<Tags, int64_t>> values;
  for (const auto &sample : samples) {
    if (!sample.isNumber()) continue;
    auto tags = sample.tags.asMap();
    tags.erase("host");
    tags.erase("pod");
    values[sample.name][tags] += sample.number();
  }
  return values;
}

TEST_P(TestMetaOperationRecorder, TagsMatchOutcomeUserAndCode) {
  OperationRecorder recorder("test_meta_operation_recorder.tags", GetParam());
  {
    OperationRecorder::Guard guard(recorder, "alpha", flat::Uid(7));
    guard.setOutcome("hit");
    guard.finish(Result<Void>(Void{}));
  }
  {
    OperationRecorder::Guard guard(recorder, "alpha", flat::Uid(8));
    guard.finish(Status(StatusCode::kUnknown));
  }
  const auto code = std::to_string(StatusCode::kUnknown);
  auto samples = collect();
  EXPECT_EQ(samples["test_meta_operation_recorder.tags_total"],
            (std::map<Tags, int64_t>{{{{"instance", "alpha"}, {"uid", "7"}, {"tag", "hit"}}, 1},
                                     {{{"instance", "alpha"}, {"uid", "8"}}, 1}}));
  EXPECT_EQ(samples["test_meta_operation_recorder.tags_failed"],
            (std::map<Tags, int64_t>{{{{"instance", "alpha"}, {"uid", "8"}, {"statusCode", "Unknown"}}, 1}}));
  EXPECT_EQ(samples["test_meta_operation_recorder.tags_code"],
            (std::map<Tags, int64_t>{{{{"tag", "0"}, {"uid", "7"}}, 1}, {{{"tag", code}, {"uid", "8"}}, 1}}));
  // An idle running gauge may be omitted; it reads as zero.
  EXPECT_EQ((samples["test_meta_operation_recorder.tags_running"][{{"instance", "alpha"}}]), 0);
}

TEST_P(TestMetaOperationRecorder, FailuresKeepOutcomeAndCode) {
  OperationRecorder recorder("test_meta_operation_recorder.failed", GetParam());
  for (auto code : {MetaCode::kForwardFailed, MetaCode::kForwardFailed, MetaCode::kBusy}) {
    OperationRecorder::Guard guard(recorder, "epsilon", flat::Uid(3));
    guard.setOutcome("forwarded");
    guard.finish(Status(code));
  }
  {
    // Ends without finish(): a failure with code 0.
    OperationRecorder::Guard guard(recorder, "epsilon", flat::Uid(3));
  }
  {
    // Expected codes are not failures.
    OperationRecorder::Guard guard(recorder, "epsilon", flat::Uid(3));
    guard.finish(Status(MetaCode::kNotFound));
  }
  auto samples = collect();
  EXPECT_EQ(
      samples["test_meta_operation_recorder.failed_failed"],
      (std::map<Tags, int64_t>{
          {{{"instance", "epsilon"}, {"tag", "forwarded"}, {"uid", "3"}, {"statusCode", "Meta::ForwardFailed"}}, 2},
          {{{"instance", "epsilon"}, {"tag", "forwarded"}, {"uid", "3"}, {"statusCode", "Meta::Busy"}}, 1},
          {{{"instance", "epsilon"}, {"uid", "3"}, {"statusCode", "OK"}}, 1}}));
}

TEST_P(TestMetaOperationRecorder, GuardMayFinishOnAnotherThread) {
  OperationRecorder recorder("test_meta_operation_recorder.thread", GetParam());
  std::optional<OperationRecorder::Guard> guard;
  guard.emplace(recorder, "beta", flat::Uid(1));
  guard->setOutcome("miss");
  guard->finish(Result<Void>(Void{}));
  EXPECT_EQ((collect()["test_meta_operation_recorder.thread_running"][{{"instance", "beta"}}]), 1);
  std::thread([&] { guard.reset(); }).join();
  auto samples = collect();
  EXPECT_EQ((samples["test_meta_operation_recorder.thread_running"][{{"instance", "beta"}}]), 0);
  EXPECT_EQ(samples["test_meta_operation_recorder.thread_total"],
            (std::map<Tags, int64_t>{{{{"instance", "beta"}, {"uid", "1"}, {"tag", "miss"}}, 1}}));
}

TEST_P(TestMetaOperationRecorder, ManyUsersKeepEverySample) {
  OperationRecorder recorder("test_meta_operation_recorder.many", GetParam());
  constexpr int kUsers = 10000;
  for (int round = 0; round < 2; ++round) {
    for (int uid = 0; uid < kUsers; ++uid) {
      OperationRecorder::Guard guard(recorder, "gamma", flat::Uid(uid));
      guard.finish(Result<Void>(Void{}));
    }
  }
  auto samples = collect();
  const auto &total = samples["test_meta_operation_recorder.many_total"];
  ASSERT_EQ(total.size(), kUsers);
  for (const auto &[tags, value] : total) EXPECT_EQ(value, 2) << tags.at("uid");
  EXPECT_EQ((samples["test_meta_operation_recorder.many_running"][{{"instance", "gamma"}}]), 0);
  // Per-user series are not retained once reported.
  EXPECT_TRUE(collect()["test_meta_operation_recorder.many_total"].empty());
}

TEST_P(TestMetaOperationRecorder, UidKeepsItsSignedSpelling) {
  OperationRecorder recorder("test_meta_operation_recorder.uid", GetParam());
  {
    OperationRecorder::Guard guard(recorder, "delta", flat::Uid(uint32_t(-1)));
    guard.finish(Status(StatusCode::kUnknown));
  }
  const auto code = std::to_string(StatusCode::kUnknown);
  auto samples = collect();
  EXPECT_EQ(samples["test_meta_operation_recorder.uid_failed"],
            (std::map<Tags, int64_t>{{{{"instance", "delta"}, {"uid", "-1"}, {"statusCode", "Unknown"}}, 1}}));
  EXPECT_EQ(samples["test_meta_operation_recorder.uid_code"],
            (std::map<Tags, int64_t>{{{{"tag", code}, {"uid", "-1"}}, 1}}));
}

TEST_P(TestMetaOperationRecorder, ShortLivedThreadsKeepEverySample) {
  OperationRecorder recorder("test_meta_operation_recorder.threads", GetParam());
  constexpr int kThreads = 64;
  // A client may create and retire threads at any time; each thread exits
  // before the samples are collected.
  std::vector<std::thread> threads;
  for (int t = 0; t < kThreads; ++t) {
    threads.emplace_back([&recorder, t] {
      OperationRecorder::Guard guard(recorder, t % 2 ? "odd" : "even", flat::Uid(t));
      guard.setOutcome("hit");
      guard.finish(Result<Void>(Void{}));
    });
  }
  for (auto &thread : threads) thread.join();
  auto samples = collect();
  std::map<Tags, int64_t> expected;
  for (int t = 0; t < kThreads; ++t) {
    expected[{{"instance", t % 2 ? "odd" : "even"}, {"uid", std::to_string(t)}, {"tag", "hit"}}] = 1;
  }
  EXPECT_EQ(samples["test_meta_operation_recorder.threads_total"], expected);
  EXPECT_EQ((samples["test_meta_operation_recorder.threads_running"][{{"instance", "odd"}}]), 0);
  EXPECT_EQ((samples["test_meta_operation_recorder.threads_running"][{{"instance", "even"}}]), 0);
}

}  // namespace
}  // namespace hf3fs::meta
