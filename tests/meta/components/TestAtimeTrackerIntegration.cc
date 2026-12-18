#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/GtestHelpers.h>
#include <folly/experimental/coro/Sleep.h>
#include <gtest/gtest.h>
#include <vector>

#include "common/kv/mem/MemKV.h"
#include "common/utils/Coroutine.h"
#include "common/utils/Duration.h"
#include "common/utils/UtcTime.h"
#include "fbs/meta/Common.h"
#include "fbs/meta/Service.h"
#include "meta/components/Distributor.h"
#include "meta/service/MetaOperator.h"
#include "meta/store/Inode.h"
#include "tests/GtestHelpers.h"
#include "tests/meta/MetaTestBase.h"

namespace hf3fs::meta::server {

template <typename KV>
class TestAtimeTrackerIntegration : public MetaTestBase<KV> {};

using KVTypes = ::testing::Types<kv::mem::MemKV>;
TYPED_TEST_SUITE(TestAtimeTrackerIntegration, KVTypes);

TYPED_TEST(TestAtimeTrackerIntegration, forwardToOwner) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    config.set_num_meta(3);
    config.mock_meta().atime().set_enable(true);
    config.mock_meta().atime().set_flush_min_count(1);
    config.mock_meta().atime().set_flush_max_delay(0_s);
    config.mock_meta().atime().set_check_interval(50_ms);
    config.mock_meta().atime().set_atime_granularity(1_s);
    config.mock_meta().atime().set_relatime_threshold(0_s);
    auto cluster = this->createMockCluster(config);

    auto &op = cluster.meta().getOperator();

    // Create files with old access times.
    std::vector<InodeId> inodeIds;
    for (int i = 0; i < 10; i++) {
      auto name = fmt::format("file{}", i);
      auto create = co_await op.create({SUPER_USER, PathAt(name), {}, O_EXCL, Permission(0644)});
      CO_ASSERT_OK(create);
      inodeIds.push_back(create->stat.id);
    }
    for (auto id : inodeIds) {
      READ_WRITE_TRANSACTION_OK({
        auto loadResult = co_await Inode::load(*txn, id);
        CO_ASSERT_OK(loadResult);
        CO_ASSERT_TRUE(loadResult->has_value());
        auto oldTime = UtcTime::fromSeconds(0);
        loadResult->value().atime = oldTime;
        loadResult->value().ctime = oldTime;
        loadResult->value().mtime = oldTime;
        CO_ASSERT_OK(co_await loadResult->value().store(*txn));
      });
    }

    // Send all inodes to one operator, even if it owns only a subset.
    // The server forwards each update to the corresponding owner.
    auto req = BatchUpdateAtimeReq(SUPER_USER, inodeIds);
    auto rsp = co_await op.batchUpdateAtime(std::move(req));
    CO_ASSERT_OK(rsp);

    // Wait for the flush (check_interval=50ms, flush_max_delay=0s).
    co_await folly::coro::sleep(std::chrono::milliseconds(200));

    // Verify that each inode's atime advanced.
    for (auto id : inodeIds) {
      READ_ONLY_TRANSACTION({
        auto loadResult = co_await Inode::snapshotLoad(*txn, id);
        CO_ASSERT_OK(loadResult);
        CO_ASSERT_TRUE(loadResult->has_value());
        auto &inode = loadResult->value();
        // Allow for one-second rounding and the time taken to flush the update.
        auto diff = UtcClock::now() - inode.atime;
        auto diffSec = std::chrono::duration_cast<std::chrono::seconds>(diff).count();
        CO_ASSERT_LT(diffSec, 5) << fmt::format("inode {} atime not updated", id);
      });
    }
  }());
}

