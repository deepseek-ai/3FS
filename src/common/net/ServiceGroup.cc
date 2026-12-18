#include "common/net/ServiceGroup.h"

#include <chrono>
#include <folly/Random.h>
#include <folly/experimental/coro/Sleep.h>

namespace hf3fs::net {

ServiceGroup::ServiceGroup(const Config &config, ThreadPoolGroup &tpg)
    : config_(config),
      tpg_(tpg),
      processor_(serdeServices_, tpg.procThreadPool(), config_.processor()),
      ioWorker_(processor_, tpg.ioThreadPool(), tpg.connThreadPool(), config_.io_worker()),
      listener_(config_.listener(),
                config_.io_worker().ibsocket(),
                ioWorker_,
                tpg.connThreadPool(),
                config_.network_type()) {}

ServiceGroup::~ServiceGroup() {
  cancel_.requestCancellation();
  future_.wait();
}

Result<Void> ServiceGroup::setup() {
  RETURN_AND_LOG_ON_ERROR(listener_.setup());
  return Void{};
}

Result<Void> ServiceGroup::start() {
  auto name = config_.services().empty() ? "default" : *config_.services().begin();
  RETURN_AND_LOG_ON_ERROR(processor_.start(name));
  processor_.accessControl().reportMetrics(name);
  RETURN_AND_LOG_ON_ERROR(ioWorker_.start("Svr"));
  future_ = co_withCancellation(cancel_.getToken(), checkConnectionsRegularly())
                .scheduleOn(&tpg_.bgThreadPool().randomPick())
                .start();
  // Reload the access control whitelist in the background so the request path never
  // touches the filesystem (Processor::start already did the initial load). Always
  // started: enable / file are hot-updatable, so access control may be switched on at
  // runtime. Each round also refreshes the active rule counts (zero while disabled).
  aclReloadRunner_ = std::make_unique<BackgroundRunner>(tpg_.bgThreadPool());
  aclReloadRunner_->start(
      "AclReload",
      [this, name]() -> CoTask<void> {
        auto result = processor_.accessControl().reload();
        XLOGF_IF(ERR, result.hasError(), "AccessControlList reload failed: {}", result.error());
        processor_.accessControl().reportMetrics(name);
        co_return;
      },
      [this] { return config_.processor().access_control().reload_interval(); });
  return listener_.start(*this);
}

void ServiceGroup::stopAndJoin() {
  cancel_.requestCancellation();
  future_.wait();
  aclReloadRunner_.reset();  // BackgroundRunner's destructor blocks until the task exits
  auto name = config_.services().empty() ? "default" : *config_.services().begin();
  processor_.accessControl().reportMetrics(name, false /* active */);
  listener_.stopAndJoin();
  processor_.stopAndJoin();
  ioWorker_.stopAndJoin();
}

CoTask<void> ServiceGroup::checkConnectionsRegularly() {
  while (true) {
    XLOGF(DBG9, "server@{} check connections", fmt::ptr(this));
    auto types = config_.check_connections_types();
    auto expiredTime = config_.connection_expiration_time();
    for (auto t : types) {
      ioWorker().checkConnections(Address{0, 0, t}, expiredTime);
    }
    co_await folly::coro::sleep(config_.check_connections_interval().asMs());
  }
}

}  // namespace hf3fs::net
