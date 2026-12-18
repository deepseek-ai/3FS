#pragma once

#include <folly/concurrency/AtomicSharedPtr.h>
#include <mutex>
#include <optional>

#include "common/net/ConnectionProbe.h"
#include "common/net/IOWorker.h"
#include "common/net/Processor.h"
#include "common/net/RDMAControl.h"
#include "common/net/RDMAPull.h"
#include "common/net/RequestStatus.h"
#include "common/net/ThreadPoolGroup.h"
#include "common/net/ib/IBDevice.h"
#include "common/serde/ClientContext.h"
#include "common/utils/ConfigBase.h"
#include "common/utils/Result.h"

namespace hf3fs::net {

class Client {
 public:
  struct Config : public ConfigBase<Config> {
    CONFIG_OBJ(thread_pool, ThreadPoolGroup::Config);
    CONFIG_OBJ(processor, Processor::Config);
    CONFIG_OBJ(io_worker, IOWorker::Config);
    CONFIG_OBJ(connection_probe, ConnectionProbe::Config);
    CONFIG_OBJ(rdma_control, RDMAControlImpl::Config);
    CONFIG_OBJ(rdma_pull, RDMAPullConfig);
    CONFIG_HOT_UPDATED_ITEM(default_timeout, kClientRequestDefaultTimeout);
    CONFIG_HOT_UPDATED_ITEM(default_log_long_running_threshold, kClientRequestLogLongRunningThreshold);
    CONFIG_HOT_UPDATED_ITEM(default_send_retry_times, kDefaultMaxRetryTimes, ConfigCheckers::checkPositive);
    CONFIG_HOT_UPDATED_ITEM(default_compression_level, 0u);
    CONFIG_HOT_UPDATED_ITEM(default_compression_threshold, 128_KB);
    // When compression is enabled, ask servers to compress only the response payload instead of the
    // whole message packet (see serde::EssentialFlags::CompressPayload). This lets servers cache the
    // compressed payload bytes (e.g. mgmtd's routing info) instead of compressing every response.
    // Old servers ignore the flag and fall back to whole-packet compression.
    CONFIG_HOT_UPDATED_ITEM(default_compress_payload_only, false);
    CONFIG_HOT_UPDATED_ITEM(enable_rdma_control, false);
    CONFIG_HOT_UPDATED_ITEM(force_use_tcp, false);
    CONFIG_HOT_UPDATED_ITEM(default_report_metrics, false);
  };

  explicit Client(const Config &config,
                  const std::string &name = "Cli",
                  uint32_t bgExecutorShards = 1,
                  bool bindBgNuma = false)
      : config_(config),
        rdmaControl_(std::make_shared<RDMAControlImpl>(config_.rdma_control())),
        rdmaPullReceiver_(std::make_shared<RDMAPullReceiver>(config_.rdma_pull(), rdmaControl_)),
        tpg_(name, config_.thread_pool(), bgExecutorShards, bindBgNuma),
        processor_(serdeServices_, tpg_.procThreadPool(), config_.processor()),
        ioWorker_(processor_, tpg_.ioThreadPool(), tpg_.connThreadPool(), config_.io_worker()),
        connectionProbe_(ioWorker_, config_.connection_probe()),
        clientConfigGuard_(config_.addCallbackGuard([this] { updateDefaultOptions(); })),
        rdmaConfigGuard_(config_.rdma_control().addCallbackGuard([this] { updateDefaultOptions(); })) {
    updateDefaultOptions();
    future_ = co_withCancellation(cancel_.getToken(), checkIBDeviceFatalEvent())
                  .scheduleOn(&tpg_.bgThreadPool().randomPick())
                  .start();
  }
  ~Client() { stopAndJoin(); }

  Result<Void> start(const std::string &name = "Cli") {
    RETURN_AND_LOG_ON_ERROR(rdmaControl_->start());
    updateDefaultOptions();
    RETURN_AND_LOG_ON_ERROR(processor_.start(name));
    auto rdmaControl = rdmaControl_;
    RETURN_AND_LOG_ON_ERROR(serdeServices_.addService(std::move(rdmaControl), true));
    auto rdmaPullReceiver = rdmaPullReceiver_;
    RETURN_AND_LOG_ON_ERROR(serdeServices_.addService(std::move(rdmaPullReceiver), true));
    RETURN_AND_LOG_ON_ERROR(serdeServices_.addService(std::make_shared<RequestStatusImpl>(), true));
    RETURN_AND_LOG_ON_ERROR(ioWorker_.start(name));
    connectionProbe_.start(tpg_.bgThreadPool().randomPick());
    return Void{};
  }

