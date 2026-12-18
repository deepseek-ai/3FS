#include <algorithm>
#include <array>
#include <fcntl.h>
#include <folly/ScopeGuard.h>
#include <folly/executors/ManualExecutor.h>
#include <folly/experimental/coro/Baton.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <limits>
#include <string>

#include "common/monitor/Monitor.h"
#include "meta/store/Inode.h"
#include "meta/store/Operation.h"
#include "tests/meta/MetaTestBase.h"

namespace hf3fs::meta::server {
namespace {

class TestBatchStatReads : public MetaTestBase<kv::mem::MemKV> {
 protected:
  kv::mem::MemKV &memory() { return dynamic_cast<kv::MemKVEngine &>(*kvEngine()).getKV(); }
};

class CountingExecutor : public folly::ManualExecutor {
 public:
  void add(folly::Func task) override {
    ++submissions;
    folly::ManualExecutor::add(std::move(task));
  }
  size_t submissions = 0;
};

class OrderedReadTransaction : public kv::MemTransaction {
 public:
  explicit OrderedReadTransaction(kv::mem::MemKV &kv)
      : kv::MemTransaction(kv) {}

  CoTryTask<std::optional<String>> snapshotGet(std::string_view key) override {
    const auto index = started++;
    ++active;
    peak = std::max(peak, active);
    SCOPE_EXIT { --active; };
    co_await gates.at(index);
    co_return co_await kv::MemTransaction::snapshotGet(key);
  }

  std::array<folly::coro::Baton, 5> gates;
  size_t started = 0;
  size_t active = 0;
  size_t peak = 0;
};

TEST_F(TestBatchStatReads, BatchStatKeepsConcurrencyAndOrderWithoutExtraSubmissions) {
  MockCluster::Config config;
  config.set_num_meta(1);
  config.mock_meta().set_batch_stat_concurrent(2);
  auto cluster = createMockCluster(config);
  auto &meta = cluster.meta().getOperator();
  auto first = folly::coro::blockingWait(meta.create({SUPER_USER, "first", {}, O_RDONLY, p644}));
  auto second = folly::coro::blockingWait(meta.create({SUPER_USER, "second", {}, O_RDONLY, p644}));
  ASSERT_OK(first);
  ASSERT_OK(second);
  const auto missing = InodeId(std::numeric_limits<uint32_t>::max());
  BatchStatReq req(SUPER_USER, {first->stat.id, second->stat.id, first->stat.id, missing, second->stat.id});
  auto op = cluster.meta().getStore().batchStat(req);
  OrderedReadTransaction txn(memory());
  auto &collector = monitor::Monitor::getDefaultInstance().getCollector();
  std::vector<monitor::Sample> samples;
  collector.collectAll(0, samples, false);
  samples.clear();
  CountingExecutor executor;
  // Keep the executor alive so its final keep-alive release does not enqueue a no-op in the measured interval.
  auto keepAlive = folly::getKeepAliveToken(&executor);
  auto future = op->run(txn).scheduleOn(&executor).start();
  SCOPE_EXIT {
    for (auto &gate : txn.gates) gate.post();
    executor.drain();
  };
  executor.drain();
  EXPECT_EQ(txn.started, 2);
  EXPECT_EQ(txn.active, 2);
  EXPECT_EQ(executor.submissions, 1);  // Only the root task, no child start() submissions.
  EXPECT_FALSE(future.isReady());
  txn.gates[1].post();
  executor.drain();
  EXPECT_EQ(txn.started, 2);  // Do not start the next batch until this one completes.
  txn.gates[0].post();
  executor.drain();
  EXPECT_EQ(txn.started, 4);
  txn.gates[3].post();
  txn.gates[2].post();
  executor.drain();
  EXPECT_EQ(txn.started, 5);
  txn.gates[4].post();
  executor.drain();
  EXPECT_EQ(txn.peak, 2);
  EXPECT_EQ(txn.active, 0);
  EXPECT_EQ(executor.submissions, 6);  // Root + one resume for each asynchronous read.
  ASSERT_TRUE(future.isReady());
  auto result = std::move(future).get();
  ASSERT_OK(result);
  ASSERT_EQ(result->inodes.size(), req.inodeIds.size());
  for (size_t i : {0u, 1u, 2u, 4u}) {
    ASSERT_TRUE(result->inodes[i].has_value());
    EXPECT_EQ(result->inodes[i]->id, req.inodeIds[i]);
  }
  EXPECT_FALSE(result->inodes[3].has_value());
  collector.collectAll(0, samples, false);
  auto count = [&](const std::string &name) {
    int64_t value = 0;
    for (const auto &sample : samples) {
      if (sample.name != "meta_server." + name || !sample.isNumber()) continue;
      EXPECT_EQ(sample.tags.find("tag"), sample.tags.end());
      value += sample.number();
    }
    return value;
  };
  EXPECT_EQ(count("inode_load"), 5);  // Includes duplicates and a missing key.
  EXPECT_EQ(count("batch_stat_items"), 5);
  EXPECT_EQ(count("batch_stat_file"), 4);
  EXPECT_EQ(count("batch_stat_missing"), 1);
  EXPECT_EQ(count("batch_stat_dir"), 0);
  EXPECT_EQ(count("batch_stat_symlink"), 0);
  EXPECT_EQ(count("batch_stat_error"), 0);
}

TEST_F(TestBatchStatReads, SerialAndEmptyBatches) {
  MockCluster::Config config;
  config.set_num_meta(1);
  config.mock_meta().set_batch_stat_concurrent(1);
  auto cluster = createMockCluster(config);
  auto created =
      folly::coro::blockingWait(cluster.meta().getOperator().create({SUPER_USER, "file", {}, O_RDONLY, p644}));
  ASSERT_OK(created);
  auto missing = InodeId(std::numeric_limits<uint32_t>::max());
  for (bool empty : {false, true}) {
    BatchStatReq req(SUPER_USER, empty ? std::vector<InodeId>{} : std::vector<InodeId>{created->stat.id, missing});
    auto op = cluster.meta().getStore().batchStat(req);
    OrderedReadTransaction txn(memory());
    CountingExecutor executor;
    auto keepAlive = folly::getKeepAliveToken(&executor);
    auto future = op->run(txn).scheduleOn(&executor).start();
    SCOPE_EXIT {
      for (auto &gate : txn.gates) gate.post();
      executor.drain();
    };
    executor.drain();
    if (!empty) {
      EXPECT_EQ(txn.started, 1);
      EXPECT_FALSE(future.isReady());
      txn.gates[0].post();
      executor.drain();
      EXPECT_EQ(txn.started, 2);
      EXPECT_EQ(txn.peak, 1);
      EXPECT_FALSE(future.isReady());
      txn.gates[1].post();
      executor.drain();
    }
    ASSERT_TRUE(future.isReady());
    auto result = std::move(future).get();
    ASSERT_OK(result);
    ASSERT_EQ(result->inodes.size(), req.inodeIds.size());
    EXPECT_EQ(executor.submissions, empty ? 1 : 3);
    if (!empty) {
      ASSERT_TRUE(result->inodes[0]);
      EXPECT_EQ(result->inodes[0]->id, created->stat.id);
      EXPECT_FALSE(result->inodes[1]);
    }
  }
}

struct DriverCounts {
  int runs = 0;
  int retries = 0;
  int finishes = 0;
  int commits = 0;
  int resets = 0;
};

class DriverTransaction : public kv::MemTransaction {
 public:
  DriverTransaction(kv::mem::MemKV &kv, DriverCounts &counts)
      : kv::MemTransaction(kv),
        counts_(counts) {}
  CoTryTask<void> commit() override {
    ++counts_.commits;
    return kv::MemTransaction::commit();
  }
  void reset() override {
    ++counts_.resets;
    kv::MemTransaction::reset();
  }

