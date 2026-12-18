#include <chrono>
#include <gtest/gtest.h>
#include <string>
#include <utility>

#include "monitor_collector/service/MonitorCollectorBatch.h"

namespace hf3fs::monitor {
namespace {

using namespace std::chrono_literals;

Sample counter(std::string name = "m", TagSet tags = {}) {
  Sample sample;
  sample.name = std::move(name);
  sample.tags = std::move(tags);
  sample.timestamp = UtcTime::fromMicroseconds(1'700'000'000'000'123);
  sample.value = int64_t{42};
  return sample;
}

TEST(MonitorCollectorBatch, CountsNativeStringLengthBoundaries) {
  MonitorCollectorBatch batch;
  auto first = counter(std::string(127, 'm'), {{TagKey::kTag, std::string(127, 'v')}});
  // Both strings need one byte for their VarUInt lengths.
  EXPECT_EQ(batch.bytesAfterAdding(first), 4 + 8 + 128 + 128);
  batch.add(std::move(first), MonitorCollectorBatch::Clock::now());
  EXPECT_EQ(batch.bytes, 268);

  auto second = counter(std::string(128, 'm'), {{TagKey::kTag, std::string(128, 'v')}});
  // Both strings now need two bytes for their VarUInt lengths.
  EXPECT_EQ(batch.bytesAfterAdding(second), 268 + 4 + 8 + 130 + 130);
  batch.add(std::move(second), MonitorCollectorBatch::Clock::now());
  EXPECT_EQ(batch.bytes, 540);
}

TEST(MonitorCollectorBatch, CountsMissingTagsAndBackfillsNewColumns) {
  MonitorCollectorBatch batch;
  const auto now = MonitorCollectorBatch::Clock::now();
  batch.add(counter("m", {{TagKey::kHost, "h"}}), now);
  EXPECT_EQ(batch.bytes, 16);

  // The tag column adds an empty string to the first row; the second row
  // has an empty host. The column payload is 2 * 14 + (2 + 1) + (1 + 3).
  auto second = counter("m", {{TagKey::kTag, "xy"}});
  EXPECT_EQ(batch.bytesAfterAdding(second), 35);
  batch.add(std::move(second), now);
  EXPECT_EQ(batch.bytes, 35);

  batch.add(counter("m", {{TagKey::kHost, "hh"}, {TagKey::kTag, "z"}}), now);
  EXPECT_EQ(batch.bytes, 54);
  batch.add(counter(), now);
  EXPECT_EQ(batch.bytes, 70);
}

TEST(MonitorCollectorBatch, CountsBothTablePayloadsAndPreservesSamples) {
  MonitorCollectorBatch counters;
  auto number = counter();
  const auto timestamp = number.timestamp;
  counters.add(std::move(number), MonitorCollectorBatch::Clock::now());
  EXPECT_EQ(counters.bytes, 4 + 2 + 8);
  EXPECT_EQ(counters.samples.front().timestamp, timestamp);
  EXPECT_EQ(counters.samples.front().number(), 42);

  MonitorCollectorBatch distributions;
  auto sample = counter();
  Distribution dist;
  dist.cnt = 2;
  dist.sum = 10;
  dist.min = 3;
  dist.max = 7;
  dist.p50 = 4;
  dist.p90 = 5;
  dist.p95 = 6;
  dist.p99 = 7;
  sample.value = dist;
  EXPECT_EQ(distributions.bytesAfterAdding(sample), 4 + 2 + 8 * 8);
  distributions.add(std::move(sample), MonitorCollectorBatch::Clock::now());
  EXPECT_EQ(distributions.bytes, 70);
  EXPECT_EQ(distributions.samples.front().timestamp, timestamp);
  const auto &stored = distributions.samples.front().dist();
  EXPECT_EQ(stored.cnt, dist.cnt);
  EXPECT_EQ(stored.sum, dist.sum);
  EXPECT_EQ(stored.min, dist.min);
  EXPECT_EQ(stored.max, dist.max);
  EXPECT_EQ(stored.p50, dist.p50);
  EXPECT_EQ(stored.p90, dist.p90);
  EXPECT_EQ(stored.p95, dist.p95);
  EXPECT_EQ(stored.p99, dist.p99);
}

TEST(MonitorCollectorBatch, PreviewLeavesAllStateUnchanged) {
  MonitorCollectorBatch batch;
  const auto now = MonitorCollectorBatch::Clock::now();
  batch.add(counter(), now);
  batch.rpcBatches = 7;

  const auto next = counter("m", {{TagKey::kTag, "x"}});
  EXPECT_EQ(batch.bytesAfterAdding(next), 31);
  EXPECT_EQ(batch.bytesAfterAdding(next), 31);
  EXPECT_EQ(batch.samples.size(), 1);
  EXPECT_EQ(batch.bytes, 14);
  EXPECT_EQ(batch.oldest, now);
  EXPECT_EQ(batch.rpcBatches, 7);

  // Previewing the tag must not add it to the eventual column union.
  batch.add(counter(), now + 1ms);
  EXPECT_EQ(batch.bytes, 28);
  EXPECT_EQ(batch.rpcBatches, 7);
}

TEST(MonitorCollectorBatch, TracksEarliestReceiptAcrossOutOfOrderArrivals) {
  MonitorCollectorBatch batch;
  const auto now = MonitorCollectorBatch::Clock::now();
  batch.add(counter(), now);
  batch.add(counter(), now + 1ms);
  EXPECT_EQ(batch.oldest, now);
  batch.add(counter(), now - 1ms);
  EXPECT_EQ(batch.oldest, now - 1ms);
  batch.add(counter(), now + 2ms);
  EXPECT_EQ(batch.oldest, now - 1ms);
}

TEST(MonitorCollectorBatch, ClearResetsColumnsCountersAndDeadline) {
  MonitorCollectorBatch batch;
  const auto now = MonitorCollectorBatch::Clock::now();
  batch.add(counter("m", {{TagKey::kHost, "host"}}), now);
  batch.rpcBatches = 3;
  batch.clear();
  EXPECT_TRUE(batch.samples.empty());
  EXPECT_EQ(batch.bytes, 0);
  EXPECT_EQ(batch.rpcBatches, 0);
  EXPECT_EQ(batch.oldest, MonitorCollectorBatch::Clock::time_point{});

  // The old host column must not contribute an empty string to the new batch.
  EXPECT_EQ(batch.bytesAfterAdding(counter()), 14);
  batch.add(counter(), now + 1ms);
  EXPECT_EQ(batch.bytes, 14);
  EXPECT_EQ(batch.oldest, now + 1ms);
}

}  // namespace
}  // namespace hf3fs::monitor
