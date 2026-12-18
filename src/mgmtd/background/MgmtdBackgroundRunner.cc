#include "MgmtdBackgroundRunner.h"

#include <folly/logging/xlog.h>

#include "MgmtdChainsUpdater.h"
#include "MgmtdClientSessionsChecker.h"
#include "MgmtdHeartbeatChecker.h"
#include "MgmtdHeartbeater.h"
#include "MgmtdLeaseExtender.h"
#include "MgmtdMetricsUpdater.h"
#include "MgmtdNewBornChainsChecker.h"
#include "MgmtdRoutingInfoVersionUpdater.h"
#include "MgmtdTargetInfoLoader.h"
#include "MgmtdTargetInfoPersister.h"
#include "common/utils/BackgroundRunner.h"
#include "mgmtd/service/MgmtdConfig.h"
#include "mgmtd/service/MgmtdState.h"

namespace hf3fs::mgmtd {
MgmtdBackgroundRunner::MgmtdBackgroundRunner(MgmtdState &state, SerdeCtxCreator ctxCreator)
    : state_(state) {
  if (state_.env_->backgroundExecutor()) {
    backgroundRunner_ = std::make_unique<BackgroundRunner>(*state_.env_->backgroundExecutor());
    heartbeater_ = std::make_unique<MgmtdHeartbeater>(state_, std::move(ctxCreator));
    leaseExtender_ = std::make_unique<MgmtdLeaseExtender>(state_);
    chainsUpdater_ = std::make_unique<MgmtdChainsUpdater>(state_);
    clientSessionsChecker_ = std::make_unique<MgmtdClientSessionsChecker>(state_);
    heartbeatChecker_ = std::make_unique<MgmtdHeartbeatChecker>(state_);
    newBornChainsChecker_ = std::make_unique<MgmtdNewBornChainsChecker>(state_);
    routingInfoVersionUpdater_ = std::make_unique<MgmtdRoutingInfoVersionUpdater>(state_);
    metricsUpdater_ = std::make_unique<MgmtdMetricsUpdater>(state_);
    targetInfoPersister_ = std::make_unique<MgmtdTargetInfoPersister>(state_);
    targetInfoLoader_ = std::make_unique<MgmtdTargetInfoLoader>(state_);
  }
}

MgmtdBackgroundRunner::~MgmtdBackgroundRunner() {}

void MgmtdBackgroundRunner::start() {
  if (backgroundRunner_) {
    backgroundRunner_->start(
        "extendLease",
        [this] { return leaseExtender_->extend(); },
        state_.config_.extend_lease_interval_getter());

    // Wait for the first lease-extend round before starting the other
    // background tasks and before the server starts accepting: a
    // lease-winning restart writes the FDB lease record before its state is
    // loaded, so requests pointed at it by other mgmtds would all be answered
    // NotPrimary. Bounded so an FDB outage cannot block startup.
    auto timeout = state_.config_.extend_lease_interval() * 2;
    if (!leaseExtender_->waitFirstRound(timeout)) {
      XLOGF(CRITICAL, "First lease-extend round did not complete within {}", timeout);
    }

    backgroundRunner_->start(
        "checkClientSessions",
        [this] { return clientSessionsChecker_->check(); },
        state_.config_.check_status_interval_getter());
    backgroundRunner_->start(
        "checkNewBornChains",
        [this] { return newBornChainsChecker_->check(); },
        state_.config_.check_status_interval_getter());
    backgroundRunner_->start(
        "checkHeartbeat",
        [this] { return heartbeatChecker_->check(); },
        state_.config_.check_status_interval_getter());
    backgroundRunner_->start(
        "sendHeartbeat",
        [this] { return heartbeater_->send(); },
        state_.config_.send_heartbeat_interval_getter());
    backgroundRunner_->start(
        "updateChains",
        [this, lastUpdateTs = SteadyClock::now()]() mutable { return chainsUpdater_->update(lastUpdateTs); },
        state_.config_.update_chains_interval_getter());
    backgroundRunner_->start(
        "bumpRoutingInfoVersion",
        [this] { return routingInfoVersionUpdater_->update(); },
        state_.config_.bump_routing_info_version_interval_getter());
    backgroundRunner_->start(
        "updateMetrics",
        [this] { return metricsUpdater_->update(); },
        state_.config_.update_metrics_interval_getter());
    backgroundRunner_->start(
        "persistTargetInfo",
        [this] { return targetInfoPersister_->run(); },
        state_.config_.target_info_persist_interval_getter());
    backgroundRunner_->start(
        "loadTargetInfo",
        [this] { return targetInfoLoader_->run(); },
        state_.config_.target_info_load_interval_getter());
  }
}

CoTask<void> MgmtdBackgroundRunner::stop() {
  if (backgroundRunner_) {
    co_await backgroundRunner_->stopAll();
  }
}
}  // namespace hf3fs::mgmtd
