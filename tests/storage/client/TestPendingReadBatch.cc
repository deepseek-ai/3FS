#include <folly/CancellationToken.h>
#include <folly/ScopeGuard.h>
#include <folly/executors/ManualExecutor.h>
#include <gtest/gtest.h>

#include "client/storage/StorageClientHelper.h"
#include "client/storage/StorageClientImpl.h"
#include "common/utils/RequestInfo.h"
#include "tests/lib/UnitTestFabric.h"

namespace hf3fs::storage::client {
namespace {

class RecordingReadClient : public StorageClientImpl {
 public:
  RecordingReadClient(const Config &config, test::FakeMgmtdClient &mgmtd)
      : StorageClientImpl(ClientId::random(), config, *mgmtd.asCommon()) {}

  template <typename Op>
  CoTask<bool> submit(ClientRequestContext &ctx,
                      std::vector<Op *> ops,
                      const ReadOptions &options,
                      NodeId node = NodeId(1)) {
    for (auto op : ops) op->routingTarget.targetInfo.nodeId = node;
    co_await processReadBatches(ctx, nullptr, ops, ctx.userInfo, options);
    co_return true;
  }

  Semaphore &perServer(NodeId node = NodeId(1)) { return readConcurrencyLimit_.getPerServerSemaphore(node); }
  auto &perServerState(NodeId node = NodeId(1)) { return readConcurrencyLimit_.getPerServerState(node); }
  Semaphore &global() { return readConcurrencyLimit_.getConcurrencySemaphore(); }

  CoTask<void> retry(ClientRequestContext &ctx,
                     std::vector<ReadIO *> ops,
                     const ReadOptions &options,
                     const RetryOptions &retryOptions) {
    auto send = [&](const std::vector<ReadIO *> &pending) -> CoTryTask<void> {
      for (auto op : pending) op->routingTarget.targetInfo.nodeId = NodeId(1);
      co_await processReadBatches(ctx, nullptr, pending, ctx.userInfo, options);
      co_return Void{};
    };
    co_await sendOpsWithRetry<ReadIO>(ctx, ops, send, retryOptions);
  }

  struct Sent {
    MethodType method;
    NodeId node;
    std::vector<ReadIO *> reads;
  };
  std::vector<Sent> sent;
  bool throwOnSend = false;
  bool sendResult = true;
  folly::coro::Baton *holdSend = nullptr;
  std::function<void(const std::vector<ReadIO *> &)> complete;
  size_t active = 0;
  size_t maxActive = 0;
  folly::CancellationToken lastSendCancellation;
  folly::Executor *lastSendExecutor = nullptr;

 protected:
  CoTask<bool> sendReadBatch(ClientRequestContext &ctx,
                             NodeId node,
                             const std::vector<ReadIO *> &reads,
                             const ReadBatchParams &) override {
    lastSendCancellation = co_await folly::coro::co_current_cancellation_token;
    lastSendExecutor = co_await folly::coro::co_current_executor;
    sent.push_back({ctx.methodType, node, reads});
    maxActive = std::max(maxActive, ++active);
    SCOPE_EXIT { --active; };
    if (throwOnSend) throw std::runtime_error("injected send failure");
    if (holdSend) co_await *holdSend;
    if (complete) {
      complete(reads);
      co_return sendResult;
    } else {
      for (auto read : reads) read->setResult(IOResult(read->length, ChunkVer(0), ChunkVer(0)));
    }
    co_return true;
  }
};

class TestPendingReadBatch : public ::testing::Test {
 protected:
  TestPendingReadBatch()
      : mgmtd_(std::make_shared<flat::RoutingInfo>()),
        client_(config_, mgmtd_) {
    config_.set_max_inline_read_bytes(0);
    config_.traffic_control().set_merge_pending_read_batches(true);
    config_.traffic_control().read().set_max_batch_size(4);
    config_.traffic_control().read().set_max_batch_bytes(16);
    config_.traffic_control().read().set_max_concurrent_requests(4);
    config_.traffic_control().read().set_max_concurrent_requests_per_server(4);
    client_.global().changeUsableTokens(4);
    client_.perServer().changeUsableTokens(4);
  }

  ReadIO read(uint32_t length = 4, bool inlined = false) {
    return client_.createReadIO(ChainId(1), ChunkId(1, nextChunk_++), 0, length, &data_, inlined ? nullptr : &buffer_);
  }

  std::unique_ptr<ClientRequestContext> context(StorageClient::MethodType method = StorageClient::MethodType::batchRead,
                                                flat::UserInfo user = {}) {
    return std::make_unique<ClientRequestContext>(method, user, nullptr, config_, 1, 0, 1_s);
  }

