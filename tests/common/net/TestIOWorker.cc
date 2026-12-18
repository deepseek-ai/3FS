#include <folly/net/NetworkSocket.h>
#include <gtest/gtest.h>

#include "common/net/IOWorker.h"
#include "common/net/Network.h"
#include "common/net/Processor.h"
#include "common/net/Transport.h"

namespace hf3fs::net {

TEST(TestIOWorker, Normal) {
  CPUExecutorGroup procExecutor(2, "");
  CPUExecutorGroup ioExecutor(2, "");
  folly::IOThreadPoolExecutor connExecutor(2);
  serde::Services serdeServices;
  Processor::Config processorConfig{};
  Processor processor(serdeServices, procExecutor, processorConfig);

  IOWorker::Config ioWorkerConfig{};
  IOWorker ioWorker(processor, ioExecutor, connExecutor, ioWorkerConfig);

  ASSERT_TRUE(ioWorker.start("Test"));
}

TEST(TestIOWorker, RdmaPollIntervalSupportsValidatedHotUpdates) {
  IOWorker::Config config;
  auto getter = config.rdma_poll_interval_getter();
  for (auto &[text, value] :
       std::vector<std::pair<const char *, Duration>>{{"0ns", 0_ns}, {"1ms", 1_ms}, {"5ms", 5_ms}, {"10s", 10_s}}) {
    SCOPED_TRACE(text);
    ASSERT_TRUE(config.update(toml::table{{"rdma_poll_interval", text}}, true));
    EXPECT_EQ(config.rdma_poll_interval(), value);
    EXPECT_EQ(getter(), value);
  }

  for (auto text : {"-1ms", "1ns", "999us"}) {
    SCOPED_TRACE(text);
    EXPECT_FALSE(config.update(toml::table{{"rdma_poll_interval", text}}, true));
    EXPECT_EQ(config.rdma_poll_interval(), 10_s);
    EXPECT_EQ(getter(), 10_s);
  }
}

}  // namespace hf3fs::net
