#include <gtest/gtest.h>

#include "client/blob_kv/maintenance/LeakSweep.h"

namespace hf3fs::testing {
namespace {

using namespace blob_kv;
using namespace blob_kv::maintenance;

const std::vector<flat::ChainId> kChains{flat::ChainId(10),
                                         flat::ChainId(20),
                                         flat::ChainId(30),
                                         flat::ChainId(40),
                                         flat::ChainId(50)};

TEST(BlobKvLeakSweep, ProgressIsAWatermarkAndAWindow) {
  LeakSweepProgress record;
  auto cursors = leakSweepCursors(record, kChains, 2);
  // Only the window (the first two unfinished chains) is scanned this step.
  EXPECT_TRUE(cursors[0].ready());
  EXPECT_TRUE(cursors[1].ready());
  for (size_t i = 2; i < cursors.size(); ++i) EXPECT_FALSE(cursors[i].ready());

  // The first chain finishes, the second stops halfway: the watermark moves past the first only.
  cursors[0].done = true;
  cursors[1].end = ChunkId(std::string("b"));
  const auto now = SteadyClock::now();
  EXPECT_TRUE(saveLeakSweepCursors(record, kChains, cursors, 2, now).empty());
  EXPECT_EQ(record.doneBelow, 20u);
  ASSERT_EQ(record.cursors.size(), 1);
  EXPECT_EQ(record.cursors[0].chainId, 20u);
  EXPECT_EQ(record.cursors[0].end, "b");

  // The next step resumes the second chain and opens the third.
  cursors = leakSweepCursors(record, kChains, 2);
  EXPECT_TRUE(cursors[0].done);
  ASSERT_TRUE(cursors[1].end);
  EXPECT_EQ(cursors[1].end->data(), "b");
  EXPECT_TRUE(cursors[2].ready());
  EXPECT_FALSE(cursors[3].ready());

  // A chain whose listing fails is skipped for this sweep instead of holding the window, also once its backoff has
  // passed by the end of a long step; a finished chain behind the watermark stays recorded so it is not swept again.
  cursors[1].retryAfter = now + std::chrono::nanoseconds(1);
  cursors[2].done = true;
  const auto skipped = saveLeakSweepCursors(record, kChains, cursors, 2, now);
  ASSERT_EQ(skipped.size(), 1);
  EXPECT_EQ(skipped[0], flat::ChainId(20));
  EXPECT_EQ(record.doneBelow, 40u);
  EXPECT_TRUE(record.cursors.empty());

  // However many chains there are, the record keeps at most the window.
  std::vector<flat::ChainId> many;
  for (uint32_t id = 1; id <= 10'000; ++id) many.emplace_back(id);
  LeakSweepProgress large;
  auto all = leakSweepCursors(large, many, 4);
  for (auto &cursor : all) {
    if (cursor.ready()) cursor.end = ChunkId(std::string("x"));
  }
  saveLeakSweepCursors(large, many, all, 4, now);
  EXPECT_EQ(large.cursors.size(), 4);
  EXPECT_EQ(large.doneBelow, 1u);

  // A completed sweep: every chain done.
  for (auto &cursor : cursors) cursor.done = true;
  saveLeakSweepCursors(record, kChains, cursors, 2, now);
  EXPECT_TRUE(scanComplete(cursors));
  EXPECT_TRUE(record.cursors.empty());
}

TEST(BlobKvLeakSweep, DueAfterTheClampedWait) {
  LeakSweepLoopConfig config;
  const int64_t dayUs = (1_d).asUs().count();
  const auto at = [](int64_t us) { return UtcTime::fromMicroseconds(us); };
  // Unread or never swept: at once.
  EXPECT_TRUE(shouldSweepLeaks(config, nullptr, at(0)));
  TableLeakSweepRecord record{.intervalUs = 7 * dayUs, .lastCompletedAtUs = 100 * dayUs};
  EXPECT_FALSE(shouldSweepLeaks(config, &record, at(107 * dayUs - 1)));
  EXPECT_TRUE(shouldSweepLeaks(config, &record, at(107 * dayUs)));
  // A sweep under way continues whatever the wait.
  record.current.startedAtUs = 101 * dayUs;
  EXPECT_TRUE(shouldSweepLeaks(config, &record, at(101 * dayUs)));
  record.current.startedAtUs = 0;
  // The stored wait follows hot updates of the bounds, and a lower bound above the upper one wins.
  ASSERT_TRUE(config.atomicallyUpdate(std::string_view("max_interval = \"2day\""), /*isHotUpdate=*/true));
  EXPECT_TRUE(shouldSweepLeaks(config, &record, at(102 * dayUs)));
  ASSERT_TRUE(config.atomicallyUpdate(std::string_view("min_interval = \"3day\""), /*isHotUpdate=*/true));
  EXPECT_FALSE(shouldSweepLeaks(config, &record, at(103 * dayUs - 1)));
  EXPECT_TRUE(shouldSweepLeaks(config, &record, at(103 * dayUs)));
}

TEST(BlobKvLeakSweep, SweepsStartAccumulateAndFinish) {
  LeakSweepLoopConfig config;
  const int64_t dayUs = (1_d).asUs().count();
  const auto at = [](int64_t us) { return UtcTime::fromMicroseconds(us); };

  // A table's first sweep starts at once and adapts leak_sweep.interval.
  auto record = startSweep(std::nullopt, config, at(10 * dayUs));
  EXPECT_EQ(record.intervalUs, 7 * dayUs);
  EXPECT_EQ(record.current.startedAtUs, 10 * dayUs);
  EXPECT_EQ(record.lastCompletedAtUs, 0);

  // Steps add up; a stored sweep under way continues where it is.
  record.current.doneBelow = 20;
  record.current.cursors = {{.chainId = 30, .end = "e"}};
  absorbStep(record.current, {.errors = 1, .entriesRetired = 1, .entriesChecked = 4'000});
  // A chunk whose Candidate changed under the pass kept no retirements: it counts like an error.
  absorbStep(record.current, {.conflicts = 1, .entriesChecked = 6'000});
  EXPECT_EQ(record.current.entries, 10'000u);
  EXPECT_EQ(record.current.retired, 1u);
  EXPECT_EQ(record.current.errors, 2u);
  const auto resumed = startSweep(record, config, at(11 * dayUs));
  EXPECT_EQ(resumed.current.startedAtUs, 10 * dayUs);
  EXPECT_EQ(resumed.current.doneBelow, 20u);
  EXPECT_EQ(resumed.current.cursors.size(), 1u);
  EXPECT_EQ(resumed.current.entries, 10'000u);

  // A sweep with errors keeps the wait; its result is kept and its progress cleared.
  EXPECT_EQ(finishSweep(record, config, at(12 * dayUs)), 7_d);
  EXPECT_EQ(record.intervalUs, 7 * dayUs);
  EXPECT_EQ(record.lastCompletedAtUs, 12 * dayUs);
  EXPECT_EQ(record.lastEntries, 10'000u);
  EXPECT_EQ(record.lastRetired, 1u);
  EXPECT_EQ(record.current.startedAtUs, 0);
  EXPECT_EQ(record.current.doneBelow, 0u);
  EXPECT_TRUE(record.current.cursors.empty());
  EXPECT_EQ(record.current.entries, 0u);
  EXPECT_EQ(record.current.retired, 0u);
  EXPECT_EQ(record.current.errors, 0u);
  EXPECT_FALSE(shouldSweepLeaks(config, &record, at(19 * dayUs - 1)));
  EXPECT_TRUE(shouldSweepLeaks(config, &record, at(19 * dayUs)));

  // The next sweep starts afresh and keeps the stored wait and last result; a clean one doubles the wait.
  record = startSweep(record, config, at(19 * dayUs));
  EXPECT_EQ(record.current.startedAtUs, 19 * dayUs);
  EXPECT_EQ(record.current.entries, 0u);
  EXPECT_EQ(record.lastEntries, 10'000u);
  absorbStep(record.current, {.entriesRetired = 1, .entriesChecked = 10'000});
  EXPECT_EQ(finishSweep(record, config, at(20 * dayUs)), 14_d);
  EXPECT_EQ(record.intervalUs, 14 * dayUs);
}

}  // namespace
}  // namespace hf3fs::testing