  StorageClient::Config config_;
  test::FakeMgmtdClient mgmtd_;
  RecordingReadClient client_;
  ReadOptions options_;
  folly::ManualExecutor executor_;
  // The recording sender never dereferences the dummy registered buffer.
  IOBuffer buffer_{net::RDMABuf{}};
  uint8_t data_ = 0;
  uint64_t nextChunk_ = 0;
};

TEST(StorageClientBatchPacking, DefaultsToBalancedForAllOperations) {
  StorageClient::TrafficControlConfig config;
  EXPECT_FALSE(config.merge_pending_read_batches());
  for (auto *op :
       {&config.read(), &config.write(), &config.query(), &config.remove(), &config.truncate(), &config.copy()}) {
    EXPECT_EQ(op->batch_packing_mode(), StorageClient::BatchPackingMode::Balanced);
  }
  EXPECT_FALSE(config.read().update(toml::parse("batch_packing_mode = 'Unknown'")));
  EXPECT_EQ(config.read().batch_packing_mode(), StorageClient::BatchPackingMode::Balanced);
}

TEST_F(TestPendingReadBatch, PerServerQueuesKeepNodesAndReadKindsSeparate) {
  client_.global().changeUsableTokens(0);
  auto first = read();
  auto second = read();
  std::array<ReadIO, 1> nested{read()};
  auto multi = client_.createMultiReadIO(nested);
  auto a = context();
  auto b = context();
  auto c = context(StorageClient::MethodType::batchMultiRead);
  auto fa = client_.submit<ReadIO>(*a, {&first}, options_, NodeId(1)).scheduleOn(&executor_).start();
  auto fb = client_.submit<ReadIO>(*b, {&second}, options_, NodeId(2)).scheduleOn(&executor_).start();
  auto fc = client_.submit<MultiReadIO>(*c, {&multi}, options_, NodeId(1)).scheduleOn(&executor_).start();
  executor_.drain();
  EXPECT_TRUE(client_.sent.empty());
  EXPECT_FALSE(fa.isReady() || fb.isReady() || fc.isReady());
  auto &node1 = client_.perServerState(NodeId(1));
  auto &node2 = client_.perServerState(NodeId(2));
  EXPECT_EQ(&node1.semaphore, &client_.perServer(NodeId(1)));
  EXPECT_NE(&node1.reads, &node1.multiReads);
  EXPECT_NE(&node1.reads, &node2.reads);

  client_.global().changeUsableTokens(4);
  executor_.drain();
  ASSERT_TRUE(fa.isReady() && fb.isReady() && fc.isReady());
  EXPECT_TRUE(std::move(fa).get());
  EXPECT_TRUE(std::move(fb).get());
  EXPECT_TRUE(std::move(fc).get());
  ASSERT_EQ(client_.sent.size(), 3);
  for (const auto &sent : client_.sent) {
    ASSERT_EQ(sent.reads.size(), 1);
    EXPECT_EQ(sent.node, sent.reads.front() == &second ? NodeId(2) : NodeId(1));
  }
  EXPECT_TRUE(first.success());
  EXPECT_TRUE(second.success());
  EXPECT_TRUE(nested.front().success());
  EXPECT_EQ(&node1, &client_.perServerState(NodeId(1)));
}

TEST_F(TestPendingReadBatch, PackingModeHotUpdatesCountAndBytePacking) {
  for (bool byteLimit : {false, true}) {
    SCOPED_TRACE(byteLimit);
    auto &config = config_.traffic_control().read();
    config.set_max_batch_size(byteLimit ? 8 : 4);
    config.set_max_batch_bytes(byteLimit ? 16 : 64);
    std::array<ReadIO, 5> reads{read(), read(), read(), read(), read()};
    auto ctx = context();
    for (bool greedy : {false, true}) {
      SCOPED_TRACE(greedy);
      ASSERT_TRUE(config.update(
          toml::parse(greedy ? "batch_packing_mode = 'FillToLimit'" : "batch_packing_mode = 'Balanced'")));
      client_.sent.clear();
      auto call = client_.submit<ReadIO>(*ctx, {&reads[0], &reads[1], &reads[2], &reads[3], &reads[4]}, options_)
                      .scheduleOn(&executor_)
                      .start();
      executor_.drain();
      ASSERT_TRUE(call.isReady());
      EXPECT_TRUE(std::move(call).get());
      std::vector<size_t> sizes;
      for (const auto &batch : client_.sent) {
        EXPECT_LE(batch.reads.size(), config.max_batch_size());
        EXPECT_LE(batch.reads.size() * 4, config.max_batch_bytes().toInt());
        sizes.push_back(batch.reads.size());
      }
      std::sort(sizes.begin(), sizes.end());
      EXPECT_EQ(sizes, greedy ? (std::vector<size_t>{1, 4}) : (std::vector<size_t>{2, 3}));
    }
  }
}

TEST_F(TestPendingReadBatch, PendingReadBatchMergingCanBeDisabledAndReenabled) {
  auto &config = config_.traffic_control();
  EXPECT_TRUE(config.merge_pending_read_batches());
  for (bool global : {false, true}) {
    for (bool multi : {false, true}) {
      for (bool initiallyEnabled : {false, true}) {
        for (bool enabled : {false, true}) {
          SCOPED_TRACE(fmt::format("global={} multi={} initiallyEnabled={} enabled={}",
                                   global,
                                   multi,
                                   initiallyEnabled,
                                   enabled));
          ASSERT_TRUE(config.update(toml::parse(initiallyEnabled ? "merge_pending_read_batches = true"
                                                                 : "merge_pending_read_batches = false")));
          client_.sent.clear();
          auto &blocked = global ? client_.global() : client_.perServer();
          blocked.changeUsableTokens(0);
          std::array<ReadIO, 2> first{read(), read()};
          std::array<ReadIO, 2> second{read(), read()};
          auto firstMulti = client_.createMultiReadIO(first);
          auto secondMulti = client_.createMultiReadIO(second);
          auto method = multi ? StorageClient::MethodType::batchMultiRead : StorageClient::MethodType::batchRead;
          auto a = context(method);
          auto b = context(method);
          auto fa = (multi ? client_.submit<MultiReadIO>(*a, {&firstMulti}, options_)
                           : client_.submit<ReadIO>(*a, {&first[0], &first[1]}, options_))
                        .scheduleOn(&executor_)
                        .start();
          executor_.drain();
          // A hot update controls joining even when a sender is already queued.
          ASSERT_TRUE(config.update(
              toml::parse(enabled ? "merge_pending_read_batches = true" : "merge_pending_read_batches = false")));
          auto fb = (multi ? client_.submit<MultiReadIO>(*b, {&secondMulti}, options_)
                           : client_.submit<ReadIO>(*b, {&second[0], &second[1]}, options_))
                        .scheduleOn(&executor_)
                        .start();
          executor_.drain();
          EXPECT_TRUE(client_.sent.empty());
          EXPECT_FALSE(fa.isReady());
          EXPECT_FALSE(fb.isReady());
          blocked.changeUsableTokens(4);
          executor_.drain();
          ASSERT_TRUE(fa.isReady());
          ASSERT_TRUE(fb.isReady());
          EXPECT_TRUE(std::move(fa).get());
          EXPECT_TRUE(std::move(fb).get());
          const bool merged = initiallyEnabled && enabled;
          ASSERT_EQ(client_.sent.size(), merged ? 1 : 2);
          EXPECT_EQ(client_.sent[0].reads,
                    merged ? (std::vector<ReadIO *>{&first[0], &first[1], &second[0], &second[1]})
                           : (std::vector<ReadIO *>{&first[0], &first[1]}));
          if (!merged) EXPECT_EQ(client_.sent[1].reads, (std::vector<ReadIO *>{&second[0], &second[1]}));
        }
      }
    }
  }
}

TEST_F(TestPendingReadBatch, CountAndByteCapsPreserveWholeContributions) {
  for (bool splitSubmission : {false, true}) {
    for (bool byteLimit : {false, true}) {
      SCOPED_TRACE(fmt::format("splitSubmission={} byteLimit={}", splitSubmission, byteLimit));
      auto &config = config_.traffic_control().read();
      const size_t cap = splitSubmission ? 2 : 4;
      config.set_max_batch_size(byteLimit ? 8 : cap);
      config.set_max_batch_bytes(byteLimit ? 4 * cap : 64);
      client_.sent.clear();
      client_.global().changeUsableTokens(0);
      std::array<ReadIO, 5> reads{read(), read(), read(), read(), read()};
      auto a = context();
      auto b = context();
      const size_t firstSize = splitSubmission ? 1 : 3;
      std::vector<ReadIO *> first, second;
      for (size_t i = 0; i < reads.size(); ++i) (i < firstSize ? first : second).push_back(&reads[i]);
      auto fa = client_.submit<ReadIO>(*a, first, options_).scheduleOn(&executor_).start();
      executor_.drain();
      auto fb = client_.submit<ReadIO>(*b, second, options_).scheduleOn(&executor_).start();
      executor_.drain();
      client_.global().changeUsableTokens(4);
      executor_.drain();
      ASSERT_TRUE(fa.isReady() && fb.isReady());
      EXPECT_TRUE(std::move(fa).get());
      EXPECT_TRUE(std::move(fb).get());
      ASSERT_EQ(client_.sent.size(), splitSubmission ? 3 : 2);
      if (splitSubmission) {
        std::vector<size_t> sizes;
        for (const auto &batch : client_.sent) sizes.push_back(batch.reads.size());
        std::sort(sizes.begin(), sizes.end());
        EXPECT_EQ(sizes, (std::vector<size_t>{1, 2, 2}));
      } else {
        EXPECT_EQ(client_.sent[0].reads, first);
        EXPECT_EQ(client_.sent[1].reads, second);
      }
    }
  }
}

TEST_F(TestPendingReadBatch, MultiReadsStayAtomicAcrossPackingModesAndByteLimits) {
  for (auto mode : {StorageClient::BatchPackingMode::FillToLimit, StorageClient::BatchPackingMode::Balanced}) {
    for (bool largeBytes : {false, true}) {
      SCOPED_TRACE(fmt::format("mode={} largeBytes={}", magic_enum::enum_name(mode), largeBytes));
      auto &config = config_.traffic_control().read();
      config.set_batch_packing_mode(mode);
      config.set_max_batch_bytes(largeBytes ? 4_GB : Size(16));
      client_.sent.clear();
      client_.global().changeUsableTokens(0);
      auto single = read();
      std::array<ReadIO, 2> pair{read(), read()};
      // The recording sender uses lengths only; no large buffers are allocated.
      std::vector<ReadIO> oversized;
      if (largeBytes) {
        oversized.push_back(read(3_GB));
        oversized.push_back(read(2_GB));
      } else {
        for (int i = 0; i < 5; ++i) oversized.push_back(read());
      }
      auto multi = client_.createMultiReadIO(pair);
      auto large = client_.createMultiReadIO(oversized);
      EXPECT_EQ(large.dataLen(), largeBytes ? 5_GB : Size(20));
      auto a = context();
      auto b = context(StorageClient::MethodType::batchMultiRead);
      auto fa = client_.submit<ReadIO>(*a, {&single}, options_).scheduleOn(&executor_).start();
      auto fb = client_.submit<MultiReadIO>(*b, {&multi, &large}, options_).scheduleOn(&executor_).start();
      executor_.drain();
      client_.global().changeUsableTokens(4);
      executor_.drain();
      ASSERT_TRUE(fa.isReady() && fb.isReady());
      EXPECT_TRUE(std::move(fa).get());
      EXPECT_TRUE(std::move(fb).get());
      ASSERT_EQ(client_.sent.size(), 3);
      std::vector<std::vector<ReadIO *>> expected{{&single}, {&pair[0], &pair[1]}, {}};
      for (auto &io : oversized) expected.back().push_back(&io);
      for (const auto &batch : client_.sent) {
        auto found = std::find(expected.begin(), expected.end(), batch.reads);
        ASSERT_NE(found, expected.end());
        expected.erase(found);
      }
      EXPECT_TRUE(expected.empty());
    }
  }
}

TEST_F(TestPendingReadBatch, InlineAndUncontendedReadsDoNotWaitToFill) {
  auto a = context();
  auto first = read();
  auto fa = client_.submit<ReadIO>(*a, {&first}, options_).scheduleOn(&executor_).start();
  executor_.drain();
  ASSERT_TRUE(fa.isReady());
  EXPECT_TRUE(std::move(fa).get());
  ASSERT_EQ(client_.sent.size(), 1);
  client_.global().changeUsableTokens(0);
  client_.perServer().changeUsableTokens(0);
  auto inlined = read(4, true);
  auto fb = client_.submit<ReadIO>(*a, {&inlined}, options_).scheduleOn(&executor_).start();
  executor_.drain();
  ASSERT_TRUE(fb.isReady());
  EXPECT_TRUE(std::move(fb).get());
  config_.set_max_inline_read_bytes(4);
  auto fc = client_.submit<ReadIO>(*a, {&first}, options_).scheduleOn(&executor_).start();
  executor_.drain();
  ASSERT_TRUE(fc.isReady());
  EXPECT_TRUE(std::move(fc).get());
  EXPECT_EQ(client_.sent.size(), 3);
}

TEST_F(TestPendingReadBatch, DifferentCredentialsOptionsAndLimitsDoNotMerge) {
  ASSERT_TRUE(config_.traffic_control().read().update(toml::parse("max_concurrent_requests = 0")));
  std::array<ReadIO, 4> reads{read(), read(), read(), read()};
  auto a = context();
  auto b = context(StorageClient::MethodType::batchRead, flat::UserInfo(flat::Uid(0), flat::Gid(0), "other-token"));
  ReadOptions otherOptions;
  otherOptions.set_allowReadUncommitted(true);
  auto fa = client_.submit<ReadIO>(*a, {&reads[0]}, options_).scheduleOn(&executor_).start();
  auto fb = client_.submit<ReadIO>(*b, {&reads[1]}, options_).scheduleOn(&executor_).start();
  auto fc = client_.submit<ReadIO>(*a, {&reads[2]}, otherOptions).scheduleOn(&executor_).start();
  executor_.drain();
  config_.traffic_control().read().set_max_batch_size(2);
  auto fd = client_.submit<ReadIO>(*a, {&reads[3]}, options_).scheduleOn(&executor_).start();
  executor_.drain();
  client_.global().changeUsableTokens(4);
  executor_.drain();
  ASSERT_TRUE(fa.isReady() && fb.isReady() && fc.isReady() && fd.isReady());
  EXPECT_TRUE(std::move(fa).get());
  EXPECT_TRUE(std::move(fb).get());
  EXPECT_TRUE(std::move(fc).get());
  EXPECT_TRUE(std::move(fd).get());
  EXPECT_EQ(client_.sent.size(), 4);
}

class ShutdownRead : public RequestInfo {
 public:
  explicit ShutdownRead(const bool &stopping)
      : stopping_(stopping) {}
  std::string describe() const override { return "test client shutdown"; }
  bool canceled() const override { return stopping_; }

