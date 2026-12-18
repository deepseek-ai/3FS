#include "client/storage/blob/FastReadOptions.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::storage::client::blob {
namespace {

TEST(FastReadOptionsCache, ReusesEqualValuesAndKeepsInflightOptions) {
  FastReadOptionsCache cache;
  ReadOptions source;
  StorageClient::RetryConfig retry;
  retry.set_init_wait_time(10_ms);
  retry.set_max_wait_time(100_ms);
  retry.set_max_retry_time(1_s);
  auto first = cache.get(source, 50_ms, retry);
  ASSERT_TRUE(first->enableChecksum());
  ASSERT_FALSE(source.enableChecksum());
  ReadOptions equal = source;
  ASSERT_EQ(first, cache.get(equal, 50_ms, retry));
  RetryOptions baseRetry = retry;
  ASSERT_EQ(first, cache.get(equal, 50_ms, baseRetry));

  source.targetSelection().set_trafficZone(std::string(128, 'z'));
  source.targetSelection().set_mode(TargetSelectionMode::ManualMode);
  source.targetSelection().set_targetIndex(2);
  source.set_allowReadUncommitted(true);
  auto second = cache.get(source, 50_ms, retry);
  ASSERT_NE(first, second);
  ASSERT_TRUE(first->targetSelection().trafficZone().empty());
  ASSERT_FALSE(first->allowReadUncommitted());
  ASSERT_EQ(second->targetSelection().trafficZone(), std::string(128, 'z'));
  ASSERT_EQ(second->targetSelection().mode(), TargetSelectionMode::ManualMode);
  ASSERT_EQ(second->targetSelection().targetIndex(), 2);
  ASSERT_TRUE(second->allowReadUncommitted());

  source.debug().set_bypass_disk_io(true);
  auto third = cache.get(source, 50_ms, retry);
  ASSERT_NE(second, third);
  ASSERT_FALSE(second->debug().bypass_disk_io());
  ASSERT_TRUE(third->debug().bypass_disk_io());
}

TEST(FastReadOptionsCache, RechecksClientRetryAndCap) {
  FastReadOptionsCache cache;
  ReadOptions source;
  StorageClient::RetryConfig retry;
  retry.set_init_wait_time(1_s);
  retry.set_max_wait_time(5_s);
  retry.set_max_retry_time(10_s);
  auto first = cache.get(source, 50_ms, retry);
  ASSERT_EQ(first->retry().init_wait_time(), 50_ms);
  ASSERT_EQ(first->retry().max_wait_time(), 50_ms);
  ASSERT_EQ(first->retry().max_retry_time(), 50_ms);

  retry.set_init_wait_time(1_ms);
  retry.set_max_wait_time(2_ms);
  retry.set_max_retry_time(3_ms);
  auto second = cache.get(source, 50_ms, retry);
  ASSERT_NE(first, second);
  ASSERT_EQ(second->retry().max_retry_time(), 3_ms);
  auto third = cache.get(source, 1_ms, retry);
  ASSERT_NE(second, third);
  ASSERT_EQ(third->retry().max_retry_time(), 1_ms);
  ASSERT_EQ(first->retry().max_retry_time(), 50_ms);

  source.retry().set_max_retry_time(2_ms);
  auto uncapped = cache.get(source, 0_ms, retry);
  ASSERT_EQ(uncapped->retry().max_retry_time(), 2_ms);
  ASSERT_EQ(uncapped->retry().max_wait_time(), 0_ms);
}

TEST(FastReadOptionsCache, OptionsOutliveCacheAndCaller) {
  std::shared_ptr<const ReadOptions> saved;
  {
    FastReadOptionsCache cache;
    ReadOptions source;
    source.targetSelection().set_trafficZone("zone");
    source.set_updateAccessTsPrimary(true);
    saved = cache.get(source, 10_ms, RetryOptions{});
  }
  ASSERT_TRUE(saved->enableChecksum());
  ASSERT_TRUE(saved->updateAccessTsPrimary());
  ASSERT_EQ(saved->targetSelection().trafficZone(), "zone");
}

}  // namespace
}  // namespace hf3fs::storage::client::blob
