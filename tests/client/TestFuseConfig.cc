#include <folly/ScopeGuard.h>
#include <folly/experimental/coro/Baton.h>
#include <folly/synchronization/Baton.h>
#include <gtest/gtest.h>

#include "fuse/FuseConfig.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::test {

TEST(TestFuseConfig, ParallelDiropsDisabledByDefault) {
  fuse::FuseConfig config;
  EXPECT_FALSE(config.enable_parallel_dirops());
}

TEST(TestFuseConfig, ParallelDiropsRequiresRestart) {
  fuse::FuseConfig config;
  ASSERT_TRUE(config.update(toml::parse("enable_parallel_dirops = true"), false));
  EXPECT_TRUE(config.enable_parallel_dirops());
  EXPECT_FALSE(config.update(toml::parse("enable_parallel_dirops = false"), true));
  EXPECT_TRUE(config.enable_parallel_dirops());
  ASSERT_TRUE(config.update(toml::parse("enable_parallel_dirops = false"), false));
  EXPECT_FALSE(config.enable_parallel_dirops());
}

TEST(TestFuseConfig, SharedPoolSizeOverridesRdmaBufPoolSize) {
  fuse::FuseConfig config;
  EXPECT_FALSE(config.io_bufs().shared_pool_size().has_value());
  EXPECT_EQ(config.sharedPoolSize(), 1024u);
  ASSERT_TRUE(config.update(toml::parse("rdma_buf_pool_size = 8"), false));
  EXPECT_EQ(config.sharedPoolSize(), 8u);
  ASSERT_TRUE(config.update(toml::parse("io_bufs.shared_pool_size = 16"), false));
  EXPECT_EQ(config.sharedPoolSize(), 16u);
  ASSERT_TRUE(config.update(toml::parse("rdma_buf_pool_size = 32"), false));
  EXPECT_EQ(config.sharedPoolSize(), 16u);  // the io_bufs setting wins
}

TEST(TestFuseConfig, PoolSizesArePositiveAndStartupOnly) {
  fuse::FuseConfig config;
  EXPECT_EQ(config.io_bufs().write_pool_size(), 64u);
  EXPECT_FALSE(config.update(toml::parse("io_bufs.shared_pool_size = 0"), false));
  EXPECT_FALSE(config.update(toml::parse("io_bufs.write_pool_size = 0"), false));
  EXPECT_FALSE(config.update(toml::parse("io_bufs.shared_pool_size = 16"), true));
  EXPECT_FALSE(config.update(toml::parse("io_bufs.write_pool_size = 16"), true));
  EXPECT_FALSE(config.io_bufs().shared_pool_size().has_value());
  EXPECT_EQ(config.io_bufs().write_pool_size(), 64u);
}

TEST(TestFuseConfig, WritePoolWaitWhenFullIsOnByDefaultAndHotUpdated) {
  fuse::FuseConfig config;
  EXPECT_TRUE(config.io_bufs().write_pool_wait_when_full());
  ASSERT_TRUE(config.update(toml::parse("io_bufs.write_pool_wait_when_full = false"), true));
  EXPECT_FALSE(config.io_bufs().write_pool_wait_when_full());
}

TEST(TestFuseConfig, WritePoolThresholdMustExceed128KiB) {
  fuse::FuseConfig config;
  EXPECT_EQ(config.io_bufs().write_pool_threshold(), 2_MB);
  EXPECT_FALSE(config.update(toml::parse("io_bufs.write_pool_threshold = 0"), false));
  EXPECT_FALSE(config.update(toml::parse("io_bufs.write_pool_threshold = '128KB'"), false));
  EXPECT_FALSE(config.update(toml::parse("io_bufs.write_pool_threshold = '128KB'"), true));
  EXPECT_EQ(config.io_bufs().write_pool_threshold(), 2_MB);
  ASSERT_TRUE(config.update(toml::parse("io_bufs.write_pool_threshold = '256KB'"), true));
  EXPECT_EQ(config.io_bufs().write_pool_threshold(), 256_KB);
}

TEST(TestFuseConfig, MaxReadaheadLivesInIoBufsAndIsStartupOnly) {
  fuse::FuseConfig config;
  EXPECT_EQ(config.io_bufs().max_readahead(), 1_MB);
  EXPECT_FALSE(config.update(toml::parse("io_bufs.max_readahead = '16MB'"), true));
  EXPECT_EQ(config.io_bufs().max_readahead(), 1_MB);
  ASSERT_TRUE(config.update(toml::parse("io_bufs.max_readahead = '256KB'"), false));
  EXPECT_EQ(config.io_bufs().max_readahead(), 256_KB);
  // The old top-level key still loads and changes nothing.
  ASSERT_TRUE(config.update(toml::parse("max_readahead = '1MB'"), false));
  EXPECT_TRUE(config.update(toml::parse("max_readahead = '2MB'"), true));
  EXPECT_EQ(config.io_bufs().max_readahead(), 256_KB);
}