 private:
  const bool &stopping_;
};

TEST_F(TestPendingReadBatch, ShutdownCancellationContextReachesMergedSender) {
  client_.perServer().changeUsableTokens(0);
  auto first = read();
  auto second = read();
  auto a = context();
  auto b = context();
  bool stopping = false;
  client_.complete = [](const std::vector<ReadIO *> &reads) {
    auto *info = RequestInfo::get();
    ASSERT_NE(info, nullptr);
    EXPECT_TRUE(info->canceled());
    for (auto read : reads) read->setErrorCode(Status(StorageClientCode::kRequestCanceled));
  };
  auto [fa, fb] = [&] {
    folly::ShallowCopyRequestContextScopeGuard guard(RequestInfo::token(), std::make_unique<ShutdownRead>(stopping));
    return std::pair(client_.submit<ReadIO>(*a, {&first}, options_).scheduleOn(&executor_).start(),
                     client_.submit<ReadIO>(*b, {&second}, options_).scheduleOn(&executor_).start());
  }();
  executor_.drain();
  ASSERT_FALSE(fa.isReady());
  ASSERT_FALSE(fb.isReady());
  ASSERT_TRUE(client_.sent.empty());
  stopping = true;
  client_.perServer().changeUsableTokens(4);
  executor_.drain();
  ASSERT_TRUE(fa.isReady() && fb.isReady());
  std::move(fa).get();
  EXPECT_TRUE(std::move(fb).get());
  EXPECT_EQ(first.statusCode(), StorageClientCode::kRequestCanceled);
  EXPECT_EQ(second.statusCode(), StorageClientCode::kRequestCanceled);
  ASSERT_EQ(client_.sent.size(), 1);
  EXPECT_EQ(client_.sent.front().reads.size(), 2);
  for (int i = 0; i < 4; ++i) {
    EXPECT_TRUE(client_.perServer().try_wait());
    EXPECT_TRUE(client_.global().try_wait());
  }
}

TEST_F(TestPendingReadBatch, CreatorInterruptionDoesNotCancelFollowerRead) {
  client_.perServer().changeUsableTokens(0);
  auto first = read();
  auto second = read();
  auto third = read();
  auto a = context();
  auto b = context();
  auto c = context();
  bool creatorStopping = false;
  bool followerStopping = false;
  client_.complete = [&](const std::vector<ReadIO *> &reads) {
    auto *info = RequestInfo::get();
    if (client_.sent.size() == 1) {
      ASSERT_NE(info, nullptr);
      EXPECT_TRUE(info->canceled());
      for (auto read : reads) read->setErrorCode(Status(StorageClientCode::kRequestCanceled));
      client_.sendResult = false;
    } else {
      EXPECT_TRUE(info == nullptr || !info->canceled());
      for (auto read : reads) read->setResult(IOResult(read->length, ChunkVer(0), ChunkVer(0)));
      client_.sendResult = true;
    }
  };
  auto fa = [&] {
    folly::ShallowCopyRequestContextScopeGuard guard(RequestInfo::token(),
                                                     std::make_unique<ShutdownRead>(creatorStopping));
    return client_.submit<ReadIO>(*a, {&first}, options_).scheduleOn(&executor_).start();
  }();
  auto fb = [&] {
    folly::ShallowCopyRequestContextScopeGuard guard(RequestInfo::token(),
                                                     std::make_unique<ShutdownRead>(followerStopping));
    return client_.submit<ReadIO>(*b, {&second}, options_).scheduleOn(&executor_).start();
  }();
  auto fc = client_.submit<ReadIO>(*c, {&third}, options_).scheduleOn(&executor_).start();
  executor_.drain();
  ASSERT_FALSE(fa.isReady() || fb.isReady() || fc.isReady());
  ASSERT_TRUE(client_.sent.empty());
  creatorStopping = true;
  client_.perServer().changeUsableTokens(4);
  executor_.drain();
  ASSERT_TRUE(fa.isReady() && fb.isReady() && fc.isReady());
  std::move(fa).get();
  std::move(fb).get();
  std::move(fc).get();
  EXPECT_EQ(first.statusCode(), StorageClientCode::kRequestCanceled);
  EXPECT_TRUE(second.success());
  EXPECT_TRUE(third.success());
  ASSERT_EQ(client_.sent.size(), 3);
  EXPECT_EQ(client_.sent[0].reads, (std::vector<ReadIO *>{&first, &second, &third}));
  const bool orderNormal = client_.sent[1].reads == std::vector<ReadIO *>{&second} &&
                           client_.sent[2].reads == std::vector<ReadIO *>{&third};
  const bool orderSwapped = client_.sent[1].reads == std::vector<ReadIO *>{&third} &&
                            client_.sent[2].reads == std::vector<ReadIO *>{&second};
  EXPECT_TRUE(orderNormal || orderSwapped);
  for (int i = 0; i < 4; ++i) {
    EXPECT_TRUE(client_.perServer().try_wait());
    EXPECT_TRUE(client_.global().try_wait());
  }
}

TEST_F(TestPendingReadBatch, CreatorInterruptionDoesNotCancelFollowerMultiRead) {
  client_.perServer().changeUsableTokens(0);
  std::array<ReadIO, 1> firstIos{read()};
  std::array<ReadIO, 2> secondIos{read(), read()};
  auto first = client_.createMultiReadIO(firstIos);
  auto second = client_.createMultiReadIO(secondIos);
  auto a = context(StorageClient::MethodType::batchMultiRead);
  auto b = context(StorageClient::MethodType::batchMultiRead);
  bool creatorStopping = false;
  bool followerStopping = false;
  client_.complete = [&](const std::vector<ReadIO *> &reads) {
    auto *info = RequestInfo::get();
    if (client_.sent.size() == 1) {
      ASSERT_NE(info, nullptr);
      EXPECT_TRUE(info->canceled());
      for (auto read : reads) read->setErrorCode(Status(StorageClientCode::kRequestCanceled));
      client_.sendResult = false;
    } else {
      ASSERT_NE(info, nullptr);
      EXPECT_FALSE(info->canceled());
      for (auto read : reads) read->setResult(IOResult(read->length, ChunkVer(0), ChunkVer(0)));
      client_.sendResult = true;
    }
  };
  auto fa = [&] {
    folly::ShallowCopyRequestContextScopeGuard guard(RequestInfo::token(),
                                                     std::make_unique<ShutdownRead>(creatorStopping));
    return client_.submit<MultiReadIO>(*a, {&first}, options_).scheduleOn(&executor_).start();
  }();
  auto fb = [&] {
    folly::ShallowCopyRequestContextScopeGuard guard(RequestInfo::token(),
                                                     std::make_unique<ShutdownRead>(followerStopping));
    return client_.submit<MultiReadIO>(*b, {&second}, options_).scheduleOn(&executor_).start();
  }();
  executor_.drain();
  ASSERT_FALSE(fa.isReady() || fb.isReady());
  ASSERT_TRUE(client_.sent.empty());
  creatorStopping = true;
  client_.perServer().changeUsableTokens(4);
  executor_.drain();
  ASSERT_TRUE(fa.isReady() && fb.isReady());
  std::move(fa).get();
  std::move(fb).get();
  EXPECT_EQ(firstIos[0].statusCode(), StorageClientCode::kRequestCanceled);
  EXPECT_TRUE(secondIos[0].success());
  EXPECT_TRUE(secondIos[1].success());
  ASSERT_EQ(client_.sent.size(), 2);
  EXPECT_EQ(client_.sent[0].reads, (std::vector<ReadIO *>{&firstIos[0], &secondIos[0], &secondIos[1]}));
  EXPECT_EQ(client_.sent[1].reads, (std::vector<ReadIO *>{&secondIos[0], &secondIos[1]}));
  for (int i = 0; i < 4; ++i) {
    EXPECT_TRUE(client_.perServer().try_wait());
    EXPECT_TRUE(client_.global().try_wait());
  }
}

TEST_F(TestPendingReadBatch, CancellationAndExceptionsWakeFollowersAndReleasePermits) {
  for (bool cancel : {false, true}) {
    for (bool globalLimit : {false, true}) {
      SCOPED_TRACE(fmt::format("cancel={} globalLimit={}", cancel, globalLimit));
      client_.sent.clear();
      client_.throwOnSend = !cancel;
      auto &blocked = globalLimit ? client_.global() : client_.perServer();
      blocked.changeUsableTokens(0);
      auto first = read();
      auto second = read();
      auto a = context();
      auto b = context();
      folly::CancellationSource shutdown;
      auto fa = folly::coro::co_withCancellation(shutdown.getToken(), client_.submit<ReadIO>(*a, {&first}, options_))
                    .scheduleOn(&executor_)
                    .start();
      auto fb = folly::coro::co_withCancellation(shutdown.getToken(), client_.submit<ReadIO>(*b, {&second}, options_))
                    .scheduleOn(&executor_)
                    .start();
      executor_.drain();
      ASSERT_FALSE(fa.isReady());
      ASSERT_FALSE(fb.isReady());
      if (cancel) {
        shutdown.requestCancellation();
      } else {
        blocked.changeUsableTokens(4);
      }
      executor_.drain();
      ASSERT_TRUE(fa.isReady() && fb.isReady());
      if (cancel) {
        EXPECT_THROW(std::move(fa).get(), folly::OperationCancelled);
        EXPECT_THROW(std::move(fb).get(), folly::OperationCancelled);
        EXPECT_TRUE(client_.sent.empty());
        blocked.changeUsableTokens(4);
      } else {
        EXPECT_THROW(std::move(fa).get(), std::runtime_error);
        EXPECT_THROW(std::move(fb).get(), std::runtime_error);
        ASSERT_EQ(client_.sent.size(), 1);
        EXPECT_EQ(client_.sent.front().reads, (std::vector<ReadIO *>{&first, &second}));
      }
      for (int i = 0; i < 4; ++i) {
        EXPECT_TRUE(client_.perServer().try_wait());
        EXPECT_TRUE(client_.global().try_wait());
      }
      EXPECT_FALSE(client_.perServer().try_wait());
      EXPECT_FALSE(client_.global().try_wait());
      for (int i = 0; i < 4; ++i) {
        client_.perServer().signal();
        client_.global().signal();
      }
      // Failed batches must be removed before their followers finish, so a
      // later read cannot join a completed batch and miss being sent.
      client_.throwOnSend = false;
      const auto sentBefore = client_.sent.size();
      auto next = read();
      auto nextCtx = context();
      auto nextFuture = client_.submit<ReadIO>(*nextCtx, {&next}, options_).scheduleOn(&executor_).start();
      executor_.drain();
      ASSERT_TRUE(nextFuture.isReady());
      EXPECT_TRUE(std::move(nextFuture).get());
      ASSERT_EQ(client_.sent.size(), sentBefore + 1);
      EXPECT_EQ(client_.sent.back().reads, (std::vector<ReadIO *>{&next}));
      EXPECT_TRUE(next.success());
    }
  }
}

TEST_F(TestPendingReadBatch, InFlightBatchIsSealedAndBuffersStayOwnedUntilCompletion) {
  folly::coro::Baton finish;
  client_.holdSend = &finish;
  auto first = read();
  auto second = read(0);
  auto a = context();
  auto b = context();
  auto fa = client_.submit<ReadIO>(*a, {&first}, options_).scheduleOn(&executor_).start();
  executor_.drain();
  auto fb = client_.submit<ReadIO>(*b, {&second}, options_).scheduleOn(&executor_).start();
  executor_.drain();
  EXPECT_FALSE(fa.isReady());
  EXPECT_FALSE(fb.isReady());
  EXPECT_EQ(client_.sent.size(), 2);
  finish.post();
  executor_.drain();
  ASSERT_TRUE(fa.isReady() && fb.isReady());
  EXPECT_TRUE(std::move(fa).get());
  EXPECT_TRUE(std::move(fb).get());
}

TEST_F(TestPendingReadBatch, SharedResponseKeepsIndependentRetryPolicies) {
  client_.global().changeUsableTokens(0);
  auto first = read();
  auto second = read();
  auto a = context();
  auto b = context();
  RetryOptions noRetry;
  noRetry.set_init_wait_time(1_ms);
  noRetry.set_max_wait_time(1_ms);
  noRetry.set_max_retry_time(1_s);
  RetryOptions retry;
  retry.set_init_wait_time(1_ms);
  retry.set_max_wait_time(1_ms);
  retry.set_max_retry_time(1_s);
  retry.set_retry_permanent_error(true);
  client_.complete = [&](const auto &reads) {
    for (auto read : reads) {
      if (client_.sent.size() == 1) {
        read->setErrorCode(Status(StorageClientCode::kChunkNotFound));
      } else {
        read->setResult(IOResult(read->length, ChunkVer(0), ChunkVer(0)));
      }
    }
  };
  auto fa = client_.retry(*a, {&first}, options_, noRetry).scheduleOn(&executor_).start();
  auto fb = client_.retry(*b, {&second}, options_, retry).scheduleOn(&executor_).start();
  executor_.drain();
  client_.global().changeUsableTokens(4);
  executor_.waitFor(fa);
  executor_.waitFor(fb);
  std::move(fa).get();
  std::move(fb).get();
  ASSERT_EQ(client_.sent.size(), 2);
  EXPECT_EQ(client_.sent[0].reads.size(), 2);
  EXPECT_EQ(client_.sent[1].reads, (std::vector<ReadIO *>{&second}));
  EXPECT_EQ(first.statusCode(), StorageClientCode::kChunkNotFound);
  EXPECT_TRUE(second.success());
}

TEST_F(TestPendingReadBatch, SingleBatchPreservesCallerCancellationAndExecutor) {
  for (uint32_t window : {0u, 1u, 4u}) {
    SCOPED_TRACE(window);
    config_.traffic_control().read().set_max_concurrent_batches_per_call(window);
    client_.sent.clear();
    folly::CancellationSource shutdown;
    folly::coro::Baton finish;
    client_.holdSend = &finish;
    auto io = read();
    auto ctx = context();
    auto future = folly::coro::co_withCancellation(shutdown.getToken(), client_.submit<ReadIO>(*ctx, {&io}, options_))
                      .scheduleOn(&executor_)
                      .start();
    SCOPE_EXIT {
      finish.post();
      executor_.drain();
      client_.holdSend = nullptr;
    };
    executor_.drain();
    ASSERT_EQ(client_.sent.size(), 1);
    EXPECT_FALSE(future.isReady());
    EXPECT_EQ(client_.lastSendCancellation, shutdown.getToken());
    EXPECT_EQ(client_.lastSendExecutor, &executor_);
    finish.post();
    executor_.drain();
    ASSERT_TRUE(future.isReady());
    EXPECT_TRUE(std::move(future).get());
    EXPECT_TRUE(io.success());
  }
}

TEST_F(TestPendingReadBatch, SharedRequestOccupiesTheExistingPerCallWindow) {
  config_.traffic_control().read().set_max_batch_size(4);
  config_.traffic_control().read().set_max_batch_bytes(10);
  config_.traffic_control().read().set_max_concurrent_batches_per_call(1);
  client_.global().changeUsableTokens(0);
  folly::coro::Baton finish;
  client_.holdSend = &finish;
  auto first = read(2);
  std::array<ReadIO, 5> reads{read(), read(), read(), read(), read()};
  auto a = context();
  auto b = context();
  auto fa = client_.submit<ReadIO>(*a, {&first}, options_).scheduleOn(&executor_).start();
  auto fb = client_.submit<ReadIO>(*b, {&reads[0], &reads[1], &reads[2], &reads[3], &reads[4]}, options_)
                .scheduleOn(&executor_)
                .start();
  executor_.drain();
  client_.global().changeUsableTokens(4);
  executor_.drain();
  EXPECT_EQ(client_.sent.size(), 1);
  EXPECT_FALSE(fa.isReady() || fb.isReady());
  finish.post();
  executor_.drain();
  ASSERT_TRUE(fa.isReady() && fb.isReady());
  EXPECT_TRUE(std::move(fa).get());
  EXPECT_TRUE(std::move(fb).get());
  EXPECT_EQ(client_.maxActive, 1);
  ASSERT_EQ(client_.sent.size(), 3);
  EXPECT_EQ(client_.sent.front().reads, (std::vector<ReadIO *>{&first, &reads[0], &reads[1]}));
}

TEST(StorageClientBatchDispatch, SliceSizeDefaultsToOffAndHotUpdates) {
  StorageClient::TrafficControlConfig config;
  for (auto *op :
       {&config.read(), &config.write(), &config.query(), &config.remove(), &config.truncate(), &config.copy()}) {
    EXPECT_EQ(op->max_dispatch_slice_size(), 0u);
  }
  ASSERT_TRUE(config.read().update(toml::parse("max_dispatch_slice_size = 16"), true));
  EXPECT_EQ(config.read().max_dispatch_slice_size(), 16u);
}

class TestBatchDispatch : public TestPendingReadBatch {
 protected:
  static constexpr size_t kBatches = 8;

