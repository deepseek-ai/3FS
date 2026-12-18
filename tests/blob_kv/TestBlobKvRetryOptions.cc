#include <gtest/gtest.h>

#include "client/blob_kv/RetryOptions.h"
#include "client/storage/StorageClient.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::blob_kv {
namespace {

using hf3fs::storage::client::ReadOptions;

TEST(BlobKvRetryOptions, ExpiredDeadlineReturnsDispatchTimeout) {
  storage::client::RetryOptions configured;
  configured.set_init_wait_time(10_s);
  configured.set_max_wait_time(360_s);
  configured.set_max_retry_time(7200_s);
  auto options =
      makeRetryOptionsForDispatch<ReadOptions>(Deadline::fromTimeout(0), configured, "SSD batch read dispatch");
  ASSERT_ERROR(options, StorageClientCode::kTimeout);
  EXPECT_EQ(options.error().message(), "Blob KV operation deadline expired before SSD batch read dispatch");
}

TEST(BlobKvRetryOptions, SubMillisecondDeadlineReturnsDispatchTimeout) {
  storage::client::RetryOptions configured;
  configured.set_init_wait_time(10_s);
  configured.set_max_wait_time(360_s);
  configured.set_max_retry_time(7200_s);
  auto options =
      makeRetryOptionsForDispatch<ReadOptions>(Deadline::fromTimeout(500), configured, "SSD batch read dispatch");
  ASSERT_ERROR(options, StorageClientCode::kTimeout);
}

TEST(BlobKvRetryOptions, RemainingBudgetCapsAllRetryFields) {
  storage::client::RetryOptions configured;
  configured.set_init_wait_time(10_s);
  configured.set_max_wait_time(360_s);
  configured.set_max_retry_time(7200_s);
  configured.set_max_failures_before_failover(1);
  auto options =
      makeRetryOptionsForDispatch<ReadOptions>(Deadline::fromTimeout(100'000), configured, "SSD batch read dispatch");
  ASSERT_OK(options);
  EXPECT_GT(options->retry().init_wait_time(), Duration::zero());
  EXPECT_LE(options->retry().init_wait_time(), Duration(std::chrono::milliseconds(100)));
  EXPECT_LE(options->retry().max_wait_time(), Duration(std::chrono::milliseconds(100)));
  EXPECT_LE(options->retry().max_retry_time(), Duration(std::chrono::milliseconds(100)));
  EXPECT_EQ(options->retry().max_failures_before_failover(), 1u);
}

TEST(BlobKvRetryOptions, ZeroConfiguredDurationsReturnBadConfig) {
  storage::client::RetryOptions configured;
  auto options =
      makeRetryOptionsForDispatch<ReadOptions>(Deadline::fromTimeout(100'000), configured, "SSD batch read dispatch");
  ASSERT_ERROR(options, StorageClientCode::kBadConfig);
  EXPECT_NE(options.error().message().find("requires concrete non-zero StorageClient retry durations"),
            std::string_view::npos);
}

TEST(BlobKvRetryOptions, InfiniteDeadlineKeepsConfiguredValues) {
  storage::client::RetryOptions configured;
  configured.set_init_wait_time(10_s);
  configured.set_max_wait_time(360_s);
  configured.set_max_retry_time(7200_s);
  auto options = makeRetryOptionsForDispatch<ReadOptions>(Deadline::infinite(), configured, "SSD batch read dispatch");
  ASSERT_OK(options);
  EXPECT_EQ(options->retry().init_wait_time(), 10_s);
  EXPECT_EQ(options->retry().max_wait_time(), 360_s);
  EXPECT_EQ(options->retry().max_retry_time(), 7200_s);
}

}  // namespace
}  // namespace hf3fs::blob_kv