TEST(TestFuseConfig, CloneFdIsOnByDefaultAndStartupOnly) {
  fuse::FuseConfig config;
  EXPECT_TRUE(config.clone_fd());
  EXPECT_FALSE(config.update(toml::parse("clone_fd = false"), true));
  EXPECT_TRUE(config.clone_fd());
  ASSERT_TRUE(config.update(toml::parse("clone_fd = false"), false));
  EXPECT_FALSE(config.clone_fd());
}

TEST(TestFuseConfig, ReadAtimeUsesExistingRelatimeThreshold) {
  fuse::FuseConfig config;
  EXPECT_EQ(config.relatime_threshold(), 1_d);
  EXPECT_FALSE(config.meta().atime_collector().enable());
  ASSERT_TRUE(config.update(toml::parse("relatime_threshold = '2h'"), true));
  EXPECT_EQ(config.relatime_threshold(), 2_h);
}

TEST(TestFuseConfig, ReadSessionReportsCanBeEnabledOnReadOnlyMounts) {
  fuse::FuseConfig config;
  EXPECT_FALSE(config.read_sessions().enable());
  EXPECT_EQ(config.read_sessions().report_interval(), 1_min);
  ASSERT_OK(config.atomicallyUpdate(std::string_view(R"(
    readonly = true
    periodic_sync.enable = false
    read_sessions.enable = true
    read_sessions.report_interval = '30s'
  )"),
                                    true));
  EXPECT_TRUE(config.readonly());
  EXPECT_FALSE(config.periodic_sync().enable());
  EXPECT_TRUE(config.read_sessions().enable());
  EXPECT_EQ(config.read_sessions().report_interval(), 30_s);
  ASSERT_OK(config.atomicallyUpdate(std::string_view("read_sessions.enable = false"), true));
  EXPECT_FALSE(config.read_sessions().enable());
  ASSERT_OK(config.atomicallyUpdate(std::string_view("read_sessions.enable = true"), true));
  EXPECT_TRUE(config.read_sessions().enable());
  ASSERT_OK(config.atomicallyUpdate(std::string_view("read_sessions.report_interval = '15s'"), true));
  EXPECT_EQ(config.read_sessions().report_interval(), 15_s);
  EXPECT_FALSE(config.atomicallyUpdate(std::string_view("read_sessions.report_interval = '0s'"), true));
  EXPECT_EQ(config.read_sessions().report_interval(), 15_s);
  ASSERT_OK(config.atomicallyUpdate(std::string_view("read_sessions.report_interval = '2min'"), true));
  EXPECT_FALSE(config.atomicallyUpdate(std::string_view("read_sessions.report_interval = '121s'"), true));
  EXPECT_FALSE(config.atomicallyUpdate(std::string_view("read_sessions.report_interval = '5min'"), true));
  EXPECT_FALSE(config.atomicallyUpdate(std::string_view("read_sessions.report_interval = '6min'"), true));
  EXPECT_EQ(config.read_sessions().report_interval(), 2_min);

  EXPECT_EQ(config.read_sessions().min_open_age(), 30_s);
  ASSERT_OK(config.atomicallyUpdate(std::string_view("read_sessions.min_open_age = '0s'"), true));
  EXPECT_EQ(config.read_sessions().min_open_age(), 0_s);
  ASSERT_OK(config.atomicallyUpdate(std::string_view("read_sessions.min_open_age = '1min'"), true));
  EXPECT_FALSE(config.atomicallyUpdate(std::string_view("read_sessions.min_open_age = '61s'"), true));
  EXPECT_EQ(config.read_sessions().min_open_age(), 1_min);
}

TEST(TestFuseConfig, AsyncExecutorShardsRequireRestartAndPreserveTotals) {
  fuse::FuseConfig config;
  EXPECT_EQ(config.async_fuse_executor_shards(), 1);
  ASSERT_OK(config.atomicallyUpdate(std::string_view("async_fuse_executor_shards = 2"), false));
  EXPECT_EQ(config.async_fuse_worker().threads_num(), 32);
  EXPECT_EQ(config.async_fuse_worker().coroutines_num(), 256);
  EXPECT_FALSE(config.atomicallyUpdate(std::string_view("async_fuse_executor_shards = 1"), true));
  EXPECT_EQ(config.async_fuse_executor_shards(), 2);
  EXPECT_FALSE(config.atomicallyUpdate(std::string_view("async_fuse_executor_shards = 0"), false));
}

