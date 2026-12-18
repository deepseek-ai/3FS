#include <folly/experimental/coro/BlockingWait.h>
#include <gtest/gtest.h>
#include <optional>
#include <thread>
#include <vector>

#include "common/kv/mem/MemKVEngine.h"
#include "meta_cache_directory/client/ReadSessions.h"
#include "tests/GtestHelpers.h"
#include "tests/meta_cache_directory/common/ControlTestHelpers.h"
#include "tests/meta_cache_directory/common/MemoryDirectory.h"
#include "tests/meta_cache_directory/common/ReadSessionTestHelpers.h"

namespace hf3fs::meta_cache_directory::test {
namespace {

using client::ControlView;
using client::ReadSessionClient;

using States = std::vector<std::optional<ReadSessionState>>;
constexpr auto kHeld = ReadSessionState::kHeld;
constexpr auto kIdle = ReadSessionState::kIdle;

class TestReadSessions : public ::testing::Test {
 protected:
  void SetUp() override {
    directory_.clock = [this] { return now_; };
    folly::coro::blockingWait([&]() -> CoTask<void> {
      for (auto shard : {3u, 4u}) CO_ASSERT_OK(co_await activate(immediate_, directory_.descriptorOf(shard)));
      CO_ASSERT_OK(co_await view_.refresh());
    }());
  }

  Result<Void> report(const std::vector<uint64_t> &ids) { return folly::coro::blockingWait(client_.report(ids)); }
  ReadSessionClient::Answers query(const std::vector<uint64_t> &ids, uint32_t ttl = 360) {
    return folly::coro::blockingWait(client_.query(ids, ttl));
  }

  kv::MemKVEngine engine_;
  ControlStore immediate_ = ControlStore::forTesting(engine_);
  ControlStore store_ = ControlStore::forTesting(engine_, 1_h, 90_min);
  AllShardsDirectory directory_;
  ControlView view_{store_};
  ReadSessionClient client_{directory_, view_};
  // Whole seconds keep the expected values exact; receipts round up to seconds.
  BootTime now_ = std::chrono::floor<std::chrono::seconds>(BootClock::now());
};

TEST_F(TestReadSessions, AnswersFollowEachShardOwnerAndKeepPositions) {
  const auto a = readSessionIdsOf(3, 2), b = readSessionIdsOf(4, 1), bypassed = readSessionIdsOf(5, 1);
  // Shard 5 has no directory: its reports are skipped, never failed.
  ASSERT_OK(report({a[0], bypassed[0], b[0]}));
  now_ += std::chrono::minutes(6);
  ASSERT_OK(report({b[0]}));

  auto answers = query({b[0], a[1], bypassed[0], a[0]});
  EXPECT_EQ(answers.states, (States{kHeld, kIdle, std::nullopt, kIdle}));
  ASSERT_TRUE(answers.firstError);
  EXPECT_EQ(answers.firstError->code(), MetaCode::kReadSessionNotReady);
  // One batch carries both served shards.
  EXPECT_EQ(directory_.readSessionQueries, 1);

  answers = query({a[0], b[0]});
  EXPECT_FALSE(answers.firstError);
  EXPECT_TRUE(query({}).states.empty());
}

TEST_F(TestReadSessions, UnavailableOrMismatchedDirectoriesAreNeverGuessed) {
  const auto a = readSessionIdsOf(3, 1);
  ASSERT_OK(report(a));
  now_ += std::chrono::minutes(6);

  auto answers = query(a, 420);
  EXPECT_EQ(answers.states, (States{std::nullopt}));
  ASSERT_TRUE(answers.firstError);
  EXPECT_EQ(answers.firstError->code(), MetaCode::kInconsistent);

  directory_.corruptReadSessionStates = true;
  answers = query(a);
  EXPECT_EQ(answers.states, (States{std::nullopt}));
  ASSERT_TRUE(answers.firstError);
  EXPECT_EQ(answers.firstError->code(), StatusCode::kDataCorruption);
  directory_.corruptReadSessionStates = false;

  directory_.unavailable = true;
  ASSERT_ERROR(report(a), MetaCode::kReadSessionNotReady);
  answers = query(a);
  EXPECT_EQ(answers.states, (States{std::nullopt}));
  ASSERT_TRUE(answers.firstError);
  EXPECT_EQ(answers.firstError->code(), RPCCode::kTimeout);
}

TEST_F(TestReadSessions, ExpiredControlSnapshotsStopRouting) {
  ControlStore shortLived = ControlStore::forTesting(engine_, 1_ms, 2_ms);
  ControlView view(shortLived);
  ReadSessionClient client(directory_, view);
  ASSERT_OK(folly::coro::blockingWait(view.refresh()));
  std::this_thread::sleep_for(std::chrono::milliseconds(5));
  const auto a = readSessionIdsOf(3, 1);
  ASSERT_ERROR(folly::coro::blockingWait(client.report(a)), MetaCode::kReadSessionNotReady);
  auto answers = folly::coro::blockingWait(client.query(a, 360));
  EXPECT_EQ(answers.states, (States{std::nullopt}));
}

}  // namespace
}  // namespace hf3fs::meta_cache_directory::test