  void stopAndJoin() {
    cancel_.requestCancellation();
    connectionProbe_.stopAndJoin();
    if (future_.valid()) {
      future_.wait();
    }
    processor_.stopAndJoin();
    ioWorker_.stopAndJoin();
    tpg_.stopAndJoin();
  }

  serde::ClientContext serdeCtx(Address serverAddr) { return serdeCtx(AddressList(serverAddr)); }

  // Create a context for a multi-address endpoint: all addresses must point to the
  // same server (e.g. one address per NIC). The net layer picks a healthy address
  // and fails over between them on connect failures and request timeouts.
  serde::ClientContext serdeCtx(AddressList serverAddrs) {
    if (config_.force_use_tcp()) {
      serverAddrs = serverAddrs.tcp();
    }
    return serde::ClientContext(ioWorker_, std::move(serverAddrs), options_);
  }

  auto &tpg() { return tpg_; }

  auto &ioWorker() { return ioWorker_; }

  auto options() const { return options_.load(); }

  RDMAPullReceiver &rdmaPullReceiver() const { return *rdmaPullReceiver_; }

  void dropConnections(Address addr) { ioWorker_.dropConnections(addr); }
  void dropConnections(const AddressList &endpoint) { ioWorker_.dropConnections(endpoint); }

  void checkConnections(Address addr, Duration expiredTime) { ioWorker_.checkConnections(addr, expiredTime); }
  void checkConnections(const AddressList &endpoint, Duration expiredTime) {
    ioWorker_.checkConnections(endpoint, expiredTime);
  }

 protected:
  void updateDefaultOptions() {
    std::lock_guard lock(optionsMutex_);
    auto options = std::make_shared<CoreRequestOptions>();
    options->timeout = config_.default_timeout();
    options->logLongRunningThreshold = config_.default_log_long_running_threshold();
    options->sendRetryTimes = config_.default_send_retry_times();
    options->compression = {config_.default_compression_level(),
                            config_.default_compression_threshold(),
                            config_.default_compress_payload_only()};
    options->enableRDMAControl = config_.enable_rdma_control() ||
                                 (rdmaControl_->nodeSharedReady() && config_.rdma_control().enable_node_shared());
    options->reportMetrics = config_.default_report_metrics();
    options_ = std::move(options);
  }

  CoTask<Void> checkIBDeviceFatalEvent() {
    XLOGF(DBG3, "start to check IB device fatal event");
    while (true) {
      auto result = co_await folly::coro::co_awaitTry(folly::coro::sleep(100_ms));
      if (result.hasException()) {
        break;
      }

      auto current = fatalEvents_.load(std::memory_order_acquire);
      auto fatalEvents = net::IBDevice::fatalEvent.load(std::memory_order_acquire);
      if (current < fatalEvents) {
        XLOGF(WARNING, "drop all connections because of IB device fatal events changed {} -> {}", current, fatalEvents);
        ioWorker_.dropConnections(true, true);
        fatalEvents_ = fatalEvents;
      }
    }
    XLOGF(DBG3, "stop to check IB device fatal event");
    co_return Void{};
  }

 private:
  serde::Services serdeServices_;
  const Config &config_;
  std::shared_ptr<RDMAControlImpl> rdmaControl_;
  std::shared_ptr<RDMAPullReceiver> rdmaPullReceiver_;

  ThreadPoolGroup tpg_;
  Processor processor_;
  IOWorker ioWorker_;
  ConnectionProbe connectionProbe_;
  std::mutex optionsMutex_;
  folly::atomic_shared_ptr<const CoreRequestOptions> options_{std::make_shared<CoreRequestOptions>()};
  std::unique_ptr<ConfigCallbackGuard> clientConfigGuard_;
  std::unique_ptr<ConfigCallbackGuard> rdmaConfigGuard_;

  folly::CancellationSource cancel_;
  folly::SemiFuture<Void> future_;
  std::atomic<uint64_t> fatalEvents_{0};
};

}  // namespace hf3fs::net
