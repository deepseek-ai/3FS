#include <bits/types/FILE.h>
#include <fcntl.h>
#include <fmt/core.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/GtestHelpers.h>
#include <folly/experimental/coro/Task.h>
#include <glog/logging.h>
#include <gtest/gtest.h>
#include <iterator>
#include <variant>
#include <vector>

#include "common/utils/Coroutine.h"
#include "common/utils/StatusCode.h"
#include "common/utils/UtcTime.h"
#include "fbs/meta/Common.h"
#include "meta/components/AclCache.h"
#include "meta/store/DirEntry.h"
#include "meta/store/Inode.h"
#include "meta/store/MetaStore.h"
#include "meta/store/PathResolve.h"
#include "tests/GtestHelpers.h"
#include "tests/meta/MetaTestBase.h"

namespace hf3fs::meta::server {

template <typename KV>
class TestMigration : public MetaTestBase<KV> {};

using KVTypes = MetaKVTypes;
TYPED_TEST_SUITE(TestMigration, KVTypes);

TYPED_TEST(TestMigration, Migration) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    config.mock_meta().set_test_random_layout_version(false);
    auto cluster = this->createMockCluster(config);
    auto &meta = cluster.meta().getOperator();
    auto layout = Layout::newEmpty(ChainTableId(1), 512 << 10, 4);

    auto create = co_await meta.create({SUPER_USER, PathAt("test-file"), {}, O_EXCL, p644});
    CO_ASSERT_OK(create);
    auto inode = create->stat;
    CO_ASSERT_EQ(inode.asFile().length, 0);
    CO_ASSERT_EQ(inode.asFile().layout.version, 0);
    CO_ASSERT_EQ(inode.asFile().secondaryLayout, std::nullopt);
    CO_ASSERT_EQ(inode.asFile().secondaryLayoutStatus, SecondaryLayoutStatus::INVALID);

    // open file with write
    auto session = MetaTestHelper::randomSession();
    CO_ASSERT_OK(co_await meta.open({SUPER_USER, PathAt("test-file"), session, O_WRONLY}));

    // file has write session, cannot start migration
    CO_ASSERT_ERROR(co_await meta.startMigration({SUPER_USER, inode.id, layout}), MetaCode::kMigrationFailed);

    // close file, can start migration
    CO_ASSERT_OK(co_await meta.close({SUPER_USER, inode.id, session, false, UtcClock::now(), {}}));
    CO_ASSERT_OK(co_await meta.startMigration({SUPER_USER, inode.id, layout}));
    READ_WRITE_TRANSACTION_NO_COMMIT({
      auto checkInode = (co_await Inode::load(*txn, inode.id)).then(checkMetaFound<Inode>);
      CO_ASSERT_OK(checkInode);
      CO_ASSERT_NE(checkInode->asFile().secondaryLayout, std::nullopt);
      CO_ASSERT_EQ(checkInode->asFile().layout.version, 0);
      CO_ASSERT_EQ(checkInode->asFile().secondaryLayout->version, 1);
      CO_ASSERT_EQ(checkInode->asFile().secondaryLayoutStatus, SecondaryLayoutStatus::MIGRATING);
    });

    // complete migration
    CO_ASSERT_OK(co_await meta.completeMigration({SUPER_USER, inode.id}));
    READ_WRITE_TRANSACTION_NO_COMMIT({
      auto checkInode = (co_await Inode::load(*txn, inode.id)).then(checkMetaFound<Inode>);
      CO_ASSERT_OK(checkInode);
      CO_ASSERT_NE(checkInode->asFile().secondaryLayout, std::nullopt);
      CO_ASSERT_EQ(checkInode->asFile().layout.version, 1);
      CO_ASSERT_EQ(checkInode->asFile().secondaryLayout->version, 0);
      CO_ASSERT_EQ(checkInode->asFile().secondaryLayoutStatus, SecondaryLayoutStatus::STALE);
    });

    // remove secondary layout
    CO_ASSERT_OK(co_await meta.removeSecondLayout({SUPER_USER, inode.id}));
    READ_WRITE_TRANSACTION_NO_COMMIT({
      auto checkInode = (co_await Inode::load(*txn, inode.id)).then(checkMetaFound<Inode>);
      CO_ASSERT_OK(checkInode);
      CO_ASSERT_EQ(checkInode->asFile().secondaryLayout, std::nullopt);
      CO_ASSERT_EQ(checkInode->asFile().layout.version, 1);
      CO_ASSERT_EQ(checkInode->asFile().secondaryLayoutStatus, SecondaryLayoutStatus::INVALID);
    });
  }());
}

}  // namespace hf3fs::meta::server