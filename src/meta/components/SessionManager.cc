#include "meta/components/SessionManager.h"

#include <algorithm>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <fmt/format.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/Collect.h>
#include <folly/functional/Partial.h>
#include <folly/logging/xlog.h>
#include <memory>
#include <optional>
#include <set>
#include <string_view>
#include <utility>
#include <vector>

#include "common/app/ApplicationBase.h"
#include "common/app/NodeId.h"
#include "common/kv/ITransaction.h"
#include "common/kv/WithTransaction.h"
#include "common/monitor/Recorder.h"
#include "common/serde/Serde.h"
#include "common/utils/BackgroundRunner.h"
#include "common/utils/Coroutine.h"
#include "common/utils/OptionalUtils.h"
#include "common/utils/Result.h"
#include "common/utils/UtcTime.h"
#include "common/utils/Uuid.h"
#include "fbs/core/user/User.h"
#include "fbs/meta/Common.h"
#include "fbs/meta/Service.h"
#include "fbs/meta/Utils.h"
#include "fdb/FDBRetryStrategy.h"
#include "fmt/core.h"
#include "meta/event/Event.h"
#include "meta/store/FileSession.h"
#include "meta/store/Inode.h"
#include "meta/store/ops/SetAttr.h"

namespace hf3fs::meta::server {

namespace {

monitor::CountRecorder pruned("meta_server.sessions_pruned");
monitor::CountRecorder pruneFailed("meta_server.sessions_prune_failed");
monitor::OperationRecorder sessionScan("meta_server.session_scan", std::nullopt, true);
monitor::CountRecorder sessionScanPages("meta_server.session_scan_pages");
monitor::ValueRecorder writeSessions("meta_server.write_sessions", std::nullopt, false, true);
monitor::ValueRecorder writeSessionInodes("meta_server.write_session_inodes", std::nullopt, false, true);
monitor::ValueRecorder writeSessionClients("meta_server.write_session_clients", std::nullopt, false, true);
monitor::ValueRecorder sessionScanLastSuccess("meta_server.session_scan_last_success_time", std::nullopt, false, true);

}  // namespace

/** SessionManager::CloseTask */
CoTryTask<void> SessionManager::CloseTask::run(SessionManager &manager) {
  XLOGF_IF(FATAL, !manager.close_, "close_ not set");
  auto req = CloseReq({}, session_.inodeId, SessionInfo(session_.clientId, session_.sessionId), true, {}, {});
  req.client = session_.clientId;
  req.clientFeatures = kSupportedClientFeatures;
  req.pruneSession = true;
  auto close = co_await manager.close_(req);
  XLOGF_IF(ERR,
           !close && close.error().code() != MetaCode::kNotFound,
           "SessionManager failed to close {}, error {}",
           req.inode,
           close.error());
  co_return close;
}

/** SessionManager */
void SessionManager::start(CPUExecutorGroup &exec) {
  XLOGF(DBG, "SessionManager start");

  closeWorkers_ = std::make_unique<CoroutinesPool<std::unique_ptr<CloseTask>>>(config_.close_workers());
  closeWorkers_->start([&](auto task) -> CoTask<void> { co_await task->run(*this); }, exec);

  scanRunner_ = std::make_unique<BackgroundRunner>(&exec.pickNext());
  scanRunner_->start("SessionScan", folly::partial(&SessionManager::scanTask, this), config_.scan_interval_getter());
  scanRunner_->start("SessionCleanup",
                     folly::partial(&SessionManager::cleanupTask, this),
                     config_.cleanup_interval_getter());

  XLOGF(INFO, "SessionManager started!");
}

void SessionManager::stopAndJoin() {
  XLOGF(DBG, "SessionManager stop.");
  stop_ = true;
  if (scanRunner_) {
    folly::coro::blockingWait(scanRunner_->stopAll());
    scanRunner_.reset();
  }
  if (closeWorkers_) {
    closeWorkers_->stopAndJoin();
    closeWorkers_.reset();
  }
  XLOGF(INFO, "SessionManager stopped.");
}

CoTryTask<void> SessionManager::updateActiveClients(const Snapshot &snapshot) {
  std::set<Uuid> clientsWithSession;
  auto updateClientTimestamp = [&](auto uuid, auto extendTs) {
    clientsWithSession.insert(uuid);
    if (!clients_.contains(uuid)) {
      clients_[uuid].found = SteadyClock::now();
    }
    clients_[uuid].lastExtend = std::max(clients_[uuid].lastExtend, extendTs);
  };

  for (const auto &[client, timestamp] : snapshot.clientTimestamps) {
    updateClientTimestamp(client, timestamp);
  }

  auto result = co_await mgmtd_->listClientSessions(/*onlyHeartbeats=*/true);
  CO_RETURN_ON_ERROR(result);
  for (auto &session : result->sessions) {
    auto uuid = Uuid::fromHexString(session.clientId);
    if (!uuid || *uuid == Uuid::zero()) {
      XLOGF(CRITICAL, "Invalid mgmtd client session {}", session);
      continue;
    }
    updateClientTimestamp(*uuid, session.lastExtend);
  }
  if (result->bootstrapping) {
    co_return makeError(MgmtdClientCode::kRoutingInfoNotReady, "Mgmtd is bootstrapping");
  }

  auto iter = clients_.begin();
  while (iter != clients_.end()) {
    auto dead = iter->second.isDeadAt(snapshot.startedAt, snapshot.steadyStartedAt, config_.session_timeout());
    if (!clientsWithSession.contains(iter->first) && dead) {
      iter = clients_.erase(iter);
    } else {
      iter++;
    }
  }

  co_return Void{};
}

CoTryTask<void> SessionManager::cleanDeadSessions(UtcTime utcTs, SteadyTime steadyTs) {
  if (!config_.enable()) {
    XLOGF_EVERY_MS(INFO, 60000, "SessionManager cleanup disabled");
    co_return Void{};
  }

  auto prune = co_await loadPrune();
  CO_RETURN_ON_ERROR(prune);

  for (size_t shard = 0; shard < FileSession::kShard; shard++) {
    std::optional<FileSession> prev;
    while (true) {
      if (stop_) co_return makeError(StatusCode::kInterrupted, "stopping");

      auto page = co_await loadSessions(shard, prev, config_.scan_batch());
      CO_RETURN_ON_ERROR(page);
      if (!page->sessions.empty()) prev = page->sessions.back();

      for (auto &session : page->sessions) {
        XLOGF_IF(CRITICAL, session.clientId.uuid == Uuid::zero(), "invalid session {}", session);
        auto dead = false;
        // The cleanup pass can observe sessions newer than the published scan. A fresh open
        // must not inherit its client's old liveness decision from that earlier scan.
        if (utcTs > session.timestamp && utcTs - session.timestamp > config_.session_timeout() &&
            clients_.contains(session.clientId.uuid) &&
            clients_[session.clientId.uuid].isDeadAt(utcTs, steadyTs, config_.session_timeout())) {
          XLOGF(WARN, "Found expired file session {}", session);
          dead = true;
        } else if (prune->contains(session.sessionId)) {
          XLOGF(WARN, "Found file session need prune {}", session);
          dead = true;
        }
        if (!dead) continue;

        Event(Event::Type::PruneSession)
            .addField("inode", session.inodeId)
            .addField("host", session.clientId.hostname)
            .addField("session", session.sessionId.toHexString())
            .addField("session_ts", session.timestamp.serdeToReadable())
            .log();

        metaEventTraceLog_.append(MetaEventTrace{.eventType = Event::Type::PruneSession,
                                                 .inodeId = session.inodeId,
                                                 .client = session.clientId,
                                                 .extraInfo = session.timestamp.serdeToReadable()});

        auto result = co_await pruneSession(session);
        if (result.hasError()) {
          pruneFailed.addSample(1);
          XLOGF(ERR, "Prune file session {} failed, result {}", session, result);
          CO_RETURN_ERROR(result);
        }
        pruned.addSample(1);
        // Only after the stamp: an earlier close would remove the session, and the stamp skips
        // sessions already gone, while a close without a length change sets no times.
        if (config_.sync_on_prune_session()) {
          co_await closeWorkers_->enqueue(std::make_unique<CloseTask>(session));
        }
      }
      if (!page->hasMore) break;
    }
  }

  co_return co_await removePrune(*prune);
}

CoTryTask<void> SessionManager::removePrune(const std::map<Uuid, FileSession> &prune) {
  // One transaction per batch keeps each commit far below FDB's size and time limits. A failed
  // batch leaves its records and the later ones to the next round; their sessions are already
  // removed, so that round only removes the records again.
  auto iter = prune.begin();
  while (iter != prune.end()) {
    if (stop_) co_return makeError(StatusCode::kInterrupted, "stopping");
    auto batchBegin = iter;
    auto batchEnd = iter;
    for (size_t n = config_.prune_batch(); n > 0 && batchEnd != prune.end(); --n) ++batchEnd;
    auto result = co_await kv::WithTransaction(kv::FDBRetryStrategy{})
                      .run(kvEngine_->createReadWriteTransaction(), [&](auto &txn) -> CoTryTask<void> {
                        for (auto it = batchBegin; it != batchEnd; ++it) {
                          CO_RETURN_ON_ERROR(co_await it->second.remove(txn));
                        }
                        co_return Void{};
                      });
    if (result.hasError()) {
      XLOGF(ERR,
            "Remove prune records failed, {} of {} left, error {}",
            std::distance(iter, prune.end()),
            prune.size(),
            result.error());
      CO_RETURN_ERROR(result);
    }
    iter = batchEnd;
  }
  co_return Void{};
}

CoTryTask<void> SessionManager::pruneSession(const FileSession &session) {
  // No fallback without the time update: conflicts are transient and succeed on retry or in the
  // next round, while a failing inode read or write is a real incident, not something to hide by
  // dropping the session alone.
  const auto updateTime = config_.update_time_on_prune();
  auto txn = kvEngine_->createReadWriteTransaction();
  co_return co_await kv::WithTransaction(kv::FDBRetryStrategy{})
      .run(std::move(txn), [&](IReadWriteTransaction &txn) -> CoTryTask<void> {
        if (!updateTime) co_return co_await session.remove(txn);

        // The client may have written data without a successful sync/close carrying its write
        // time, so treat the pruned write session as a possible write: advance mtime/ctime, which
        // lets timestamp-based change detection notice it. Meta has no write time, so it uses its
        // own clock. Both values strictly increase, even past a future mtime. Length and lazy EOF
        // are left to sync_on_prune_session. Only a session still present is stamped, so a later
        // close or a retry after an unknown commit does not advance them again. Both reads are
        // conflict reads: a concurrent close or owner write retries this transaction.
        auto exists = co_await FileSession::load(txn, session.inodeId, session.sessionId);
        CO_RETURN_ON_ERROR(exists);
        if (!exists->has_value()) co_return Void{};
        CO_RETURN_ON_ERROR(co_await session.remove(txn));
        auto inode = co_await Inode::load(txn, session.inodeId);
        CO_RETURN_ON_ERROR(inode);
        if (!inode->has_value() || !(*inode)->isFile() || ((*inode)->acl.iflags & FS_IMMUTABLE_FL)) co_return Void{};
        auto now = UtcClock::now();
        if (timeGranularity_) now = now.castGranularity(timeGranularity_());
        SetAttr::advanceAuto((*inode)->mtime, now);
        SetAttr::advanceAuto((*inode)->ctime, now);
        co_return co_await (*inode)->store(txn);
      });
}

CoTask<void> SessionManager::scanTask() {
  auto guard = sessionScan.record();
  auto result = co_await refreshSnapshot();
  guard.reportWithCode(result ? StatusCode::kOK : result.error().code());
  XLOGF_IF(ERR, !result, "Failed to scan file sessions, {}", result.error());
}

CoTryTask<void> SessionManager::scanShard(size_t shard, size_t batch, folly::Synchronized<Snapshot *> &next) {
  std::optional<FileSession> prev;
  while (true) {
    if (stop_) co_return makeError(StatusCode::kInterrupted, "stopping");
    auto page = co_await loadSessions(shard, prev, batch);
    CO_RETURN_ON_ERROR(page);
    if (!page->sessions.empty()) prev = page->sessions.back();
    next.withWLock([&](Snapshot *snapshot) {
      snapshot->sessionCount += page->sessions.size();
      for (const auto &session : page->sessions) {
        XLOGF_IF(CRITICAL, session.clientId.uuid == Uuid::zero(), "invalid session {}", session);
        snapshot->writingInodes.insert(session.inodeId);
        auto &timestamp = snapshot->clientTimestamps[session.clientId.uuid];
        timestamp = std::max(timestamp, session.timestamp);
      }
    });
    if (!page->hasMore) co_return Void{};
  }
}

CoTryTask<void> SessionManager::refreshSnapshot() {
  auto next = std::make_shared<Snapshot>();
  next->startedAt = UtcClock::now();
  next->steadyStartedAt = SteadyClock::now();
  // Shards run concurrently and add each page to the unpublished snapshot.
  folly::Synchronized<Snapshot *> building(next.get());
  const auto batch = config_.scan_batch();
  std::vector<CoTryTask<void>> tasks;
  tasks.reserve(FileSession::kShard);
  for (size_t shard = 0; shard < FileSession::kShard; ++shard) tasks.push_back(scanShard(shard, batch, building));
  auto results = co_await folly::coro::collectAllWindowed(std::move(tasks), config_.scan_concurrent());
  for (const auto &result : results) CO_RETURN_ON_ERROR(result);
  if (stop_) co_return makeError(StatusCode::kInterrupted, "stopping");
  auto previous = snapshot_.withWLock([&](auto &current) {
    next->generation = current ? current->generation + 1 : 1;
    return std::exchange(current, next);
  });
  // Releasing a large inode set must not hold up GC readers of the new snapshot.
  previous.reset();
  writeSessions.set(next->sessionCount);
  writeSessionInodes.set(next->writingInodes.size());
  writeSessionClients.set(next->clientTimestamps.size());
  sessionScanLastSuccess.set(UtcClock::now().toMicroseconds() / 1000000);
  co_return Void{};
}

CoTask<void> SessionManager::cleanupTask() {
  auto view = snapshot();
  if (stop_ || !view || view->generation == cleanupGeneration_) co_return;
  // Never repeat a liveness decision using an old scan after a failed maintenance pass.
  cleanupGeneration_ = view->generation;
  auto update = co_await updateActiveClients(*view);
  if (!update) {
    XLOGF(ERR, "Failed to update active client list, {}", update);
    co_return;
  }
  if (isFirstMeta(*mgmtd_, nodeId_)) {
    XLOGF(INFO, "MetaServer {} is first active meta, clean dead sessions", nodeId_);
    auto clean = co_await cleanDeadSessions(view->startedAt, view->steadyStartedAt);
    XLOGF_IF(ERR, !clean, "Failed to clean dead sessions, {}", clean);
  }
  co_return;
}

CoTryTask<std::map<Uuid, FileSession>> SessionManager::loadPrune() {
  // Read in pages, each in its own transaction: a single read of every record could outlive
  // FDB's transaction time limit and fail on every retry.
  const size_t maxRecords = config_.prune_max_per_round();
  std::map<Uuid, FileSession> prune;
  std::optional<Uuid> prev;
  while (prune.size() < maxRecords) {
    if (stop_) co_return makeError(StatusCode::kInterrupted, "stopping");
    const auto limit = std::min<size_t>(config_.prune_batch(), maxRecords - prune.size());
    auto page = co_await kv::WithTransaction(kv::FDBRetryStrategy{})
                    .run(kvEngine_->createReadonlyTransaction(), [&](auto &txn) -> CoTryTask<FileSession::ScanResult> {
                      co_return co_await FileSession::listPrunePage(txn, prev, limit);
                    });
    CO_RETURN_ON_ERROR(page);
    for (auto &session : page->sessions) {
      prev = session.sessionId;
      prune.emplace(session.sessionId, std::move(session));
    }
    if (!page->hasMore) break;
  }
  XLOGF_IF(INFO, !prune.empty(), "SessionManager found {} sessions to prune", prune.size());
  co_return prune;
}

CoTryTask<FileSession::ScanResult> SessionManager::loadSessions(size_t shard,
                                                                std::optional<FileSession> prev,
                                                                size_t batch) {
  co_return co_await kv::WithTransaction(kv::FDBRetryStrategy{})
      .run(kvEngine_->createReadonlyTransaction(), [&](auto &txn) -> CoTryTask<FileSession::ScanResult> {
        sessionScanPages.addSample(1);
        co_return co_await FileSession::scanPage(txn, shard, prev, batch);
      });
}

}  // namespace hf3fs::meta::server
