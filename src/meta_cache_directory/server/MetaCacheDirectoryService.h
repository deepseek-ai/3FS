#pragma once

#include <functional>
#include <memory>
#include <unordered_map>
#include <utility>

#include "common/serde/CallContext.h"
#include "meta_cache_directory/common/SerdeService.h"
#include "meta_cache_directory/server/DirectoryShard.h"
#include "meta_cache_directory/server/ReadSessionStore.h"

namespace hf3fs::meta_cache_directory::server {

// Routes the directory RPCs to the locally hosted shards. A node hosts several
// shards, so every request is dispatched by its `shard` field. The service keeps
// each shard's table and state machine alive until sockets have drained.
class MetaCacheDirectoryService : public serde::ServiceWrapper<MetaCacheDirectoryService, MetaCacheDirectorySerde> {
 public:
  using ShardMap = std::unordered_map<uint32_t, std::shared_ptr<DirectoryShard>>;

  explicit MetaCacheDirectoryService(ShardMap shards,
                                     std::function<Result<Void>()> healthCheck = {},
                                     std::shared_ptr<ReadSessionStore> readSessions = {})
      : shards_(std::move(shards)),
        healthCheck_(std::move(healthCheck)),
        readSessions_(std::move(readSessions)) {}

  // Read-session RPCs go to a dedicated coroutines pool, away from begin/finish.
  static bool usesReadSessionPool(uint16_t serviceId, uint16_t methodId) {
    using Serde = MetaCacheDirectorySerde<>;
    return serviceId == Serde::kServiceID &&
           (methodId == Serde::reportReadSessionsMethodId || methodId == Serde::queryReadSessionsMethodId);
  }

  // Batch items are independent: each shard reports its own result, so partial
  // batches succeed. Empty batches fail the whole call.
  CoTryTask<BeginRsp> begin(serde::CallContext &, const BeginReq &request) {
    CO_RETURN_ON_ERROR(checkBatch(request.items.size()));
    BeginRsp response;
    response.results.reserve(request.items.size());
    for (const auto &item : request.items) {
      auto shard = find(item.shard);
      if (!shard) {
        response.results.emplace_back(makeError(shard.error()));
        continue;
      }
      response.results.emplace_back(
          (*shard)->begin(item.shard, item.instanceId, item.attempt, item.buckets, item.commitFence));
    }
    co_return response;
  }

  CoTryTask<FinishRsp> finish(serde::CallContext &, const FinishReq &request) {
    CO_RETURN_ON_ERROR(checkBatch(request.items.size()));
    FinishRsp response;
    response.results.reserve(request.items.size());
    for (const auto &item : request.items) {
      auto shard = find(item.shard);
      if (!shard) {
        response.results.emplace_back(makeError(shard.error()));
        continue;
      }
      response.results.emplace_back((*shard)->finish(item.instanceId, item.shard, item.attempt, item.upperBound));
    }
    co_return response;
  }

  // Readonly liveness check: the controller checks every shard a node hosts in
  // one call and receives one result per item.
  CoTryTask<ProbeBatchRsp> probeBatch(serde::CallContext &, const ProbeBatchReq &request) {
    CO_RETURN_ON_ERROR(checkBatch(request.items.size()));
    ProbeBatchRsp response;
    // All valid shard items share one server-wide FDB health snapshot.
    const auto health = healthCheck_ ? healthCheck_() : Result<Void>(Void{});
    response.results.reserve(request.items.size());
    for (const auto &item : request.items) {
      auto shard = find(item.shard);
      if (!shard) {
        response.results.emplace_back(makeError(shard.error()));
        continue;
      }
      auto checked = (*shard)->checkInstance(item.shard, item.instanceId);
      // Keep begin/finish reachable while the controller confirms sustained
      // failure and executes DRAIN -> BYPASS. In particular, refusing finish
      // here would prevent an overloaded directory from recovering.
      if (checked && !health) checked = makeError(health.error());
      response.results.emplace_back(std::move(checked));
    }
    co_return response;
  }

  // Read sessions are accepted only for the instance this process serves; a
  // refused item makes Meta retry after refreshing its control records.
  CoTryTask<ReportReadSessionsRsp> reportReadSessions(serde::CallContext &, const ReportReadSessionsReq &request) {
    co_return serveReadSessions<ReportReadSessionsRsp>(request, &ReadSessionStore::report);
  }

  CoTryTask<QueryReadSessionsRsp> queryReadSessions(serde::CallContext &, const QueryReadSessionsReq &request) {
    co_return serveReadSessions<QueryReadSessionsRsp>(request, &ReadSessionStore::query);
  }

 private:
  template <typename Rsp, typename Req, typename Op>
  Result<Rsp> serveReadSessions(const Req &request, Op op) const {
    RETURN_ON_ERROR(checkBatch(request.items.size()));
    Rsp response;
    response.results.reserve(request.items.size());
    const auto now = BootClock::now();
    for (const auto &item : request.items) {
      auto checked = checkReadSessionInstance(item);
      if (!checked) {
        response.results.emplace_back(makeError(checked.error()));
        continue;
      }
      response.results.emplace_back((readSessions_.get()->*op)(item.shard, item.instanceId, item.inodes, now));
    }
    return response;
  }

  Result<Void> checkReadSessionInstance(const ReadSessionItem &item) const {
    if (!readSessions_) return makeError(StatusCode::kNotImplemented, "read sessions are not served");
    auto shard = find(item.shard);
    RETURN_ON_ERROR(shard);
    return (*shard)->checkInstance(item.shard, item.instanceId);
  }

  // Older clients may finish attempts from several transactions in one batch.
  Result<Void> checkBatch(size_t size) const {
    if (size == 0) return makeError(StatusCode::kInvalidArg, "invalid cache directory batch size");
    return Void{};
  }

  Result<DirectoryShard *> find(uint32_t shard) const {
    // A shard that moved to another node looks like a refusal to the caller,
    // which retries after refreshing its control records.
    auto it = shards_.find(shard);
    if (it == shards_.end() || !it->second)
      return makeError(RPCCode::kRequestRefused, "cache directory shard is not hosted on this node");
    return it->second.get();
  }

  ShardMap shards_;
  std::function<Result<Void>()> healthCheck_;
  std::shared_ptr<ReadSessionStore> readSessions_;
};

}  // namespace hf3fs::meta_cache_directory::server
