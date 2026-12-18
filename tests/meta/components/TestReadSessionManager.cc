#include <folly/experimental/coro/BlockingWait.h>
#include <gtest/gtest.h>
#include <map>
#include <optional>
#include <vector>

#include "common/kv/mem/MemKVEngine.h"
#include "meta/components/ReadSessionManager.h"
#include "meta_cache_directory/client/ReadSessions.h"
#include "tests/GtestHelpers.h"
#include "tests/meta/MonitorSamples.h"
#include "tests/meta_cache_directory/common/ControlTestHelpers.h"
#include "tests/meta_cache_directory/common/MemoryDirectory.h"
#include "tests/meta_cache_directory/common/ReadSessionTestHelpers.h"

namespace hf3fs::meta::server {
namespace {

using meta_cache_directory::ControlStore;
using meta_cache_directory::client::ControlView;
using meta_cache_directory::client::ReadSessionClient;
using meta_cache_directory::test::MemoryDirectory;

constexpr uint32_t kServed = 3;
constexpr uint32_t kBypassed = 4;

std::vector<InodeId> inodesOf(uint32_t shard, size_t count) {
  auto ids = meta_cache_directory::test::readSessionIdsOf(shard, count);
  return {ids.begin(), ids.end()};
}

class TestReadSessionManager : public ::testing::Test {
 protected:
  void SetUp() override {
    config_.set_enable(true);
    directory_.clock = [this] { return now_; };
    folly::coro::blockingWait([&]() -> CoTask<void> {
      CO_ASSERT_OK(co_await meta_cache_directory::activate(immediate_, directory_.descriptor));
      CO_ASSERT_OK(co_await view_.refresh());
    }());
  }

  Result<ReportReadSessionsRsp> report(std::vector<InodeId> inodes, UtcTime observedAt = UtcClock::now()) {
    ReportReadSessionsReq req;
    req.inodes = std::move(inodes);
    req.observedAt = observedAt;
    return folly::coro::blockingWait(manager_.report(req));
  }
  Result<QueryReadSessionsRsp> query(std::vector<InodeId> inodes) {
    QueryReadSessionsReq req;
    req.inodes = std::move(inodes);
    return folly::coro::blockingWait(manager_.query(req));
  }
  Result<ReadSessionManager::CheckResult> check(std::vector<InodeId> inodes) {
    return folly::coro::blockingWait(manager_.check(std::move(inodes)));
  }
  // Moves the directory clock past its collection window.
  void collect() { now_ += std::chrono::minutes(6); }

  ReadSessionConfig config_;
  kv::MemKVEngine engine_;
  // Transitions skip their safety waits; permits outlive the test.
  ControlStore immediate_ = ControlStore::forTesting(engine_);
  ControlStore store_ = ControlStore::forTesting(engine_, 1_h, 90_min);
  MemoryDirectory directory_{kServed};
  ControlView view_{store_};
  ReadSessionClient client_{directory_, view_};
  ReadSessionManager manager_{config_, &client_};
  // Whole seconds keep the expected values exact; receipts round up to seconds.
  BootTime now_ = std::chrono::floor<std::chrono::seconds>(BootClock::now());
};

TEST_F(TestReadSessionManager, ReportsRejectStaleFutureAndInvalidIds) {
  const CollectedSamples clearPrevious;
  const auto inodes = inodesOf(kServed, 1);
  ASSERT_ERROR(report(inodes, UtcClock::now() - 31_s), StatusCode::kInvalidArg);
  ASSERT_ERROR(report(inodes, UtcClock::now() + 6_s), StatusCode::kInvalidArg);
  EXPECT_EQ(CollectedSamples{}.byTag("meta_server.read_session_report_rejected"),
            (std::map<String, int64_t>{{"future", 1}, {"stale", 1}}));
  ASSERT_ERROR(report({InodeId(InodeId::normalMax().u64() + 1)}), StatusCode::kInvalidArg);
  ASSERT_OK(report({}));
  ASSERT_OK(report(inodes));
}

TEST_F(TestReadSessionManager, WithoutADirectoryClientNothingIsAnswered) {
  ReadSessionManager manager(config_, nullptr);
  ReportReadSessionsReq req;
  req.inodes = inodesOf(kServed, 1);
  req.observedAt = UtcClock::now();
  ASSERT_ERROR(folly::coro::blockingWait(manager.report(req)), MetaCode::kReadSessionNotReady);
  ASSERT_ERROR(folly::coro::blockingWait(manager.check(req.inodes)), MetaCode::kReadSessionNotReady);
}

TEST_F(TestReadSessionManager, OwnersAnswerAfterACompleteCollectionWindow) {
  const auto served = inodesOf(kServed, 2);
  const auto bypassed = inodesOf(kBypassed, 1);
  // A shard without a directory cannot protect anything, so its reports are skipped.
  ASSERT_OK(report({served[0], bypassed[0]}));

  // The instance has not collected for a full TTL: nothing is answered.
  ASSERT_ERROR(check({served[0], served[1]}), MetaCode::kReadSessionNotReady);
  EXPECT_EQ(directory_.readSessionQueries, 1);

  collect();
  ASSERT_OK(report({served[0]}));
  auto result = check({served[0], bypassed[0], served[1]});
  ASSERT_OK(result);
  EXPECT_EQ(
      result->states,
      (std::vector<std::optional<ReadSessionState>>{ReadSessionState::kHeld, std::nullopt, ReadSessionState::kIdle}));

  // Peers of the previous release need an answer for every inode.
  ASSERT_ERROR(query({served[0], bypassed[0]}), MetaCode::kReadSessionNotReady);
  auto answered = query({served[1], served[0]});
  ASSERT_OK(answered);
  EXPECT_EQ(answered->ttlSeconds, 360);
  // Held inodes report a full TTL, the most a reply of the previous release could carry.
  EXPECT_EQ(answered->remainingSeconds, (std::vector<uint32_t>{0, 360}));
}

TEST_F(TestReadSessionManager, TtlMismatchLeavesInodesUnanswered) {
  directory_.resetReadSessions(7_min);
  const auto served = inodesOf(kServed, 1);
  ASSERT_OK(report(served));
  now_ += std::chrono::minutes(7);
  ASSERT_ERROR(check(served), MetaCode::kInconsistent);
}

TEST_F(TestReadSessionManager, ReplacedInstanceRefusesStaleRouting) {
  const auto served = inodesOf(kServed, 1);
  ASSERT_OK(report(served));
  collect();
  ASSERT_OK(check(served));
  // The snapshot still names the retired identity until the next refresh.
  directory_.engine().rearm(kServed);
  ASSERT_ERROR(report(served), MetaCode::kReadSessionNotReady);
  ASSERT_ERROR(check(served), StatusCode::kInvalidArg);
}

}  // namespace
}  // namespace hf3fs::meta::server