TEST(TestFuseConfig, AsyncExecutorShardsRejectTooFewThreads) {
  fuse::FuseConfig config;
  ASSERT_OK(config.atomicallyUpdate(std::string_view("async_fuse_executor_shards = 2"), false));
  EXPECT_FALSE(config.atomicallyUpdate(std::string_view("async_fuse_worker.threads_num = 1"), true));
  EXPECT_EQ(config.async_fuse_worker().threads_num(), 32);
  ASSERT_OK(config.atomicallyUpdate(std::string_view("async_fuse_worker.threads_num = 3"), true));
  EXPECT_EQ(config.async_fuse_worker().threads_num(), 3);
}

TEST(TestFuseConfig, ExecutorShardsValidateClientBackgroundThreads) {
  fuse::FuseConfig config;
  EXPECT_FALSE(config.atomicallyUpdate(std::string_view("async_fuse_executor_shards = 3"), false));
  EXPECT_EQ(config.async_fuse_executor_shards(), 1);
  ASSERT_OK(config.atomicallyUpdate(std::string_view(R"(
    async_fuse_executor_shards = 2
    client.thread_pool.num_bg_threads = 5
  )"),
                                    false));
  EXPECT_FALSE(config.atomicallyUpdate(std::string_view("client.thread_pool.num_bg_threads = 1"), false));
  EXPECT_EQ(config.client().thread_pool().num_bg_threads(), 5);
  EXPECT_FALSE(config.atomicallyUpdate(std::string_view("client.thread_pool.num_bg_threads = 6"), true));
  EXPECT_FALSE(config.atomicallyUpdate(std::string_view(R"(
    client.thread_pool.bg_thread_pool_stratetry = 'GROUP_WAITING_4'
  )"),
                                       false));
  ASSERT_OK(config.atomicallyUpdate(std::string_view(R"(
    client.thread_pool.num_bg_threads = 12
    client.thread_pool.bg_thread_pool_stratetry = 'GROUP_WAITING_4'
  )"),
                                    false));
}

TEST(TestFuseConfig, UsrBioClientExecutorsPreserveWorkersAndResumeOnTheirShard) {
  for (auto shards : {1u, 2u}) {
    fuse::FuseConfig config;
    auto settings = fmt::format(R"(
      async_fuse_executor_shards = {}
      batch_io_coros = 6
      client.thread_pool.num_bg_threads = 5
    )",
                                shards);
    ASSERT_OK(config.atomicallyUpdate(std::string_view(settings), false));
    net::Client client(config.client(), "Cli", config.async_fuse_executor_shards());
    auto &tp = client.tpg().bgThreadPool();
    ASSERT_EQ(tp.size(), shards);
    EXPECT_EQ(tp.getPoolStats().threadCount, 5);
    EXPECT_EQ(client.tpg().procThreadPool().size(), 1);
    EXPECT_EQ(client.tpg().ioThreadPool().size(), 1);
    EXPECT_EQ(client.tpg().procThreadPool().getPoolStats().threadCount, 2);
    EXPECT_EQ(client.tpg().ioThreadPool().getPoolStats().threadCount, 2);

    folly::Baton<> started;
    folly::coro::Baton resume;
    std::atomic<int> count{};
    std::atomic<int> correctExecutor{};
    std::vector<folly::SemiFuture<Void>> workers;
    auto worker = [&](folly::Executor *expected) -> CoTask<Void> {
      if (co_await folly::coro::co_current_executor == expected) ++correctExecutor;
      if (++count == config.batch_io_coros()) started.post();
      co_await resume;
      // IO ring workers also reschedule after being woken by a watcher.
      co_await folly::coro::co_reschedule_on_current_executor;
      if (co_await folly::coro::co_current_executor == expected) ++correctExecutor;
      co_return Void{};
    };
    SCOPE_EXIT {
      resume.post();
      for (auto &future : workers) std::move(future).get();
      client.stopAndJoin();
    };
    for (int i = 0; i < config.batch_io_coros(); ++i) {
      auto *exec = &tp.get(i % tp.size());
      workers.push_back(worker(exec).scheduleOn(exec).start());
    }
    ASSERT_TRUE(started.try_wait_for(std::chrono::seconds(10)));
    resume.post();
    for (auto &future : workers) future.wait();
    EXPECT_EQ(correctExecutor, 2 * config.batch_io_coros());
  }
}

}  // namespace hf3fs::test
