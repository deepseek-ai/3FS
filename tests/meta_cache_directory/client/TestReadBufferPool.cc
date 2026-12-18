#include <array>
#include <atomic>
#include <cstring>
#include <gtest/gtest.h>
#include <set>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "common/net/ib/IBDevice.h"
#include "meta_cache_directory/client/ReadBufferPool.h"

namespace hf3fs::meta_cache_directory::test {
namespace {

class TestReadBufferPool : public ::testing::Test {
 protected:
  void SetUp() override {
    if (net::IBManager::initialized()) return;
    auto started = net::IBManager::start(net::IBConfig{});
    if (!started) GTEST_SKIP() << "RDMA is unavailable: " << started.error().describe();
    ownsIb_ = true;
  }
  void TearDown() override {
    if (ownsIb_) net::IBManager::stop();
  }
  bool ownsIb_ = false;
};

TEST_F(TestReadBufferPool, ExhaustionMoveAndCrossThreadReturnPreserveCapacity) {
  client::ReadBufferPool pool(4 * client::ReadBufferPool::kSlotBytes, 3);
  std::vector<client::ReadBufferPool::Lease> held;
  std::set<uint8_t *> addresses;
  for (size_t i = 0; i < 12; ++i) {
    auto lease = pool.tryAcquire();
    ASSERT_TRUE(lease);
    EXPECT_TRUE(addresses.insert(lease->data()).second);
    held.push_back(std::move(*lease));
  }
  EXPECT_FALSE(pool.tryAcquire());
  // Move assignment releases its previous slot exactly once.
  held.front() = std::move(held.back());
  held.pop_back();
  auto returned = pool.tryAcquire();
  ASSERT_TRUE(returned);
  held.push_back(std::move(*returned));
  EXPECT_FALSE(pool.tryAcquire());
  std::jthread releaser([leases = std::move(held)]() mutable { leases.clear(); });
  releaser.join();
  for (size_t i = 0; i < 12; ++i) {
    auto lease = pool.tryAcquire();
    ASSERT_TRUE(lease);
    EXPECT_EQ(addresses.erase(lease->data()), 1);
    held.push_back(std::move(*lease));
  }
  EXPECT_TRUE(addresses.empty());
  EXPECT_FALSE(pool.tryAcquire());
}

TEST_F(TestReadBufferPool, ConcurrentBorrowersNeverOverlapAndReturnEverySlot) {
  constexpr size_t slots = 24, threads = 8;
  client::ReadBufferPool pool(8 * client::ReadBufferPool::kSlotBytes, 3);
  std::unordered_map<uint8_t *, size_t> addresses;
  std::vector<client::ReadBufferPool::Lease> held;
  for (size_t i = 0; i < slots; ++i) {
    auto lease = pool.tryAcquire();
    ASSERT_TRUE(lease);
    ASSERT_TRUE(addresses.emplace(lease->data(), i).second);
    held.push_back(std::move(*lease));
  }
  held.clear();
  std::array<std::atomic<bool>, slots> occupied{};
  std::array<size_t, threads> completed{};
  std::atomic<bool> corrupted = false;
  {
    std::vector<std::jthread> workers;
    for (size_t thread = 0; thread < threads; ++thread) {
      workers.emplace_back([&, thread] {
        for (size_t attempt = 0; attempt < 4096; ++attempt) {
          auto lease = pool.tryAcquire();
          if (!lease) {
            std::this_thread::yield();
            continue;
          }
          const auto found = std::as_const(addresses).find(lease->data());
          if (found == addresses.end() || occupied[found->second].exchange(true)) {
            corrupted = true;
            return;
          }
          std::array<uint64_t, client::ReadBufferPool::kWordsPerSlot> expected;
          expected.fill((uint64_t(thread + 1) << 32) | attempt);
          std::memcpy(lease->data(), expected.data(), sizeof(expected));
          if (attempt % 16 == 0) std::this_thread::yield();
          if (std::memcmp(lease->data(), expected.data(), sizeof(expected)) != 0) corrupted = true;
          occupied[found->second] = false;
          ++completed[thread];
        }
      });
    }
  }
  EXPECT_FALSE(corrupted);
  for (auto count : completed) EXPECT_GT(count, 0);
  for (size_t i = 0; i < slots; ++i) {
    auto lease = pool.tryAcquire();
    ASSERT_TRUE(lease);
    EXPECT_EQ(addresses.erase(lease->data()), 1);
    held.push_back(std::move(*lease));
  }
  EXPECT_TRUE(addresses.empty());
  EXPECT_FALSE(pool.tryAcquire());
}

}  // namespace
}  // namespace hf3fs::meta_cache_directory::test
