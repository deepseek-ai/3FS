#include <array>
#include <folly/experimental/coro/BlockingWait.h>
#include <gtest/gtest.h>

#include "common/kv/mem/MemKVEngine.h"
#include "meta_cache_directory/client/ControlView.h"
#include "meta_cache_directory/client/Writer.h"
#include "tests/GtestHelpers.h"
#include "tests/meta_cache_directory/common/ControlTestHelpers.h"
#include "tests/meta_cache_directory/common/MemoryDirectory.h"
#include "tests/meta_cache_directory/common/ShardMemory.h"

namespace hf3fs::meta_cache_directory {
namespace {

using client::ControlView;
using client::Writer;

class TestWriterSkipFences : public ::testing::Test {
 protected:
  void SetUp() override { GTEST_FLAG_SET(death_test_style, "threadsafe"); }
  Writer::Config unsafeConfig() {
    Writer::Config config;
    config.set_unsafe_skip_bypass_write_fences(true);
    return config;
  }
  kv::MemKVEngine engine_;
};

// Skipping the fences is exactly what the operator vouches for: an unregistered
// write prepared under BYPASS survives a later activation, while the fenced
// write path is rejected by it.
TEST_F(TestWriterSkipFences, BypassWritesDeclareNoFences) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto store = ControlStore::forTesting(engine_, 5_s, 10_s);
    auto immediate = ControlStore::forTesting(engine_);
    test::MemoryDirectory directory;
    directory.unavailable = true;  // BYPASS never contacts the directory
    ControlView view(store);
    CO_ASSERT_OK(co_await view.refresh());
    const auto config = unsafeConfig();
    Writer unsafe(directory, view, config);
    Writer fenced(directory, view);
    const std::array deps{inShard(Dependency::point("key"))};

    auto skipped = engine_.createReadWriteTransaction();
    CO_ASSERT_OK(co_await skipped->getReadVersion());
    CO_ASSERT_OK(co_await skipped->set("unittest.skip-fences.unsafe", "x"));
    auto skippedAttempt = co_await unsafe.prepare(*skipped, deps);
    CO_ASSERT_OK(skippedAttempt);
    EXPECT_TRUE(skippedAttempt->permitsValid());

    auto guarded = engine_.createReadWriteTransaction();
    CO_ASSERT_OK(co_await guarded->getReadVersion());
    CO_ASSERT_OK(co_await guarded->set("unittest.skip-fences.fenced", "x"));
    auto guardedAttempt = co_await fenced.prepare(*guarded, deps);
    CO_ASSERT_OK(guardedAttempt);

    CO_ASSERT_OK(co_await activate(immediate, directory.descriptor));

    auto committed = co_await skipped->commit();
    CO_ASSERT_OK(committed);
    EXPECT_EQ(co_await unsafe.complete(std::move(*skippedAttempt), *skipped, committed), CommitOutcome::Committed);
    auto rejected = co_await guarded->commit();
    CO_ASSERT_ERROR(rejected, TransactionCode::kConflict);
    EXPECT_EQ(co_await fenced.complete(std::move(*guardedAttempt), *guarded, rejected), CommitOutcome::NoEffect);
    EXPECT_EQ(directory.beginCalls, 0);

    co_await unsafe.stop();
    co_await fenced.stop();
  }());
}

