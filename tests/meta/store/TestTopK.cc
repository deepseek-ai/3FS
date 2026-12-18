#include <gtest/gtest.h>
#include <thread>
#include <vector>

#include "meta/store/Utils.h"

namespace hf3fs::meta::server {
namespace {

TEST(TestMetaTopK, DisabledByDefaultAndReset) {
  TopK topk("test");
  topk.add(InodeId(100), 50);
  EXPECT_EQ(topk.count(InodeId(100)), 0u);

  TopK::Config cfg;
  cfg.set_k(3);
  cfg.set_sample(1.0);
  cfg.set_threshold(10);

  // First log initializes the sketch and activates tracking for the next interval.
  EXPECT_TRUE(topk.collectAndReset(cfg).empty());

  topk.add(InodeId(10), 50);
  topk.add(InodeId(20), 200);
  topk.add(InodeId(30), 100);
  topk.add(InodeId(40), 20);
  topk.add(InodeId(50), 0);

  EXPECT_GE(topk.count(InodeId(20)), 200u);
  EXPECT_GE(topk.count(InodeId(30)), 100u);

  auto top = topk.collectAndReset(cfg);
  ASSERT_EQ(top.size(), 3u);
  EXPECT_EQ(top[0].first, InodeId(20));
  EXPECT_GE(top[0].second, 200u);
  EXPECT_EQ(top[1].first, InodeId(30));
  EXPECT_GE(top[1].second, 100u);
  EXPECT_EQ(top[2].first, InodeId(10));
  EXPECT_GE(top[2].second, 50u);

  // Sketch and candidate set are reset for the next interval.
  EXPECT_EQ(topk.count(InodeId(20)), 0u);
  EXPECT_TRUE(topk.collectAndReset(cfg).empty());
}

TEST(TestMetaTopK, ConcurrentAddAndDisable) {
  TopK topk("concurrent");
  TopK::Config cfg;
  cfg.set_k(5);
  cfg.set_sample(1.0);
  cfg.set_threshold(50);
  topk.log(cfg);

  constexpr int kThreads = 4;
  constexpr int kIters = 100;
  std::vector<std::thread> workers;
  workers.reserve(kThreads);
  for (int t = 0; t < kThreads; ++t) {
    workers.emplace_back([&] {
      for (int i = 0; i < kIters; ++i) {
        topk.add(InodeId(42), 2);
      }
    });
  }
  for (auto &w : workers) {
    w.join();
  }

  auto top = topk.collectAndReset(cfg);
  ASSERT_FALSE(top.empty());
  EXPECT_EQ(top[0].first, InodeId(42));
  EXPECT_GE(top[0].second, static_cast<size_t>(kThreads * kIters * 2));

  cfg.set_k(0);
  topk.log(cfg);
  topk.add(InodeId(42), 1000);
  EXPECT_EQ(topk.count(InodeId(42)), 0u);
}

}  // namespace
}  // namespace hf3fs::meta::server
