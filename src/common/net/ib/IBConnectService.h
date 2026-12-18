#pragma once

#include <atomic>
#include <folly/IPAddressV4.h>
#include <map>

#include "common/net/ib/IBConnect.h"
#include "common/net/ib/IBDevice.h"
#include "common/net/ib/IBSocket.h"
#include "common/serde/CallContext.h"
#include "common/serde/Service.h"
#include "common/utils/Coroutine.h"
#include "common/utils/Duration.h"
#include "common/utils/Semaphore.h"

namespace hf3fs::net {

SERDE_SERVICE(IBConnect, 11) {
  // Access control off (full bypass): query/connect run over the TCP control plane
  // where no GID IP is available yet, so they must succeed for ANY peer — otherwise a
  // GID-only whitelisted machine could never establish the RDMA connection. The RPCs
  // running over the established connection are still checked per request, with the
  // GID IP available for ip_mode matching.
  static constexpr bool kAccessControl = false;
  SERDE_SERVICE_METHOD(query, 1, IBQueryReq, IBQueryRsp);
  SERDE_SERVICE_METHOD(connect, 2, IBConnectReq, IBConnectRsp);
};

class IBConnectService : public serde::ServiceWrapper<IBConnectService, IBConnect> {
 public:
  using AcceptFn = std::function<void(std::unique_ptr<IBSocket>)>;

  IBConnectService(const IBSocket::Config &config, AcceptFn accept, std::function<Duration()> acceptTimeout)
      : config_(config),
        accept_(std::move(accept)),
        acceptTimeout_(std::move(acceptTimeout)),
        connectionCount_(std::make_shared<std::atomic<int64_t>>(0)),
        acceptSem_(config_.max_concurrent_accepts() > 0 ? config_.max_concurrent_accepts() : 4096, 4096),
        configGuard_(config_.addCallbackGuard([this] {
          auto newMax = config_.max_concurrent_accepts();
          auto target = newMax > 0 ? newMax : 4096;
          if (target != acceptSem_.getUsableTokens()) {
            acceptSem_.changeUsableTokens(target);
          }
        })) {}

  CoTryTask<IBQueryRsp> query(serde::CallContext &ctx, const IBQueryReq &req);
  CoTryTask<IBConnectRsp> connect(serde::CallContext &ctx, const IBConnectReq &req);

  int64_t connectionCount() const { return connectionCount_->load(std::memory_order_relaxed); }

  // Test-only knobs for fault injection (no-op in NDEBUG builds, see IBConnect.cc).
  static std::atomic<uint64_t> &delayMs() {
    static std::atomic<uint64_t> delay{0};
    return delay;
  }

  static std::atomic<bool> &connectionLost() {
    static std::atomic<bool> val{false};
    return val;
  }

 private:
  friend class IBSocket;

  const IBSocket::Config &config_;
  AcceptFn accept_;
  std::function<Duration()> acceptTimeout_;
  std::shared_ptr<std::atomic<int64_t>> connectionCount_;
  Semaphore acceptSem_;
  std::unique_ptr<ConfigCallbackGuard> configGuard_;
};

}  // namespace hf3fs::net