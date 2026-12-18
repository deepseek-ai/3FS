#include <folly/futures/Barrier.h>
#include <future>
#include <gtest/gtest.h>
#include <type_traits>
#include <utility>
#include <vector>

#include "client/storage/StorageClientImpl.h"

namespace hf3fs::storage::client {
namespace {

using Limit = StorageClientImpl::OperationConcurrencyLimit;
using HotLimit = StorageClientImpl::HotLoadOperationConcurrencyLimit;
using ReadLimit = StorageClientImpl::ReadOperationConcurrencyLimit;

template <typename T>
class OperationConcurrencyLimitTest : public ::testing::Test {};

using LimitTypes = ::testing::Types<HotLimit, ReadLimit>;
TYPED_TEST_SUITE(OperationConcurrencyLimitTest, LimitTypes);

TYPED_TEST(OperationConcurrencyLimitTest, ConcurrentFirstLookupsShareState) {
  constexpr int workers = 8;
  StorageClient::HotLoadOperationConcurrency config;
  config.set_max_concurrent_requests_per_server(4);
  TypeParam limit(config);
  Limit &base = limit;
  folly::futures::Barrier start(workers);
  using Result = std::pair<Limit::PerServerState *, Semaphore *>;
  std::vector<std::future<Result>> futures;
  for (int i = 0; i < workers; ++i) {
    futures.push_back(std::async(std::launch::async, [&] {
      start.wait().get();
      // First publication through the base API must still use the read factory.
      auto &semaphore = base.getPerServerSemaphore(NodeId(1));
      return Result{&base.getPerServerState(NodeId(1)), &semaphore};
    }));
  }
  std::vector<Result> results;
  for (auto &future : futures) results.push_back(future.get());
  auto *readState = dynamic_cast<Limit::PerServerStateWithRQ *>(&base.getPerServerState(NodeId(1)));
  if constexpr (std::is_same_v<TypeParam, ReadLimit>) {
    ASSERT_NE(readState, nullptr);
  } else {
    EXPECT_EQ(readState, nullptr);
  }
  auto &state = limit.getPerServerState(NodeId(1));
  for (auto [found, semaphore] : results) {
    EXPECT_EQ(found, &state);
    EXPECT_EQ(semaphore, &state.semaphore);
  }
  auto &other = limit.getPerServerState(NodeId(2));
  EXPECT_NE(&other, &state);
  EXPECT_NE(&other.semaphore, &state.semaphore);
  if constexpr (std::is_same_v<TypeParam, ReadLimit>) {
    EXPECT_NE(&state.reads, &state.multiReads);
    EXPECT_NE(&state.reads, &other.reads);
  }
}

TYPED_TEST(OperationConcurrencyLimitTest, HotUpdatesPreserveStateAndInitializeNewNodes) {
  StorageClient::HotLoadOperationConcurrency config;
  config.set_max_concurrent_requests_per_server(2);
  TypeParam limit(config);
  auto &state = limit.getPerServerState(NodeId(1));
  auto *readState = dynamic_cast<Limit::PerServerStateWithRQ *>(&state);
  auto *reads = readState ? &readState->reads : nullptr;
  auto *multiReads = readState ? &readState->multiReads : nullptr;
  EXPECT_EQ(state.semaphore.getUsableTokens(), 2);
  ASSERT_TRUE(state.semaphore.try_wait());
  ASSERT_TRUE(state.semaphore.try_wait());
  EXPECT_FALSE(state.semaphore.try_wait());

  ASSERT_TRUE(config.update(toml::parse("max_concurrent_requests_per_server = 1")));
  EXPECT_EQ(state.semaphore.getUsableTokens(), 1);
  EXPECT_EQ(state.semaphore.getDeficit(), 1);
  EXPECT_FALSE(state.semaphore.try_wait());
  state.semaphore.signal();
  EXPECT_EQ(state.semaphore.getDeficit(), 0);
  EXPECT_FALSE(state.semaphore.try_wait());
  state.semaphore.signal();
  ASSERT_TRUE(state.semaphore.try_wait());
  EXPECT_FALSE(state.semaphore.try_wait());
  state.semaphore.signal();
  auto &second = limit.getPerServerState(NodeId(2));
  EXPECT_EQ(second.semaphore.getUsableTokens(), 1);

  ASSERT_TRUE(config.update(toml::parse("max_concurrent_requests_per_server = 3")));
  auto &third = limit.getPerServerState(NodeId(3));
  for (auto *entry : {&state, &second, &third}) {
    EXPECT_EQ(entry->semaphore.getUsableTokens(), 3);
    for (int i = 0; i < 3; ++i) ASSERT_TRUE(entry->semaphore.try_wait());
    EXPECT_FALSE(entry->semaphore.try_wait());
    for (int i = 0; i < 3; ++i) entry->semaphore.signal();
  }
  EXPECT_EQ(&state, &limit.getPerServerState(NodeId(1)));
  EXPECT_EQ(&state.semaphore, &limit.getPerServerSemaphore(NodeId(1)));
  auto *current = dynamic_cast<Limit::PerServerStateWithRQ *>(&limit.getPerServerState(NodeId(1)));
  EXPECT_EQ(current, readState);
  if (current) {
    EXPECT_EQ(&current->reads, reads);
    EXPECT_EQ(&current->multiReads, multiReads);
  }
}

TYPED_TEST(OperationConcurrencyLimitTest, ConcurrentCreationDoesNotMissHotUpdates) {
  constexpr uint32_t nodes = 32;
  for (int round = 0; round < 8; ++round) {
    SCOPED_TRACE(round);
    StorageClient::HotLoadOperationConcurrency config;
    config.set_max_concurrent_requests_per_server(1);
    TypeParam limit(config);
    Limit &base = limit;
    folly::futures::Barrier start(2);
    auto creator = std::async(std::launch::async, [&] {
      start.wait().get();
      for (uint32_t node = 1; node <= nodes; ++node) base.getPerServerState(NodeId(node));
    });
    start.wait().get();
    ASSERT_TRUE(config.update(toml::parse("max_concurrent_requests_per_server = 3")));
    creator.get();
    for (uint32_t node = 1; node <= nodes; ++node) {
      auto &state = base.getPerServerState(NodeId(node));
      EXPECT_EQ(state.semaphore.getUsableTokens(), 3);
      EXPECT_EQ(&state.semaphore, &limit.getPerServerSemaphore(NodeId(node)));
      if constexpr (std::is_same_v<TypeParam, ReadLimit>) {
        ASSERT_NE(dynamic_cast<Limit::PerServerStateWithRQ *>(&state), nullptr);
        EXPECT_EQ(&state, &limit.getPerServerState(NodeId(node)));
      } else {
        EXPECT_EQ(dynamic_cast<Limit::PerServerStateWithRQ *>(&state), nullptr);
      }
    }
  }
}

}  // namespace
}  // namespace hf3fs::storage::client
