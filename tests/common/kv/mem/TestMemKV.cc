#include <folly/experimental/coro/BlockingWait.h>
#include <gtest/gtest.h>

#include "common/kv/mem/MemKV.h"
#include "common/kv/mem/MemTransaction.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::kv::mem {

struct MemKVTestAccess {
  static constexpr size_t maxWriteFences() { return MemKV::kMaxWriteFences; }
  static size_t writeFenceCount(const MemKV &mem) {
    std::shared_lock lock(mem.mutex_);
    return mem.writeFences_.size();
  }
  static int64_t prunedFenceVersion(const MemKV &mem) {
    std::shared_lock lock(mem.mutex_);
    return mem.prunedFenceVersion_;
  }
};

namespace {

class TestMemKV : public ::testing::Test {
 protected:
  Result<int64_t> commitFences(size_t count, std::string_view prefix = "unrelated/") {
    std::vector<std::pair<String, String>> ranges;
    ranges.reserve(count);
    for (size_t i = 0; i < count; ++i) {
      auto key = fmt::format("{}{}", prefix, i);
      ranges.emplace_back(key, TransactionHelper::keyAfter(key));
    }
    return mem_.commit(mem_.version(), {}, {}, {}, {}, std::move(ranges));
  }
  static constexpr size_t kLimit = MemKVTestAccess::maxWriteFences();
  MemKV mem_;
};

TEST_F(TestMemKV, LargeFenceBatchesStayBoundedAndProtectOldReaders) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    // Start with enough old fences that merely dropping a fixed half-window
    // after each large append would leave most of the oversized batch behind.
    CO_ASSERT_OK(commitFences(kLimit));
    for (int batch = 0; batch < 3; ++batch) {
      MemTransaction old(mem_);
      CO_ASSERT_OK(co_await old.addReadConflict("outside-the-fenced-ranges"));
      CO_ASSERT_OK(co_await old.set("old-write", "must-conflict"));
      auto committed = commitFences(3 * kLimit + 1);
      CO_ASSERT_OK(committed);
      EXPECT_LE(MemKVTestAccess::writeFenceCount(mem_), kLimit);
      EXPECT_EQ(MemKVTestAccess::prunedFenceVersion(mem_), *committed);
      // Some of this batch's fences had to be discarded; every transaction
      // older than that batch must now conflict, including unrelated readers.
      CO_ASSERT_ERROR(co_await old.commit(), TransactionCode::kConflict);
      MemTransaction fresh(mem_);
      CO_ASSERT_OK(co_await fresh.set("fresh-write", "ok"));
      CO_ASSERT_OK(co_await fresh.commit());
    }
  }());
}

TEST_F(TestMemKV, RestoreAfterFencePruningAllowsFreshWritesAndBackupTransactionReplay) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MemTransaction replay(mem_);
    CO_ASSERT_OK(co_await replay.addReadConflict("discarded/0"));
    CO_ASSERT_OK(co_await replay.set("replayed", "ok"));
    mem_.backup();
    // Match the backup/restore conflict checks: a transaction is committed,
    // rolled back, and then the same reads and writes commit again from the
    // restored read version (a committed transaction must be reset first).
    CO_ASSERT_OK(co_await replay.commit());
    CO_ASSERT_OK(commitFences(3 * kLimit, "discarded/"));
    EXPECT_GT(MemKVTestAccess::prunedFenceVersion(mem_), 0);
    mem_.restore();
    EXPECT_EQ(mem_.version(), 0);
    EXPECT_EQ(MemKVTestAccess::writeFenceCount(mem_), 0);
    auto rolledBack = mem_.get("replayed", mem_.version());
    CO_ASSERT_OK(rolledBack);
    CO_ASSERT_FALSE(rolledBack->has_value());

    // A frontier from the discarded future must not permanently reject all
    // commits at the restored version. The discarded fences must vanish too.
    MemTransaction again(mem_);  // reads at the restored version, like the replay
    MemTransaction fresh(mem_);
    CO_ASSERT_OK(co_await fresh.set("fresh", "ok"));
    CO_ASSERT_OK(co_await fresh.commit());
    auto replayVersion = co_await again.getReadVersion();
    CO_ASSERT_OK(replayVersion);
    EXPECT_EQ(*replayVersion, 0);
    CO_ASSERT_OK(co_await again.addReadConflict("discarded/0"));
    CO_ASSERT_OK(co_await again.set("replayed", "ok"));
    CO_ASSERT_OK(co_await again.commit());
  }());
}

TEST_F(TestMemKV, RestoreReinstatesFenceHistoryPrunedAfterBackup) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MemTransaction fenced(mem_), unrelated(mem_);
    CO_ASSERT_OK(co_await fenced.addReadConflict("preserved/0"));
    CO_ASSERT_OK(co_await fenced.set("fenced", "must-conflict"));
    CO_ASSERT_OK(co_await unrelated.addReadConflict("outside"));
    CO_ASSERT_OK(co_await unrelated.set("unrelated", "ok"));
    CO_ASSERT_OK(commitFences(1, "preserved/"));
    const auto savedVersion = mem_.version();
    mem_.backup();
    CO_ASSERT_OK(commitFences(3 * kLimit));
    EXPECT_GT(MemKVTestAccess::prunedFenceVersion(mem_), savedVersion);
    mem_.restore();
    EXPECT_EQ(mem_.version(), savedVersion);
    EXPECT_EQ(MemKVTestAccess::writeFenceCount(mem_), 1);
    EXPECT_EQ(MemKVTestAccess::prunedFenceVersion(mem_), 0);

    // Resetting the frontier without restoring the old fence would silently
    // accept this reader. Restoring an unnecessarily high frontier would
    // instead reject the unrelated transaction that was valid at the backup.
    CO_ASSERT_ERROR(co_await fenced.commit(), TransactionCode::kConflict);
    CO_ASSERT_OK(co_await unrelated.commit());
  }());
}

TEST_F(TestMemKV, RestoreKeepsThePrunedFrontierThatAlreadyExistedAtBackup) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MemTransaction old(mem_);
    CO_ASSERT_OK(co_await old.addReadConflict("outside"));
    CO_ASSERT_OK(co_await old.set("old", "must-conflict"));
    CO_ASSERT_OK(commitFences(kLimit + 1));
    const auto savedVersion = mem_.version();
    EXPECT_EQ(MemKVTestAccess::prunedFenceVersion(mem_), savedVersion);
    mem_.backup();
    CO_ASSERT_OK(commitFences(3 * kLimit));
    mem_.restore();
    EXPECT_EQ(MemKVTestAccess::prunedFenceVersion(mem_), savedVersion);

    // Fences discarded before backup remain unknown after restoring it;
    // clearing the frontier to zero would let this old transaction through.
    CO_ASSERT_ERROR(co_await old.commit(), TransactionCode::kConflict);
    MemTransaction fresh(mem_);
    CO_ASSERT_OK(co_await fresh.set("fresh", "ok"));
    CO_ASSERT_OK(co_await fresh.commit());
  }());
}

}  // namespace
}  // namespace hf3fs::kv::mem
