#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/GtestHelpers.h>
#include <gtest/gtest.h>

#include "meta/store/FileSession.h"
#include "meta/store/Inode.h"
#include "tests/meta/MetaTestBase.h"

namespace hf3fs::meta::server {
namespace {

template <typename KV>
class TestFileSession : public MetaTestBase<KV> {
 protected:
  CoTask<void> checkOpenReclaimConflict(bool openFirst) {
    auto inode = MetaTestHelper::randomFile();
    auto session = FileSession::create(inode.id, MetaTestHelper::randomSession());
    auto initial = this->kvEngine()->createReadWriteTransaction();
    CO_ASSERT_OK(co_await inode.store(*initial));
    CO_ASSERT_OK(co_await initial->commit());

    // GC observes no session and stages inode removal before the open starts.
    auto reclaim = this->kvEngine()->createReadWriteTransaction();
    auto reclaimInode = co_await Inode::load(*reclaim, inode.id);
    CO_ASSERT_OK(reclaimInode);
    CO_ASSERT_TRUE(reclaimInode->has_value());
    auto exists = co_await FileSession::checkExists(*reclaim, inode.id);
    CO_ASSERT_OK(exists);
    CO_ASSERT_FALSE(exists->has_value());
    CO_ASSERT_OK(co_await (**reclaimInode).remove(*reclaim));

    auto open = this->kvEngine()->createReadWriteTransaction();
    auto openInode = co_await Inode::snapshotLoad(*open, inode.id);
    CO_ASSERT_OK(openInode);
    CO_ASSERT_TRUE(openInode->has_value());
    auto dirty = co_await session.storeForOpen(*open, **openInode);
    CO_ASSERT_OK(dirty);
    // An ordinary open writes only its session, so GC must protect the session range.
    CO_ASSERT_FALSE(*dirty);

    if (openFirst) {
      CO_ASSERT_OK(co_await open->commit());
      CO_ASSERT_ERROR(co_await reclaim->commit(), TransactionCode::kConflict);
    } else {
      CO_ASSERT_OK(co_await reclaim->commit());
      // storeForOpen also protects the inode read against an earlier reclamation.
      CO_ASSERT_ERROR(co_await open->commit(), TransactionCode::kConflict);
    }

    auto verify = this->kvEngine()->createReadonlyTransaction();
    auto finalInode = co_await Inode::snapshotLoad(*verify, inode.id);
    CO_ASSERT_OK(finalInode);
    CO_ASSERT_EQ(finalInode->has_value(), openFirst);
    auto finalSession = co_await FileSession::snapshotCheckExists(*verify, inode.id);
    CO_ASSERT_OK(finalSession);
    CO_ASSERT_EQ(finalSession->has_value(), openFirst);
    if (openFirst) {
      CO_ASSERT_EQ((**finalSession).sessionId, session.sessionId);
    }
  }
};

using KVTypes = ::testing::Types<mem::MemKV, fdb::DB>;
TYPED_TEST_SUITE(TestFileSession, KVTypes);

TYPED_TEST(TestFileSession, OpenPreventsConcurrentReclaim) {
  folly::coro::blockingWait(this->checkOpenReclaimConflict(true));
}

TYPED_TEST(TestFileSession, ReclaimPreventsConcurrentOpen) {
  folly::coro::blockingWait(this->checkOpenReclaimConflict(false));
}

}  // namespace
}  // namespace hf3fs::meta::server
