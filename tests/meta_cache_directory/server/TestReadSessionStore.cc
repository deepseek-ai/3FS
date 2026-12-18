#include <gtest/gtest.h>
#include <vector>

#include "meta_cache_directory/server/ReadSessionStore.h"
#include "tests/GtestHelpers.h"
#include "tests/meta_cache_directory/common/ReadSessionTestHelpers.h"

namespace hf3fs::meta_cache_directory::server {
namespace {

using test::readSessionIdsOf;

constexpr uint32_t kShard = 5;

constexpr auto kHeld = ReadSessionState::kHeld;
constexpr auto kIdle = ReadSessionState::kIdle;
using States = std::vector<ReadSessionState>;

class TestReadSessionStore : public ::testing::Test {
 protected:
  // Whole seconds keep the expected values exact; receipts round up to seconds.
  BootTime at(std::chrono::milliseconds offset) const { return base_ + offset; }
  BootTime at(int seconds) const { return at(std::chrono::seconds(seconds)); }
  States states(std::span<const uint64_t> ids, BootTime now, const Uuid *instance = nullptr) {
    auto reply = store_.query(kShard, instance ? *instance : instance_, ids, now);
    EXPECT_TRUE(reply) << (reply ? "" : reply.error().describe());
    if (!reply) return {};
    EXPECT_EQ(reply->ttlSeconds, 360);
    return reply->states;
  }

  const BootTime base_ = std::chrono::floor<std::chrono::seconds>(BootClock::now());
  const Uuid instance_ = Uuid::random();
  ReadSessionStore store_{{kShard}, 6_min};
};

TEST_F(TestReadSessionStore, QueriesWaitForAFullCollectionWindow) {
  const auto ids = readSessionIdsOf(kShard, 2);
  ASSERT_OK(store_.report(kShard, instance_, std::span(ids).first(1), at(0)));
  ASSERT_ERROR(store_.query(kShard, instance_, ids, at(359)), MetaCode::kReadSessionNotReady);
  EXPECT_EQ(states(ids, at(360)), (States{kIdle, kIdle}));

  ASSERT_OK(store_.report(kShard, instance_, std::span(ids).first(1), at(360)));
  EXPECT_EQ(states(ids, at(360)), (States{kHeld, kIdle}));
  EXPECT_EQ(states(ids, at(719)), (States{kHeld, kIdle}));
  EXPECT_EQ(states(ids, at(720)), (States{kIdle, kIdle}));
}

TEST_F(TestReadSessionStore, ReceiptTimesRoundUpSoProtectionNeverEndsEarly) {
  const auto ids = readSessionIdsOf(kShard, 1);
  ASSERT_OK(store_.report(kShard, instance_, ids, at(std::chrono::milliseconds(100))));
  EXPECT_EQ(states(ids, at(std::chrono::milliseconds(360'900))), (States{kHeld}));
  EXPECT_EQ(states(ids, at(361)), (States{kIdle}));
  EXPECT_EQ(store_.sweep(at(std::chrono::milliseconds(360'900))).entries, 1);
  EXPECT_EQ(store_.sweep(at(361)).entries, 0);
}

TEST_F(TestReadSessionStore, NewerReportsWinRegardlessOfArrivalOrder) {
  const auto ids = readSessionIdsOf(kShard, 2);
  ASSERT_OK(store_.report(kShard, instance_, ids, at(0)));
  ASSERT_OK(store_.report(kShard, instance_, std::span(ids).first(1), at(400)));
  ASSERT_OK(store_.report(kShard, instance_, ids, at(380)));
  EXPECT_EQ(states(ids, at(739)), (States{kHeld, kHeld}));
  // The older report arriving last did not move the first inode's stamp back to 380.
  EXPECT_EQ(states(ids, at(740)), (States{kHeld, kIdle}));
  EXPECT_EQ(states(ids, at(760)), (States{kIdle, kIdle}));
  // A query can sample its clock before a newer report takes the stripe lock.
  EXPECT_EQ(states(std::span(ids).first(1), at(399)), (States{kHeld}));
}

TEST_F(TestReadSessionStore, AnotherInstanceRestartsTheWindowButKeepsEvidence) {
  const auto ids = readSessionIdsOf(kShard, 1);
  ASSERT_OK(store_.report(kShard, instance_, ids, at(0)));
  ASSERT_OK(store_.query(kShard, instance_, ids, at(360)));
  const auto next = Uuid::random();
  ASSERT_ERROR(store_.query(kShard, next, ids, at(361)), MetaCode::kReadSessionNotReady);
  ASSERT_OK(store_.report(kShard, next, ids, at(600)));
  // The table survives the instance change.
  EXPECT_EQ(states(ids, at(721), &next), (States{kHeld}));
  EXPECT_EQ(states(ids, at(960), &next), (States{kIdle}));
}

TEST_F(TestReadSessionStore, RejectsForeignShardsAndIds) {
  const auto ids = readSessionIdsOf(kShard, 1);
  ASSERT_ERROR(store_.report(kShard + 1, instance_, readSessionIdsOf(kShard + 1, 1), at(0)), RPCCode::kRequestRefused);
  ASSERT_ERROR(store_.report(kShard, instance_, readSessionIdsOf(kShard + 1, 1), at(0)), StatusCode::kInvalidArg);
  const std::vector<uint64_t> tooLarge{ReadSessionLayout::kMaxId + 1};
  ASSERT_ERROR(store_.query(kShard, instance_, tooLarge, at(0)), StatusCode::kInvalidArg);
  ASSERT_OK(store_.report(kShard, instance_, {}, at(0)));
  ASSERT_OK(store_.report(kShard, instance_, ids, at(0)));
}

}  // namespace
}  // namespace hf3fs::meta_cache_directory::server
