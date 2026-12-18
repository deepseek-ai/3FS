#include <gtest/gtest.h>
#include <limits>

#include "client/blob_kv/BlobKVConfig.h"
#include "client/blob_kv/Deadline.h"

namespace hf3fs::blob_kv {
namespace {

TEST(BlobKvDeadline, ConfiguredTimeoutResolution) {
  constexpr uint64_t kDefaultUs = 1'000;
  constexpr uint64_t kMaxUs = 2'000;
  ClientConfig config;
  config.set_default_timeout_us(kDefaultUs);
  config.set_max_timeout_us(kMaxUs);
  EXPECT_EQ(config.resolveTimeout(std::nullopt), kDefaultUs);
  EXPECT_EQ(config.resolveTimeout(0), kDefaultUs);
  EXPECT_EQ(config.resolveTimeout(kDefaultUs / 2), kDefaultUs / 2);
  EXPECT_EQ(config.resolveTimeout(kMaxUs), kMaxUs);
  EXPECT_EQ(config.resolveTimeout(std::numeric_limits<uint64_t>::max()), kMaxUs);

  config.set_default_timeout_us(kDefaultUs / 2);
  config.set_max_timeout_us(kDefaultUs);
  EXPECT_EQ(config.resolveTimeout(std::nullopt), kDefaultUs / 2);
  EXPECT_EQ(config.resolveTimeout(kMaxUs), kDefaultUs);
}

TEST(BlobKvDeadline, InfiniteHasNoRemainingLimit) {
  auto deadline = Deadline::infinite();
  EXPECT_TRUE(deadline.isInfinite());
  EXPECT_FALSE(deadline.expired());
  EXPECT_FALSE(deadline.remaining().has_value());
}

TEST(BlobKvDeadline, ZeroIsExpired) {
  auto deadline = Deadline::fromTimeout(0);
  EXPECT_FALSE(deadline.isInfinite());
  EXPECT_TRUE(deadline.expired());
  ASSERT_TRUE(deadline.remaining().has_value());
  EXPECT_EQ(*deadline.remaining(), Duration::zero());
}

TEST(BlobKvDeadline, PositiveTimeoutHasRemainingBudget) {
  auto deadline = Deadline::fromTimeout(1'000'000);
  EXPECT_FALSE(deadline.expired());
  ASSERT_TRUE(deadline.remaining().has_value());
  EXPECT_GT(*deadline.remaining(), Duration::zero());
}

TEST(BlobKvDeadline, HugeTimeoutSaturatesToInfinite) {
  auto deadline = Deadline::fromTimeout(std::numeric_limits<uint64_t>::max());
  EXPECT_TRUE(deadline.isInfinite());
  EXPECT_FALSE(deadline.expired());
}

TEST(BlobKvDeadline, ErrorNamesTheSkippedStep) {
  auto status = deadlineExceeded("HDD batch write dispatch");
  EXPECT_EQ(status.code(), StorageClientCode::kTimeout);
  EXPECT_EQ(status.message(), "Blob KV operation deadline expired before HDD batch write dispatch");
}

}  // namespace
}  // namespace hf3fs::blob_kv