TYPED_TEST(TestAtimeTrackerIntegration, dedup) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    config.set_num_meta(1);
    config.mock_meta().atime().set_enable(true);
    config.mock_meta().atime().set_flush_min_count(1);
    config.mock_meta().atime().set_flush_max_delay(0_s);
    config.mock_meta().atime().set_check_interval(50_ms);
    config.mock_meta().atime().set_atime_granularity(3600_s);
    config.mock_meta().atime().set_relatime_threshold(3600_s);
    auto cluster = this->createMockCluster(config);

    auto &op = cluster.meta().getOperator();

    auto create = co_await op.create({SUPER_USER, PathAt("testfile"), {}, O_EXCL, Permission(0644)});
    CO_ASSERT_OK(create);
    auto inodeId = create->stat.id;

    // Set atime, ctime, and mtime far in the past.
    READ_WRITE_TRANSACTION_OK({
      auto loadResult = co_await Inode::load(*txn, inodeId);
      CO_ASSERT_OK(loadResult);
      CO_ASSERT_TRUE(loadResult->has_value());
      auto oldTime = UtcTime::fromSeconds(0);
      loadResult->value().atime = oldTime;
      loadResult->value().ctime = oldTime;
      loadResult->value().mtime = oldTime;
      CO_ASSERT_OK(co_await loadResult->value().store(*txn));
    });

    // Send the first update.
    auto req1 = BatchUpdateAtimeReq(SUPER_USER, {inodeId});
    CO_ASSERT_OK(co_await op.batchUpdateAtime(std::move(req1)));

    co_await folly::coro::sleep(std::chrono::milliseconds(200));

    // Record atime after the first update.
    UtcTime firstAtime;
    READ_ONLY_TRANSACTION({
      auto loadResult = co_await Inode::snapshotLoad(*txn, inodeId);
      CO_ASSERT_OK(loadResult);
      CO_ASSERT_TRUE(loadResult->has_value());
      firstAtime = loadResult->value().atime;
    });

    // Resubmit the same inode to exercise deduplication.
    auto req2 = BatchUpdateAtimeReq(SUPER_USER, {inodeId});
    CO_ASSERT_OK(co_await op.batchUpdateAtime(std::move(req2)));

    co_await folly::coro::sleep(std::chrono::milliseconds(200));

    // Deduplication should leave atime unchanged.
    READ_ONLY_TRANSACTION({
      auto loadResult = co_await Inode::snapshotLoad(*txn, inodeId);
      CO_ASSERT_OK(loadResult);
      CO_ASSERT_TRUE(loadResult->has_value());
      CO_ASSERT_EQ(loadResult->value().atime, firstAtime);
    });
  }());
}

TYPED_TEST(TestAtimeTrackerIntegration, atimeGranularity) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    config.set_num_meta(1);
    config.mock_meta().atime().set_enable(true);
    config.mock_meta().atime().set_flush_min_count(1);
    config.mock_meta().atime().set_flush_max_delay(0_s);
    config.mock_meta().atime().set_check_interval(50_ms);
    config.mock_meta().atime().set_atime_granularity(3600_s);
    config.mock_meta().atime().set_relatime_threshold(0_s);
    auto cluster = this->createMockCluster(config);

    auto &op = cluster.meta().getOperator();

    auto create = co_await op.create({SUPER_USER, PathAt("testfile"), {}, O_EXCL, Permission(0644)});
    CO_ASSERT_OK(create);
    auto inodeId = create->stat.id;

    // Set atime, ctime, and mtime far enough in the past to trigger batchUpdateAtime.
    READ_WRITE_TRANSACTION_OK({
      auto loadResult = co_await Inode::load(*txn, inodeId);
      CO_ASSERT_OK(loadResult);
      CO_ASSERT_TRUE(loadResult->has_value());
      auto oldTime = UtcTime::fromSeconds(0);
      loadResult->value().atime = oldTime;
      loadResult->value().ctime = oldTime;
      loadResult->value().mtime = oldTime;
      CO_ASSERT_OK(co_await loadResult->value().store(*txn));
    });

    auto req = BatchUpdateAtimeReq(SUPER_USER, {inodeId});
    CO_ASSERT_OK(co_await op.batchUpdateAtime(std::move(req)));

    co_await folly::coro::sleep(std::chrono::milliseconds(200));

    // Verify that atime was rounded down to the hour.
    READ_ONLY_TRANSACTION({
      auto loadResult = co_await Inode::snapshotLoad(*txn, inodeId);
      CO_ASSERT_OK(loadResult);
      CO_ASSERT_TRUE(loadResult->has_value());
      auto atime = loadResult->value().atime;
      // The update should have moved atime past the epoch.
      CO_ASSERT_GT(atime.toSeconds(), 0);
      // Whole hours correspond to multiples of 3600 seconds.
      CO_ASSERT_EQ(atime.toSeconds() % 3600, 0) << "atime should be rounded to 1h granularity";
    });
  }());
}

}  // namespace hf3fs::meta::server
