#pragma once

#include <folly/Executor.h>
#include <folly/futures/Future.h>
#include <map>

#include "common/net/TransportPool.h"
#include "common/utils/ConfigBase.h"
#include "common/utils/Coroutine.h"

namespace hf3fs::net {

// Owned and started only by net::Client. Probes existing outgoing RDMA connections;
// ServiceGroup's incoming connection checks and expiration policy are independent.
class ConnectionProbe {
 public:
  struct Config : public ConfigBase<Config> {
    CONFIG_HOT_UPDATED_ITEM(enabled, true);
    CONFIG_HOT_UPDATED_ITEM(interval, 5_s, [](Duration value) { return value >= 1_ms; });
    CONFIG_HOT_UPDATED_ITEM(timeout, 3_s, [](Duration value) { return value >= 1_ms; });
    CONFIG_HOT_UPDATED_ITEM(max_concurrency, 16u, ConfigCheckers::checkPositive);
    CONFIG_HOT_UPDATED_ITEM(failure_threshold, 5u, ConfigCheckers::checkPositive);
  };

  ConnectionProbe(IOWorker &ioWorker, const Config &config)
      : ioWorker_(ioWorker),
        config_(config) {}
  ~ConnectionProbe() { stopAndJoin(); }

  void start(folly::Executor &executor);
  // Call before stopping the processor, I/O worker, or its executors. In-flight
  // echo calls finish via their response/timeout; cancellation stops new sends.
  void stopAndJoin();

 private:
  using FailureMap = std::map<std::weak_ptr<Transport>, uint32_t, std::owner_less<std::weak_ptr<Transport>>>;

  CoTask<Void> run();
  CoTask<void> probeRound(FailureMap &failures);
  CoTask<uint32_t> probeOne(ConnectionManager::OutcomeTransportRef ref, uint32_t failures);

  IOWorker &ioWorker_;
  const Config &config_;
  CancellationSource cancel_;
  folly::SemiFuture<Void> future_ = folly::SemiFuture<Void>::makeEmpty();
};

}  // namespace hf3fs::net
