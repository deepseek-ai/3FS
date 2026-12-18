#include "ReadSessionManager.h"

#include <chrono>

#include "common/monitor/Recorder.h"
#include "meta_cache_directory/client/ReadSessions.h"

namespace hf3fs::meta::server {
namespace {
monitor::CountRecorder rejectedReadReports("meta_server.read_session_report_rejected");

std::vector<uint64_t> toIds(const std::vector<InodeId> &inodes) {
  std::vector<uint64_t> ids;
  ids.reserve(inodes.size());
  for (auto inode : inodes) ids.push_back(inode.u64());
  return ids;
}
}  // namespace

ReadSessionManager::ReadSessionManager(const ReadSessionConfig &config,
                                       meta_cache_directory::client::ReadSessionClient *client)
    : config_(config),
      client_(client) {}

uint32_t ReadSessionManager::ttlSeconds() const {
  return static_cast<uint32_t>(std::chrono::ceil<std::chrono::seconds>(config_.ttl()).count());
}

CoTryTask<ReportReadSessionsRsp> ReadSessionManager::report(const ReportReadSessionsReq &req) {
  CO_RETURN_ON_ERROR(req.valid());
  const auto now = UtcClock::now();
  // TTL starts at the directory's receipt. observedAt is only a freshness gate, rejecting
  // old or future batches before they can renew protection with a new receipt timestamp.
  const bool future = req.observedAt > now + 5_s;
  if (future || now - req.observedAt > config_.max_report_age()) {
    rejectedReadReports.addSample(1, {{monitor::TagKey::kTag, future ? "future" : "stale"}});
    co_return makeError(StatusCode::kInvalidArg, "read-session report is stale or has a future timestamp");
  }
  if (!client_) co_return makeError(MetaCode::kReadSessionNotReady, "read sessions require the meta cache directory");
  CO_RETURN_ON_ERROR(co_await client_->report(toIds(req.inodes)));
  co_return ReportReadSessionsRsp{};
}

CoTryTask<ReadSessionManager::CheckResult> ReadSessionManager::check(std::vector<InodeId> inodes) {
  if (!client_) co_return makeError(MetaCode::kReadSessionNotReady, "read sessions require the meta cache directory");
  auto answers = co_await client_->query(toIds(inodes), ttlSeconds());
  if (answers.firstError) {
    bool any = false;
    for (const auto &answer : answers.states) any = any || answer.has_value();
    if (!any) co_return makeError(std::move(*answers.firstError));
  }
  co_return CheckResult{std::move(answers.states)};
}

CoTryTask<QueryReadSessionsRsp> ReadSessionManager::query(const QueryReadSessionsReq &req) {
  CO_RETURN_ON_ERROR(req.valid());
  if (!client_) co_return makeError(MetaCode::kReadSessionNotReady, "read sessions require the meta cache directory");
  auto answers = co_await client_->query(toIds(req.inodes), ttlSeconds());
  if (answers.firstError) co_return makeError(std::move(*answers.firstError));
  QueryReadSessionsRsp rsp;
  rsp.ttlSeconds = ttlSeconds();
  // The directory answers only held or idle. A full TTL bounds the remaining time, so a
  // previous-release peer rechecks a held inode no earlier than needed.
  rsp.remainingSeconds.reserve(answers.states.size());
  for (auto answer : answers.states)
    rsp.remainingSeconds.push_back(*answer == ReadSessionState::kHeld ? rsp.ttlSeconds : 0);
  co_return rsp;
}

}  // namespace hf3fs::meta::server
