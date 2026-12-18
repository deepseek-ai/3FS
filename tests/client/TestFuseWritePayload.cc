#include <atomic>
#include <chrono>
#include <cstring>
#include <folly/fibers/Semaphore.h>
#include <future>
#include <gtest/gtest.h>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

#include "common/net/ib/RDMABuf.h"
#include "fuse/WritePayload.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::test {
namespace {

using fuse::WritePayload;

constexpr size_t kMiB = size_t(1) << 20;

std::vector<char> pattern(size_t size, char seed) {
  std::vector<char> bytes(size);
  for (size_t i = 0; i < size; ++i) bytes[i] = static_cast<char>(seed + i * 31);
  return bytes;
}

bool holds(const WritePayload &payload, const std::vector<char> &bytes) {
  return payload.size() == bytes.size() && std::memcmp(payload.data(), bytes.data(), bytes.size()) == 0;
}

TEST(TestFuseWritePayload, BelowTheThresholdIsAHeapCopy) {
  auto pool = net::RDMABufPool::create(4 * kMiB, 1);
  auto bytes = pattern(4096, 1);
  auto payload = WritePayload::copy(*pool, kMiB, bytes.data(), bytes.size());
  ASSERT_OK(payload);
  EXPECT_EQ(payload->registered(), nullptr);
  EXPECT_NE(payload->data(), bytes.data());
  EXPECT_TRUE(holds(*payload, bytes));
  EXPECT_EQ(pool->freeCnt(), 1);
}

TEST(TestFuseWritePayload, LargePayloadLandsInARegisteredBufferAndReturnsIt) {
  auto pool = net::RDMABufPool::create(4 * kMiB, 1);
  auto bytes = pattern(3 * kMiB, 2);
  {
    auto payload = WritePayload::copy(*pool, kMiB, bytes.data(), bytes.size());
    ASSERT_OK(payload);
    ASSERT_NE(payload->registered(), nullptr);
    EXPECT_EQ(reinterpret_cast<const char *>(payload->registered()->ptr()), payload->data());
    EXPECT_TRUE(holds(*payload, bytes));
    EXPECT_EQ(pool->freeCnt(), 0);
  }
  EXPECT_EQ(pool->freeCnt(), 1);
}

TEST(TestFuseWritePayload, LargerThanAPoolBufferIsRejected) {
  // A pool buffer is max_buf_size, the negotiated max_write; copying more would overflow the buffer the write path
  // allocates. Rejected whatever the threshold.
  auto pool = net::RDMABufPool::create(kMiB, 1);
  auto bytes = pattern(2 * kMiB, 3);
  for (size_t threshold : {kMiB, 4 * kMiB}) {
    auto payload = WritePayload::copy(*pool, threshold, bytes.data(), bytes.size());
    ASSERT_TRUE(payload.hasError());
    EXPECT_EQ(payload.error().code(), StatusCode::kInvalidArg);
  }
  EXPECT_EQ(pool->freeCnt(), 1);
}

TEST(TestFuseWritePayload, WaitsForABufferWhileEveryOneIsInUse) {
  auto pool = net::RDMABufPool::create(4 * kMiB, 1);
  auto first = pattern(2 * kMiB, 4);
  auto second = pattern(2 * kMiB, 5);
  std::optional<Result<WritePayload>> held = WritePayload::copy(*pool, kMiB, first.data(), first.size());
  ASSERT_OK(*held);

  std::atomic<bool> copied{false};
  auto waiter = std::async(std::launch::async, [&] {
    auto payload = WritePayload::copy(*pool, kMiB, second.data(), second.size());
    copied = true;
    return payload;
  });
  EXPECT_EQ(waiter.wait_for(std::chrono::milliseconds(200)), std::future_status::timeout);
  EXPECT_FALSE(copied);

  held.reset();  // the finished write returns its buffer
  auto payload = waiter.get();
  ASSERT_OK(payload);
  ASSERT_NE(payload->registered(), nullptr);
  EXPECT_TRUE(holds(*payload, second));
}

TEST(TestFuseWritePayload, WithoutWaitWhenFullCopiesToTheHeapWhileEveryBufferIsInUse) {
  auto pool = net::RDMABufPool::create(4 * kMiB, 1);
  auto first = pattern(2 * kMiB, 6);
  auto second = pattern(2 * kMiB, 7);
  auto third = pattern(2 * kMiB, 8);
  std::optional<Result<WritePayload>> held =
      WritePayload::copy(*pool, kMiB, first.data(), first.size(), /*waitWhenFull=*/false);
  ASSERT_OK(*held);
  ASSERT_NE((*held)->registered(), nullptr);

  // Run off the test thread so a regression to waiting fails instead of hanging.
  auto fallback = std::async(std::launch::async, [&] {
    return WritePayload::copy(*pool, kMiB, second.data(), second.size(), /*waitWhenFull=*/false);
  });
  ASSERT_EQ(fallback.wait_for(std::chrono::seconds(5)), std::future_status::ready);
  auto payload = fallback.get();
  ASSERT_OK(payload);
  EXPECT_EQ(payload->registered(), nullptr);
  EXPECT_TRUE(holds(*payload, second));
  EXPECT_EQ(pool->freeCnt(), 0);

  held.reset();  // a free buffer is used again
  auto pooled = WritePayload::copy(*pool, kMiB, third.data(), third.size(), /*waitWhenFull=*/false);
  ASSERT_OK(pooled);
  ASSERT_NE(pooled->registered(), nullptr);
  EXPECT_TRUE(holds(*pooled, third));
}

TEST(TestFuseWritePayload, WaitersPastTheLimitCopyToTheHeapInsteadOfWaiting) {
  auto pool = net::RDMABufPool::create(4 * kMiB, 1);
  folly::fibers::Semaphore waitLimit(1);
  auto first = pattern(2 * kMiB, 9);
  auto second = pattern(2 * kMiB, 10);
  auto third = pattern(2 * kMiB, 11);
  std::optional<Result<WritePayload>> held =
      WritePayload::copy(*pool, kMiB, first.data(), first.size(), true, &waitLimit);
  ASSERT_OK(*held);
  ASSERT_NE((*held)->registered(), nullptr);

  // The first thread to find the pool full waits for a buffer.
  auto waiter = std::async(std::launch::async, [&] {
    return WritePayload::copy(*pool, kMiB, second.data(), second.size(), true, &waitLimit);
  });
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (waitLimit.getAvailableTokens() != 0 && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  ASSERT_EQ(waitLimit.getAvailableTokens(), 0u);

  // Another would exceed the limit: it copies to the heap without blocking, off the test thread so a regression to
  // waiting fails instead of hanging.
  auto overflow = std::async(std::launch::async, [&] {
    return WritePayload::copy(*pool, kMiB, third.data(), third.size(), true, &waitLimit);
  });
  ASSERT_EQ(overflow.wait_for(std::chrono::seconds(5)), std::future_status::ready);
  auto copied = overflow.get();
  ASSERT_OK(copied);
  EXPECT_EQ(copied->registered(), nullptr);
  EXPECT_TRUE(holds(*copied, third));
  EXPECT_EQ(waiter.wait_for(std::chrono::milliseconds(0)), std::future_status::timeout);

  held.reset();  // the waiter gets the returned buffer
  auto pooled = waiter.get();
  ASSERT_OK(pooled);
  ASSERT_NE(pooled->registered(), nullptr);
  EXPECT_TRUE(holds(*pooled, second));
  EXPECT_EQ(waitLimit.getAvailableTokens(), 1u);
}

TEST(TestFuseWritePayload, MovedPayloadKeepsItsBuffer) {
  auto pool = net::RDMABufPool::create(4 * kMiB, 1);
  auto bytes = pattern(kMiB, 6);
  {
    auto payload = WritePayload::copy(*pool, kMiB, bytes.data(), bytes.size());
    ASSERT_OK(payload);
    WritePayload moved(std::move(*payload));
    ASSERT_NE(moved.registered(), nullptr);
    EXPECT_TRUE(holds(moved, bytes));
    EXPECT_EQ(pool->freeCnt(), 0);
  }
  EXPECT_EQ(pool->freeCnt(), 1);
}

TEST(TestFuseWritePayload, EmptyPayload) {
  auto pool = net::RDMABufPool::create(4 * kMiB, 1);
  auto payload = WritePayload::copy(*pool, kMiB, nullptr, 0);
  ASSERT_OK(payload);
  EXPECT_EQ(payload->size(), 0);
  EXPECT_EQ(pool->freeCnt(), 1);
}

}  // namespace
}  // namespace hf3fs::test
