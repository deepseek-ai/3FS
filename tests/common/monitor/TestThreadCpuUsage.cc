#include <atomic>
#include <chrono>
#include <folly/synchronization/Baton.h>
#include <folly/system/ThreadName.h>
#include <gtest/gtest.h>
#include <optional>
#include <string>
#include <sys/syscall.h>
#include <thread>
#include <unistd.h>
#include <vector>

#include "common/monitor/Monitor.h"
#include "common/monitor/Sample.h"
#include "common/monitor/ThreadCpuUsage.h"

namespace hf3fs::monitor::test {
namespace {

using namespace std::chrono_literals;

pid_t currentTid() { return static_cast<pid_t>(::syscall(SYS_gettid)); }

// A named thread that spins or sleeps until stopped.
class TestThread {
 public:
  TestThread(std::string name, bool busy)
      : thread_([this, name = std::move(name), busy] {
          folly::setThreadName(name);
          tid_ = currentTid();
          started_.post();
          while (!stop_.load(std::memory_order_relaxed)) {
            if (!busy) {
              std::this_thread::sleep_for(1ms);
            }
          }
        }) {
    started_.wait();
  }
  ~TestThread() {
    stop_ = true;
    thread_.join();
  }

  pid_t tid() const { return tid_; }

 private:
  std::atomic<bool> stop_{false};
  pid_t tid_ = 0;
  folly::Baton<> started_;
  std::thread thread_;
};

std::optional<std::string> tagValue(const Sample &sample, TagKey key) {
  auto it = sample.tags.find(std::string(tagName(key)));
  if (it == sample.tags.end()) {
    return std::nullopt;
  }
  return it->second;
}

const Sample *findThreadSample(const std::vector<Sample> &samples, pid_t tid) {
  for (const auto &sample : samples) {
    if (sample.name == "common.thread.cpu_usage" && tagValue(sample, TagKey::kTag) == std::to_string(tid)) {
      return &sample;
    }
  }
  return nullptr;
}

TEST(TestThreadCpuUsage, ReportsThreadsThatUsedCpu) {
  ThreadCpuBaseline baseline;
  TagSet hostTags{{TagKey::kHost, "host"}, {TagKey::kPod, "pod"}};
  TestThread busy("CpuTestBusy", true);
  TestThread idle("CpuTestIdle", false);

  // The first collection only takes the baseline.
  std::vector<Sample> samples;
  collectThreadCpuUsage(baseline, true, hostTags, samples);
  EXPECT_TRUE(samples.empty());

  std::this_thread::sleep_for(500ms);
  collectThreadCpuUsage(baseline, true, hostTags, samples);
  auto *sample = findThreadSample(samples, busy.tid());
  ASSERT_NE(sample, nullptr);
  ASSERT_TRUE(sample->isNumber());
  // A spinning thread uses up to one core; leave room for a loaded test machine.
  EXPECT_GT(sample->number(), 100);
  EXPECT_LE(sample->number(), 1100);
  EXPECT_EQ(tagValue(*sample, TagKey::kThread), "CpuTestBusy");
  EXPECT_EQ(tagValue(*sample, TagKey::kHost), "host");
  EXPECT_EQ(tagValue(*sample, TagKey::kPod), "pod");

  // Waking up every millisecond costs a few millicores at most.
  if (auto *idleSample = findThreadSample(samples, idle.tid())) {
    EXPECT_LT(idleSample->number(), 100);
  }
}

TEST(TestThreadCpuUsage, DisabledReportsNothingAndResetsBaseline) {
  ThreadCpuBaseline baseline;
  TestThread busy("CpuTestBusy", true);

  std::vector<Sample> samples;
  collectThreadCpuUsage(baseline, false, {}, samples);
  std::this_thread::sleep_for(100ms);
  collectThreadCpuUsage(baseline, false, {}, samples);
  EXPECT_TRUE(samples.empty());

  collectThreadCpuUsage(baseline, true, {}, samples);
  EXPECT_TRUE(samples.empty());

  // Disabling drops the baseline, so re-enabling starts over instead of averaging over the disabled period.
  collectThreadCpuUsage(baseline, false, {}, samples);
  std::this_thread::sleep_for(100ms);
  collectThreadCpuUsage(baseline, true, {}, samples);
  EXPECT_TRUE(samples.empty());

  std::this_thread::sleep_for(200ms);
  collectThreadCpuUsage(baseline, true, {}, samples);
  EXPECT_NE(findThreadSample(samples, busy.tid()), nullptr);
}

TEST(TestThreadCpuUsage, TwoMonitorInstancesStartWithDefaultConfig) {
  Monitor::Config config;
  auto first = Monitor::createMonitorInstance();
  auto second = Monitor::createMonitorInstance();
  ASSERT_TRUE(first->start(config));
  ASSERT_TRUE(second->start(config));
}

}  // namespace
}  // namespace hf3fs::monitor::test
