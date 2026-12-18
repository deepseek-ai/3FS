#include <folly/experimental/coro/BlockingWait.h>
#include <gtest/gtest.h>
#include <utility>
#include <vector>

#include "client/blob_kv/BufferRounds.h"
#include "client/blob_kv/ChunkBufAllocator.h"

namespace hf3fs::blob_kv {
namespace {

constexpr uint64_t kBufSize = 4096;

/// Records each exec invocation: (cursor, number of buffers).
struct ExecRecorder {
  std::vector<std::pair<size_t, size_t>> calls;

  auto fn() {
    return [this](size_t cursor, uint32_t round, std::vector<net::RDMABuf> bufs) -> CoTask<DispatchResult> {
      (void)round;
      calls.emplace_back(cursor, bufs.size());
      co_return DispatchResult::resolved();  // bufs dropped here → returned to the pool
    };
  }
};

Deadline farDeadline() { return Deadline::fromTimeout(10'000'000); }

TEST(BlobKvBufferRounds, AllAllocFirstRound) {
  ChunkBufAllocator allocator(kBufSize, kBufSize * 8);
  ExecRecorder rec;

  auto result = folly::coro::blockingWait(runBufferedRounds(allocator, farDeadline(), 5, rec.fn()));

  EXPECT_EQ(result.resolvedPrefix, 5u);
  EXPECT_FALSE(result.notDispatchedError.has_value());
  ASSERT_EQ(rec.calls.size(), 1u);
  EXPECT_EQ(rec.calls[0], (std::pair<size_t, size_t>{0, 5}));
}

TEST(BlobKvBufferRounds, PartialAllocMultiRound) {
  // Pool holds 2 buffers; 5 plans → rounds of 2, 2, 1 with the cursor advancing.
  ChunkBufAllocator allocator(kBufSize, kBufSize * 2);
  ExecRecorder rec;

  auto result = folly::coro::blockingWait(runBufferedRounds(allocator, farDeadline(), 5, rec.fn()));

  EXPECT_EQ(result.resolvedPrefix, 5u);
  EXPECT_FALSE(result.notDispatchedError.has_value());
  ASSERT_EQ(rec.calls.size(), 3u);
  EXPECT_EQ(rec.calls[0], (std::pair<size_t, size_t>{0, 2}));
  EXPECT_EQ(rec.calls[1], (std::pair<size_t, size_t>{2, 2}));
  EXPECT_EQ(rec.calls[2], (std::pair<size_t, size_t>{4, 1}));
}

TEST(BlobKvBufferRounds, PoolExhaustedUntilDeadline) {
  // Hold the only buffer; the loop blocks on the pool until the deadline passes.
  ChunkBufAllocator allocator(kBufSize, kBufSize);
  auto held = allocator.tryAlloc();
  ASSERT_TRUE(held.has_value());
  ExecRecorder rec;

  auto deadline = Deadline::fromTimeout(50'000);
  auto result = folly::coro::blockingWait(runBufferedRounds(allocator, deadline, 2, rec.fn()));

  EXPECT_EQ(result.resolvedPrefix, 0u);
  EXPECT_FALSE(result.notDispatchedError.has_value());
  EXPECT_TRUE(rec.calls.empty());
  EXPECT_TRUE(deadline.expired());
}

TEST(BlobKvBufferRounds, DeadlineExpired) {
  ChunkBufAllocator allocator(kBufSize, kBufSize * 8);
  ExecRecorder rec;

  auto deadline = Deadline::fromTimeout(0);
  auto result = folly::coro::blockingWait(runBufferedRounds(allocator, deadline, 3, rec.fn()));

  EXPECT_EQ(result.resolvedPrefix, 0u);
  EXPECT_FALSE(result.notDispatchedError.has_value());
  EXPECT_TRUE(rec.calls.empty());
}

TEST(BlobKvBufferRounds, ZeroPlans) {
  ChunkBufAllocator allocator(kBufSize, kBufSize);
  ExecRecorder rec;

  auto result = folly::coro::blockingWait(runBufferedRounds(allocator, farDeadline(), 0, rec.fn()));

  EXPECT_EQ(result.resolvedPrefix, 0u);
  EXPECT_FALSE(result.notDispatchedError.has_value());
  EXPECT_TRUE(rec.calls.empty());
}

TEST(BlobKvBufferRounds, NeverAllocatesMoreThanRemaining) {
  // 8 buffers available but only 3 plans → single round with exactly 3 buffers.
  ChunkBufAllocator allocator(kBufSize, kBufSize * 8);
  ExecRecorder rec;

  auto result = folly::coro::blockingWait(runBufferedRounds(allocator, farDeadline(), 3, rec.fn()));

  EXPECT_EQ(result.resolvedPrefix, 3u);
  EXPECT_FALSE(result.notDispatchedError.has_value());
  ASSERT_EQ(rec.calls.size(), 1u);
  EXPECT_EQ(rec.calls[0], (std::pair<size_t, size_t>{0, 3}));
  EXPECT_EQ(allocator.freeCount(), 8u);  // all returned
}

TEST(BlobKvBufferRounds, NotDispatchedRoundReturnsErrorWithoutAdvancing) {
  ChunkBufAllocator allocator(kBufSize, kBufSize);
  size_t calls = 0;

  auto result = folly::coro::blockingWait(
      runBufferedRounds(allocator,
                        farDeadline(),
                        3,
                        [&](size_t cursor, uint32_t, std::vector<net::RDMABuf>) -> CoTask<DispatchResult> {
                          ++calls;
                          EXPECT_EQ(cursor, 0u);
                          co_return DispatchResult::notDispatched(Status(StorageClientCode::kTimeout));
                        }));

  EXPECT_EQ(result.resolvedPrefix, 0u);
  ASSERT_TRUE(result.notDispatchedError.has_value());
  EXPECT_EQ(result.notDispatchedError->code(), StorageClientCode::kTimeout);
  EXPECT_EQ(calls, 1u);
  EXPECT_EQ(allocator.freeCount(), 1u);
}

}  // namespace
}  // namespace hf3fs::blob_kv