// Skipping the fences leaves prepare() nothing to ask of the business
// transaction: no read version, no conflict. A canceled transaction, which
// refuses both, still prepares a BYPASS write; the fenced path needs them.
TEST_F(TestWriterSkipFences, SkippedFencesNeedNoReadVersion) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto store = ControlStore::forTesting(engine_, 5_s, 10_s);
    test::MemoryDirectory directory;
    directory.unavailable = true;
    ControlView view(store);
    CO_ASSERT_OK(co_await view.refresh());
    const auto config = unsafeConfig();
    Writer unsafe(directory, view, config);
    Writer fenced(directory, view);
    EXPECT_FALSE(unsafe.needsReadVersion());
    EXPECT_TRUE(fenced.needsReadVersion());
    const std::array deps{inShard(Dependency::point("key"))};

    auto skipped = engine_.createReadWriteTransaction();
    CO_ASSERT_OK(co_await skipped->cancel());
    auto skippedAttempt = co_await unsafe.prepare(*skipped, deps);
    CO_ASSERT_OK(skippedAttempt);
    EXPECT_TRUE(skippedAttempt->permitsValid());
    co_await unsafe.abandon(std::move(*skippedAttempt));

    auto guarded = engine_.createReadWriteTransaction();
    CO_ASSERT_OK(co_await guarded->cancel());
    CO_ASSERT_ERROR(co_await fenced.prepare(*guarded, deps), TransactionCode::kCanceled);
    EXPECT_EQ(directory.beginCalls, 0);

    co_await unsafe.stop();
    co_await fenced.stop();
  }());
}

TEST_F(TestWriterSkipFences, MissingPermitStaysRetryable) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto store = ControlStore::forTesting(engine_, 5_s, 10_s);
    test::MemoryDirectory directory;
    ControlView view(store);
    const auto config = unsafeConfig();
    Writer writer(directory, view, config);
    const std::array deps{inShard(Dependency::point("key"))};
    auto txn = engine_.createReadWriteTransaction();
    CO_ASSERT_ERROR(co_await writer.prepare(*txn, deps), TransactionCode::kRetryable);
    co_await writer.stop();
  }());
}

// A permit snapshot taken before the switch was turned on can still name a
// serving instance. Skipping the fences then would leave that registration to
// an activation it cannot conflict with, so the write path stops instead of
// waiting for the next refresh to notice.
TEST_F(TestWriterSkipFences, WritingToANonBypassShardIsFatal) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto store = ControlStore::forTesting(engine_, 5_s, 10_s);
    auto immediate = ControlStore::forTesting(engine_);
    test::MemoryDirectory directory;
    ControlView view(store);
    CO_ASSERT_OK(co_await activate(immediate, directory.descriptor));
    CO_ASSERT_OK(co_await view.refresh());
    const auto config = unsafeConfig();
    Writer writer(directory, view, config);
    const std::array deps{inShard(Dependency::point("key"))};
    EXPECT_DEATH(folly::coro::blockingWait([&]() -> CoTask<void> {
                   auto txn = engine_.createReadWriteTransaction();
                   (void)co_await writer.prepare(*txn, deps);
                 }()),
                 "unsafe_skip_bypass_write_fences is enabled but cache shard 0 is Active");
  }());
}

TEST_F(TestWriterSkipFences, RefreshObservingANonBypassShardIsFatal) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto store = ControlStore::forTesting(engine_, 5_s, 10_s);
    auto immediate = ControlStore::forTesting(engine_);
    const auto descriptor = test::fakeDescriptor(7);
    bool required = true;
    ControlView view(store);
    view.requireBypassWhen([&] { return required; });
    // No record at all is an implicit BYPASS.
    CO_ASSERT_OK(co_await view.refresh());

    CO_ASSERT_OK(co_await publishWriteOnly(immediate, descriptor));
    EXPECT_DEATH(folly::coro::blockingWait(view.refresh()), "cache shard 7 is WriteOnly");
    CO_ASSERT_OK(co_await immediate.activate(descriptor));
    EXPECT_DEATH(folly::coro::blockingWait(view.refresh()), "cache shard 7 is Active");

    // The check follows the switch on every refresh.
    required = false;
    CO_ASSERT_OK(co_await view.refresh());
    required = true;
    CO_ASSERT_OK(co_await immediate.retireUnconfirmed(descriptor));
    CO_ASSERT_OK(co_await view.refresh());
  }());
}

}  // namespace
}  // namespace hf3fs::meta_cache_directory