 private:
  DriverCounts &counts_;
};

class DriverOperation : public IOperation<StatRsp> {
 public:
  DriverOperation(DriverCounts &counts, bool readonly)
      : counts_(counts),
        readonly_(readonly) {}
  bool isReadOnly() override { return readonly_; }
  CoTryTask<StatRsp> run(IReadWriteTransaction &) override {
    if (++counts_.runs == 1) co_return makeError(TransactionCode::kConflict);
    co_return StatRsp{};
  }
  void retry(const Status &) override { ++counts_.retries; }
  void finish(const Result<StatRsp> &result) override {
    ++counts_.finishes;
    EXPECT_FALSE(result.hasError());
  }

 private:
  DriverCounts &counts_;
  bool readonly_;
};

TEST_F(TestBatchStatReads, DriverRetriesAndOnlyCommitsWrites) {
  for (bool readonly : {true, false}) {
    DriverCounts counts;
    DriverOperation op(counts, readonly);
    const Void req;
    OperationDriver<StatRsp, Void> driver(op, req);
    auto result =
        folly::coro::blockingWait(driver.run(std::make_unique<DriverTransaction>(memory(), counts), {}, false));
    ASSERT_OK(result);
    EXPECT_EQ(counts.runs, 2);
    EXPECT_EQ(counts.retries, 1);
    EXPECT_EQ(counts.finishes, 1);
    EXPECT_EQ(counts.resets, 1);
    EXPECT_EQ(counts.commits, readonly ? 0 : 1);
  }
}

}  // namespace
}  // namespace hf3fs::meta::server
