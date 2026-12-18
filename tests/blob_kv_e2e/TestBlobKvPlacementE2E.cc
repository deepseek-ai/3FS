#include <chrono>
#include <vector>

#include "client/blob_kv/ChunkPlacement.h"
#include "client/blob_kv/Metrics.h"
#include "common/utils/Duration.h"
#include "tests/blob_kv_e2e/BlobKvE2EFixture.h"

namespace hf3fs::testing {
namespace {

int64_t collectPlacementDecisionCount(blob_kv::PlacementOutcome outcome) {
  std::vector<monitor::Sample> samples;
  auto recorder = blob_kv::placement_decisions.getRecoderWithTag(blob_kv::placementOutcomeTag(outcome));
  recorder->collect(samples);
  int64_t total = 0;
  for (const auto &sample : samples) {
    total += sample.number();
  }
  return total;
}

}  // namespace

using BlobKvPlacementE2ETest = BlobKvE2EFixture;

TEST_F(BlobKvPlacementE2ETest, RefreshesClusterSpaceAndRoutesWrites) {
  blob_kv::ClientConfig clientConfig = bkvClientConfig_.clone();
  clientConfig.placement().set_strategy(blob_kv::PlacementStrategy::Headroom);
  clientConfig.placement().set_emergency_threshold(1.0);
  clientConfig.placement().set_refresh_interval(1_s);
  clientConfig.placement().set_sample_spread(Duration::zero());
  auto client = startClient(bkvConfig_, clientConfig);
  ASSERT_OK(client);

  blob_kv::ChunkPlacer *placer = (*client)->chunkStore().TEST_chunkPlacer();
  ASSERT_NE(placer, nullptr);
  folly::coro::blockingWait(placer->refreshOnce());

  // Drain any prior decision counts from earlier tests, then write and verify balanced placement fires.
  collectPlacementDecisionCount(blob_kv::PlacementOutcome::kBalanced);
  collectPlacementDecisionCount(blob_kv::PlacementOutcome::kAllAboveEmergency);

  const std::vector<uint8_t> payload(2048, 0x5A);
  blob_kv::PutReq putReq{.key = "placed-key-1", .data = payload.data(), .size = payload.size()};
  auto puts = folly::coro::blockingWait((*client)->batchPut(table_, {&putReq, 1}, true, std::nullopt));
  ASSERT_EQ(puts.size(), 1u);
  ASSERT_OK(puts[0]);
  EXPECT_GE(collectPlacementDecisionCount(blob_kv::PlacementOutcome::kBalanced), 1);

  // Lower thresholds below any real disk usage (0.0001) and hot-update candidate_count -> falls back to
  // kAllAboveEmergency, writes still work.
  clientConfig.placement().set_candidate_count(8);
  clientConfig.placement().set_low_threshold(0.0);
  clientConfig.placement().set_emergency_threshold(0.0001);
  blob_kv::PutReq putReq2{.key = "placed-key-2", .data = payload.data(), .size = payload.size()};
  auto puts2 = folly::coro::blockingWait((*client)->batchPut(table_, {&putReq2, 1}, true, std::nullopt));
  ASSERT_EQ(puts2.size(), 1u);
  ASSERT_OK(puts2[0]);
  EXPECT_GE(collectPlacementDecisionCount(blob_kv::PlacementOutcome::kAllAboveEmergency), 1);

  auto got1 = get("placed-key-1");
  ASSERT_OK(got1);
  ASSERT_TRUE(got1->has_value());
  EXPECT_EQ((*got1)->data, payload);

  auto got2 = get("placed-key-2");
  ASSERT_OK(got2);
  ASSERT_TRUE(got2->has_value());
  EXPECT_EQ((*got2)->data, payload);
}

TEST_F(BlobKvPlacementE2ETest, StopCancelsPendingSampleSpreadImmediately) {
  blob_kv::ClientConfig clientConfig = bkvClientConfig_.clone();
  clientConfig.placement().set_strategy(blob_kv::PlacementStrategy::Headroom);
  clientConfig.placement().set_refresh_interval(5_min);
  clientConfig.placement().set_sample_spread(30_s);
  auto client = startClient(bkvConfig_, clientConfig);
  ASSERT_OK(client);

  const std::vector<uint8_t> payload(512, 0x3C);
  blob_kv::PutReq putReq{.key = "fast-stop-key", .data = payload.data(), .size = payload.size()};
  auto puts = folly::coro::blockingWait((*client)->batchPut(table_, {&putReq, 1}, true, std::nullopt));
  ASSERT_EQ(puts.size(), 1u);
  ASSERT_OK(puts[0]);

  const auto stopStart = SteadyClock::now();
  client->reset();
  const auto elapsed = SteadyClock::now() - stopStart;
  EXPECT_LT(elapsed, std::chrono::seconds(2));
}

}  // namespace hf3fs::testing