  TestBatchDispatch() {
    // One read per batch, and permits never block: each batch stops only at its held send.
    config_.traffic_control().read().set_max_batch_size(1);
    client_.global().changeUsableTokens(64);
    client_.perServer().changeUsableTokens(64);
    for (size_t i = 0; i < kBatches; ++i) reads_.push_back(read());
    for (auto &io : reads_) ptrs_.push_back(&io);
  }

  void configure(uint32_t sliceSize, uint32_t window = 0) {
    config_.traffic_control().read().set_max_dispatch_slice_size(sliceSize);
    config_.traffic_control().read().set_max_concurrent_batches_per_call(window);
  }

  std::vector<ReadIO> reads_;
  std::vector<ReadIO *> ptrs_;
};

TEST_F(TestBatchDispatch, EachSliceStartsInOneExecutorStep) {
  struct Case {
    uint32_t sliceSize;
    uint32_t window;
    std::vector<size_t> sentAfterStep;
  };
  for (const auto &[sliceSize, window, sentAfterStep] : std::vector<Case>{
           {0, 0, {8}},                       // slicing off: windowed dispatch, all on the caller
           {0, 8, {8}},                       // likewise with a window covering the call
           {3, 0, {3, 6, 8}},                 // the caller starts 3, then one step per queued slice
           {1, 0, {1, 2, 3, 4, 5, 6, 7, 8}},  // one handoff per batch
           {8, 0, {8}},                       // a call that fits in one slice never hands off
           {3, 8, {3, 6, 8}},                 // a window covering the call does not limit it
           {3, 2, {2}},                       // a smaller window keeps windowed dispatch
       }) {
    SCOPED_TRACE(fmt::format("sliceSize={} window={}", sliceSize, window));
    configure(sliceSize, window);
    client_.sent.clear();
    folly::coro::Baton finish;
    client_.holdSend = &finish;
    SCOPE_EXIT {
      finish.post();
      executor_.drain();
      client_.holdSend = nullptr;
    };
    auto ctx = context();
    auto future = client_.submit<ReadIO>(*ctx, ptrs_, options_).scheduleOn(&executor_).start();
    for (auto expected : sentAfterStep) {
      ASSERT_EQ(executor_.step(), 1);
      EXPECT_EQ(client_.sent.size(), expected);
    }
    EXPECT_EQ(executor_.step(), 0);
    EXPECT_FALSE(future.isReady());
    finish.post();
    executor_.drain();
    ASSERT_TRUE(future.isReady());
    EXPECT_TRUE(std::move(future).get());
    EXPECT_EQ(client_.sent.size(), kBatches);
    for (auto &io : reads_) EXPECT_TRUE(io.success());
  }
}

TEST_F(TestBatchDispatch, QueuedSlicesFollowCallerCancellation) {
  configure(3);
  folly::coro::Baton finish;
  client_.holdSend = &finish;
  SCOPE_EXIT {
    finish.post();
    executor_.drain();
    client_.holdSend = nullptr;
  };
  folly::CancellationSource shutdown;
  auto ctx = context();
  auto future = folly::coro::co_withCancellation(shutdown.getToken(), client_.submit<ReadIO>(*ctx, ptrs_, options_))
                    .scheduleOn(&executor_)
                    .start();
  executor_.drain();
  // The last batch sent belongs to the last queued slice.
  ASSERT_EQ(client_.sent.size(), kBatches);
  EXPECT_FALSE(client_.lastSendCancellation.isCancellationRequested());
  shutdown.requestCancellation();
  EXPECT_TRUE(client_.lastSendCancellation.isCancellationRequested());
  finish.post();
  executor_.drain();
  ASSERT_TRUE(future.isReady());
}

TEST_F(TestBatchDispatch, SendFailureInAnySliceFailsCallAndReleasesPermits) {
  configure(3);
  client_.throwOnSend = true;
  SCOPE_EXIT { client_.throwOnSend = false; };
  auto ctx = context();
  auto future = client_.submit<ReadIO>(*ctx, ptrs_, options_).scheduleOn(&executor_).start();
  executor_.drain();
  ASSERT_TRUE(future.isReady());
  EXPECT_THROW(std::move(future).get(), std::runtime_error);
  EXPECT_FALSE(client_.sent.empty());
  for (int i = 0; i < 64; ++i) {
    EXPECT_TRUE(client_.perServer().try_wait());
    EXPECT_TRUE(client_.global().try_wait());
  }
  EXPECT_FALSE(client_.perServer().try_wait());
  EXPECT_FALSE(client_.global().try_wait());
  for (int i = 0; i < 64; ++i) {
    client_.perServer().signal();
    client_.global().signal();
  }
}

}  // namespace
}  // namespace hf3fs::storage::client
