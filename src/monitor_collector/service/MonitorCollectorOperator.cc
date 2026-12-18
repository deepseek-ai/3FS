#include "monitor_collector/service/MonitorCollectorOperator.h"

#include <algorithm>
#include <array>
#include <optional>

namespace hf3fs::monitor {
namespace {

// The legacy metric counts queued RPC batches, not individual rows.
CountRecorder numQueueingSamples{"monitor_collector.num_queueing_samples", false};
CountRecorder numReadyBatches{"monitor_collector.num_ready_batches", false};
DistributionRecorder batchBytes{"monitor_collector.batch_bytes"};
LatencyRecorder queueLatency{"monitor_collector.queue_latency"};
CountRecorder commitFailures{"monitor_collector.commit_failures"};

const TagSet counterTags{{TagKey::kTag, "counters"}};
const TagSet distributionTags{{TagKey::kTag, "distributions"}};

}  // namespace

MonitorCollectorOperator::MonitorCollectorOperator(const MonitorCollectorService::Config &cfg,
                                                   ReporterFactory reporterFactory)
    : cfg_(cfg),
      reporterFactory_(std::move(reporterFactory)) {
  if (!reporterFactory_) {
    reporterFactory_ = [this]() -> std::unique_ptr<Reporter> {
      const auto &config = cfg_.reporter();
      if (config.type() == "clickhouse") {
        return std::make_unique<ClickHouseClient>(config.clickhouse());
      } else if (config.type() == "log") {
        return std::make_unique<LogReporter>(config.log());
      } else if (config.type() == "monitor_collector") {
        return std::make_unique<MonitorCollectorClient>(config.monitor_collector());
      }
      XLOGF(FATAL, "Invalid reporter type: {}", config.type());
      return nullptr;
    };
  }
  try {
    for (int i = 0; i < cfg.conn_threads(); ++i) {
      writers_.emplace_back([this] { connThreadFunc(); });
    }
    batchThread_ = std::jthread([this] { batchThreadFunc(); });
    monitorThread_ = std::jthread([this](std::stop_token token) { monitorThreadFunc(token); });
  } catch (...) {
    // A partially constructed object still has to wake and join its writers.
    close();
    if (batchThread_.joinable()) {
      batchThread_.join();
    } else {
      {
        std::lock_guard lock(m_);
        batcherDone_ = true;
      }
      readyCv_.notify_all();
    }
    for (auto &writer : writers_) {
      writer.join();
    }
    throw;
  }
}

MonitorCollectorOperator::~MonitorCollectorOperator() {
  close();
  batchThread_.join();
  for (auto &writer : writers_) {
    writer.join();
  }
  monitorThread_.request_stop();
  monitorThread_.join();
}

void MonitorCollectorOperator::close() {
  {
    std::lock_guard lock(m_);
    closed_ = true;
  }
  inputCv_.notify_all();
  inputSpaceCv_.notify_all();
}

CoTryTask<void> MonitorCollectorOperator::write(std::vector<Sample> &&samples) {
  const auto receivedAt = Clock::now();
  {
    std::unique_lock lock(m_);
    inputSpaceCv_.wait(lock, [this] { return closed_ || inputQueue_.size() < size_t(cfg_.queue_capacity()); });
    if (closed_) {
      co_return makeError(RPCCode::kRequestRefused, "Monitor collector is closing");
    }
    if (samples.empty()) {
      co_return Void{};
    }
    inputQueue_.push_back({std::move(samples), receivedAt});
    numQueueingSamples.addSample(1);
  }
  inputCv_.notify_one();
  co_return Void{};
}

void MonitorCollectorOperator::enqueueBatch(MonitorCollectorBatch &batch) {
  if (batch.samples.empty()) {
    return;
  }
  {
    std::unique_lock lock(m_);
    // Backpressure also bounds memory when ClickHouse is slow. Writers remain
    // alive during shutdown, so accepted input can be drained through this queue.
    readySpaceCv_.wait(lock, [this] { return readyQueue_.size() < cfg_.batch_queue_capacity(); });
    readyQueue_.push_back({std::move(batch.samples), batch.oldest, batch.bytes});
    numReadyBatches.addSample(1);
  }
  batch.clear();
  readyCv_.notify_one();
}

void MonitorCollectorOperator::batchThreadFunc() {
  // Independent pending INSERTs prevent a busy table from flushing a sparse one.
  std::array<MonitorCollectorBatch, 2> batches;
  std::optional<size_t> queuedRpcsToDrain;
  while (true) {
    if (!queuedRpcsToDrain && std::any_of(batches.begin(), batches.end(), [this](const auto &batch) {
          return !batch.samples.empty() && Clock::now() >= batch.oldest + cfg_.batch_wait();
        })) {
      // On timeout, drain a bounded snapshot of already queued RPCs first.
      // This also applies after a blocked writer recovers, when most input is
      // already old. New arrivals cannot extend the snapshot indefinitely.
      std::lock_guard lock(m_);
      queuedRpcsToDrain = std::min(inputQueue_.size(), size_t(cfg_.batch_commit_size()));
    }
    const bool flushExpired = queuedRpcsToDrain && *queuedRpcsToDrain == 0;
    auto deadline = Clock::time_point::max();
    for (auto &batch : batches) {
      if (!batch.samples.empty()) {
        auto expiresAt = batch.oldest + cfg_.batch_wait();
        if (flushExpired && Clock::now() >= expiresAt) {
          enqueueBatch(batch);
        } else {
          deadline = std::min(deadline, expiresAt);
        }
      }
    }
    if (flushExpired) {
      queuedRpcsToDrain.reset();
    }

    InputBatch input;
    {
      std::unique_lock lock(m_);
      inputCv_.wait_until(lock, deadline, [this] { return closed_ || !inputQueue_.empty(); });
      if (inputQueue_.empty()) {
        if (closed_) {
          break;
        }
        continue;
      }
      input = std::move(inputQueue_.front());
      inputQueue_.pop_front();
      if (queuedRpcsToDrain) {
        --*queuedRpcsToDrain;
      }
      numQueueingSamples.addSample(-1);
    }
    inputSpaceCv_.notify_one();

    std::array<bool, 2> countedRpc{};
    for (auto &sample : input.samples) {
      if (cfg_.blacklisted_metric_names().contains(sample.name)) {
        continue;
      }
      const auto index = sample.isNumber() ? 0 : 1;
      auto &batch = batches[index];
      if (!batch.samples.empty() && batch.bytesAfterAdding(sample) > cfg_.batch_bytes()) {
        enqueueBatch(batch);
        countedRpc[index] = false;
      }
      if (!countedRpc[index]) {
        ++batch.rpcBatches;
        countedRpc[index] = true;
      }
      batch.add(std::move(sample), input.receivedAt);
      if (batch.samples.size() >= cfg_.batch_rows() || batch.bytes >= cfg_.batch_bytes()) {
        // A single oversized row is allowed through on its own.
        enqueueBatch(batch);
        countedRpc[index] = false;
        // A huge RPC must not starve the other table's timeout.
        auto &other = batches[1 - index];
        if (!other.samples.empty() && Clock::now() >= other.oldest + cfg_.batch_wait()) {
          enqueueBatch(other);
          countedRpc[1 - index] = false;
        }
      }
    }
    for (auto &batch : batches) {
      if (batch.rpcBatches >= size_t(cfg_.batch_commit_size())) {
        enqueueBatch(batch);
      }
    }
  }

  for (auto &batch : batches) {
    enqueueBatch(batch);
  }
  {
    std::lock_guard lock(m_);
    batcherDone_ = true;
  }
  readyCv_.notify_all();
}

void MonitorCollectorOperator::connThreadFunc() {
  auto reporter = reporterFactory_();
  auto result = reporter->init();
  XLOGF_IF(FATAL, result.hasError(), "Initializing reporter failed.");

  while (true) {
    CommitBatch batch;
    {
      std::unique_lock lock(m_);
      readyCv_.wait(lock, [this] { return batcherDone_ || !readyQueue_.empty(); });
      if (readyQueue_.empty()) {
        break;
      }
      batch = std::move(readyQueue_.front());
      readyQueue_.pop_front();
      numReadyBatches.addSample(-1);
    }
    readySpaceCv_.notify_one();

    const auto &tags = batch.samples.front().isNumber() ? counterTags : distributionTags;
    batchBytes.addSample(batch.bytes, tags);
    queueLatency.addSample(Clock::now() - batch.receivedAt, tags);
    try {
      auto committed = reporter->commit(batch.samples);
      if (committed.hasError()) {
        commitFailures.addSample(1, tags);
        XLOGF(ERR, "Monitor collector commit failed: {}", committed.error());
      }
    } catch (const std::exception &e) {
      commitFailures.addSample(1, tags);
      XLOGF(ERR, "Monitor collector commit failed: {}", e.what());
    } catch (error_t e) {
      commitFailures.addSample(1, tags);
      XLOGF(ERR, "Monitor collector commit failed: {}", e);
    }
  }
  XLOG(INFO, "Database connection thread shutting down.");
}

void MonitorCollectorOperator::monitorThreadFunc(std::stop_token stoken) {
  std::unique_lock lock(m_);
  while (!stoken.stop_requested()) {
    const auto inputSize = inputQueue_.size();
    const auto readySize = readyQueue_.size();
    lock.unlock();
    XLOGF(INFO,
          "Sample queue capacity: {} / {}, ready batches: {} / {}.",
          inputSize,
          cfg_.queue_capacity(),
          readySize,
          cfg_.batch_queue_capacity());
    lock.lock();
    monitorCv_.wait_for(lock, stoken, std::chrono::seconds(5), [] { return false; });
  }
}

}  // namespace hf3fs::monitor
