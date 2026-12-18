#include <folly/CancellationToken.h>
#include <folly/Random.h>
#include <folly/executors/CPUThreadPoolExecutor.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/Collect.h>
#include <folly/experimental/coro/Sleep.h>
#include <thread>

#include "common/serde/Serde.h"
#include "common/utils/Reflection.h"
#include "common/utils/Result.h"
#include "fbs/storage/Common.h"
#include "fbs/storage/Service.h"
#include "storage/aio/AioReadWorker.h"
#include "storage/service/BufferPool.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::storage::test {
namespace {

TEST(TestBufferPool, Normal) {
  CPUExecutorGroup executor(8, "");

  BufferPool::Config bufferPoolConfig;
  bufferPoolConfig.set_rdmabuf_count(256);
  bufferPoolConfig.set_big_rdmabuf_count(4);
  AioReadWorker::Config aioReadWorkerConfig;
  aioReadWorkerConfig.set_num_threads(8);
  for (auto i = 0; i < 8; ++i) {
    BufferPool pool(bufferPoolConfig);
    ASSERT_OK(pool.init(executor));

    AioReadWorker worker(aioReadWorkerConfig);
    ASSERT_OK(worker.start());
    ASSERT_OK(worker.stopAndJoin());

    pool.clear(executor);
  }
}

CoTryTask<Void> allocateBuffer(BufferPool &pool) {
  for (auto i = 0; i < 50; ++i) {
    auto n = folly::Random::rand32() % 15;
    auto allocationResult = co_await pool.allocate(n, 0, BufferPool::AllocationType::Normal);
    CO_RETURN_AND_LOG_ON_ERROR(allocationResult);
    auto allocation = std::move(allocationResult);
    for (auto j = 0u; j < n; ++j) {
      auto result = allocation->allocate(16_MB);
      CO_RETURN_AND_LOG_ON_ERROR(result);
    }
    co_await folly::coro::sleep(100_us);
  }
  co_return Void{};
}

TEST(TestBufferPool, Allocation) {
  constexpr auto N = 8;
  CPUExecutorGroup executor(N, "");

  BufferPool::Config bufferPoolConfig;
  bufferPoolConfig.set_rdmabuf_count(0);
  bufferPoolConfig.set_big_rdmabuf_size(64_MB);
  bufferPoolConfig.set_big_rdmabuf_count(8);
  bufferPoolConfig.set_update_reserve_ratio(0);
  BufferPool pool(bufferPoolConfig);
  ASSERT_OK(pool.init(executor));

  std::vector<folly::coro::TaskWithExecutor<Result<Void>>> tasks;
  tasks.reserve(N);
  for (auto i = 0; i < N; ++i) {
    tasks.push_back(allocateBuffer(pool).scheduleOn(&executor.pickNext()));
  }

  auto results = folly::coro::blockingWait(folly::coro::collectAllRange(std::move(tasks)));
  for (auto &result : results) {
    ASSERT_OK(result);
  }

  ASSERT_OK(folly::coro::blockingWait(pool.allocate(0, 8, BufferPool::AllocationType::Normal)));
  ASSERT_OK(folly::coro::blockingWait(pool.allocate(32, 0, BufferPool::AllocationType::Normal)));
  ASSERT_OK(folly::coro::blockingWait(pool.allocate(16, 4, BufferPool::AllocationType::Normal)));
  pool.clear(executor);
}

TEST(TestBufferPool, CancelQueuedAllocation) {
  CPUExecutorGroup executor(2, "");

  BufferPool::Config bufferPoolConfig;
  bufferPoolConfig.set_rdmabuf_count(0);
  bufferPoolConfig.set_big_rdmabuf_size(64_MB);
  bufferPoolConfig.set_big_rdmabuf_count(1);
  BufferPool pool(bufferPoolConfig);
  ASSERT_OK(pool.init(executor));

  auto heldResult = folly::coro::blockingWait(pool.allocate(0, 1, BufferPool::AllocationType::Normal));
  ASSERT_OK(heldResult);
  auto held = std::move(*heldResult);

  folly::CancellationSource source;
  auto waiting =
      folly::coro::co_withCancellation(source.getToken(), pool.allocate(0, 1, BufferPool::AllocationType::Normal))
          .scheduleOn(&executor.pickNext())
          .start();
  source.requestCancellation();
  ASSERT_THROW(waiting.wait().value(), folly::OperationCancelled);

  held.reset();
  ASSERT_OK(folly::coro::blockingWait(pool.allocate(0, 1, BufferPool::AllocationType::Normal)));
  pool.clear(executor);
}

TEST(TestBufferPool, UpdateReserveAndBorrow) {
  CPUExecutorGroup executor(2, "");

  BufferPool::Config bufferPoolConfig;
  bufferPoolConfig.set_rdmabuf_count(0);
  bufferPoolConfig.set_big_rdmabuf_size(64_MB);
  bufferPoolConfig.set_big_rdmabuf_count(8);
  bufferPoolConfig.set_update_reserve_ratio(0.125);
  BufferPool pool(bufferPoolConfig);
  ASSERT_OK(pool.init(executor));

  auto normalResult = folly::coro::blockingWait(pool.allocate(0, 7, BufferPool::AllocationType::Normal));
  ASSERT_OK(normalResult);
  auto normal = std::move(*normalResult);

  auto reservedResult = folly::coro::blockingWait(pool.allocate(0, 1, BufferPool::AllocationType::Update));
  ASSERT_OK(reservedResult);
  auto reserved = std::move(*reservedResult);

  normal.reset();
  reserved.reset();
  auto borrowedResult = folly::coro::blockingWait(pool.allocate(0, 8, BufferPool::AllocationType::Update));
  ASSERT_OK(borrowedResult);
  auto borrowed = std::move(*borrowedResult);
  borrowed.reset();

  auto normalSmallResult = folly::coro::blockingWait(pool.allocate(28, 0, BufferPool::AllocationType::Normal));
  ASSERT_OK(normalSmallResult);
  auto normalSmall = std::move(*normalSmallResult);
  for (auto i = 0; i < 28; ++i) {
    ASSERT_OK(normalSmall.allocate(16_MB));
  }
  auto reservedLargeResult = folly::coro::blockingWait(pool.allocate(0, 1, BufferPool::AllocationType::Update));
  ASSERT_OK(reservedLargeResult);
  auto reservedLarge = std::move(*reservedLargeResult);
  ASSERT_OK(reservedLarge.allocate(64_MB));
  normalSmall.reset();
  reservedLarge.reset();
  pool.clear(executor);
}

TEST(TestBufferPool, SmallUpdateBypassesBlockedUpdate) {
  CPUExecutorGroup executor(2, "");

  BufferPool::Config bufferPoolConfig;
  bufferPoolConfig.set_rdmabuf_count(0);
  bufferPoolConfig.set_big_rdmabuf_size(64_MB);
  bufferPoolConfig.set_big_rdmabuf_count(8);
  bufferPoolConfig.set_update_reserve_ratio(0.125);
  BufferPool pool(bufferPoolConfig);
  ASSERT_OK(pool.init(executor));

  auto normalResult = folly::coro::blockingWait(pool.allocate(0, 7, BufferPool::AllocationType::Normal));
  ASSERT_OK(normalResult);
  auto normal = std::move(*normalResult);

  folly::CancellationSource source;
  auto blocked =
      folly::coro::co_withCancellation(source.getToken(), pool.allocate(0, 2, BufferPool::AllocationType::Update))
          .scheduleOn(&executor.pickNext())
          .start();
  std::this_thread::sleep_for(10_ms);

  auto smallResult = folly::coro::blockingWait(pool.allocate(0, 1, BufferPool::AllocationType::Update));
  ASSERT_OK(smallResult);
  auto small = std::move(*smallResult);

  source.requestCancellation();
  ASSERT_THROW(blocked.wait().value(), folly::OperationCancelled);
  normal.reset();
  small.reset();
  pool.clear(executor);
}

TEST(TestBufferPool, BorrowingUpdateDoesNotStarveNormal) {
  CPUExecutorGroup executor(2, "");

  BufferPool::Config bufferPoolConfig;
  bufferPoolConfig.set_rdmabuf_count(0);
  bufferPoolConfig.set_big_rdmabuf_size(64_MB);
  bufferPoolConfig.set_big_rdmabuf_count(8);
  bufferPoolConfig.set_update_reserve_ratio(0.125);
  BufferPool pool(bufferPoolConfig);
  ASSERT_OK(pool.init(executor));

  std::vector<BufferPool::Allocation> shared;
  for (auto i = 0; i < 7; ++i) {
    auto result = folly::coro::blockingWait(pool.allocate(0, 1, BufferPool::AllocationType::Normal));
    ASSERT_OK(result);
    shared.push_back(std::move(*result));
  }
  auto reservedResult = folly::coro::blockingWait(pool.allocate(0, 1, BufferPool::AllocationType::Update));
  ASSERT_OK(reservedResult);
  auto reserved = std::move(*reservedResult);

  folly::CancellationSource normalSource;
  auto normalWaiting =
      folly::coro::co_withCancellation(normalSource.getToken(), pool.allocate(0, 1, BufferPool::AllocationType::Normal))
          .scheduleOn(&executor.pickNext())
          .start();
  std::this_thread::sleep_for(10_ms);

  folly::CancellationSource updateSource;
  auto updateWaiting =
      folly::coro::co_withCancellation(updateSource.getToken(), pool.allocate(0, 1, BufferPool::AllocationType::Update))
          .scheduleOn(&executor.pickNext())
          .start();
  std::this_thread::sleep_for(10_ms);

  shared.pop_back();
  std::this_thread::sleep_for(10_ms);
  normalSource.requestCancellation();
  updateSource.requestCancellation();

  EXPECT_NO_THROW({
    auto result = std::move(normalWaiting).get();
    EXPECT_TRUE(result);
  });
  EXPECT_THROW(std::move(updateWaiting).get(), folly::OperationCancelled);

  shared.clear();
  reserved.reset();
  pool.clear(executor);
}

}  // namespace
}  // namespace hf3fs::storage::test
