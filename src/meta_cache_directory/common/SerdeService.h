#pragma once

#include <array>
#include <optional>

#include "common/serde/Service.h"
#include "meta_cache_directory/common/Protocol.h"

namespace hf3fs::meta_cache_directory {

// One logical shard inside a batch. Items are independent: the server applies
// them in order and reports one result per item, so a failing shard does not
// roll back the successes.
struct BeginItem {
  SERDE_STRUCT_FIELD(shard, uint32_t(0));
  SERDE_STRUCT_FIELD(instanceId, Uuid::zero());
  SERDE_STRUCT_FIELD(attempt, AttemptId{});
  SERDE_STRUCT_FIELD(buckets, std::vector<uint64_t>{});
  SERDE_STRUCT_FIELD(commitFence, CommitFence{});
};

struct BeginReq {
  SERDE_STRUCT_FIELD(items, std::vector<BeginItem>{});
};

struct BeginRsp {
  // Aligned with BeginReq::items.
  SERDE_STRUCT_FIELD(results, std::vector<Result<Void>>{});
};

// upperBound: the definite commit version or a bound obtained from the
// registration's CommitFence. Empty means the attempt definitely did not commit.
struct FinishItem {
  SERDE_STRUCT_FIELD(shard, uint32_t(0));
  SERDE_STRUCT_FIELD(instanceId, Uuid::zero());
  SERDE_STRUCT_FIELD(attempt, AttemptId{});
  SERDE_STRUCT_FIELD(upperBound, std::optional<uint64_t>{});
};

struct FinishReq {
  SERDE_STRUCT_FIELD(items, std::vector<FinishItem>{});
};

struct FinishRsp {
  // Aligned with FinishReq::items.
  SERDE_STRUCT_FIELD(results, std::vector<Result<Void>>{});
};

static_assert(serde::Serializable<BeginReq>);
static_assert(serde::Serializable<BeginRsp>);
static_assert(serde::Serializable<FinishReq>);
static_assert(serde::Serializable<FinishRsp>);

// Readonly liveness checks for every shard of one server, so a controller round
// contacts a node once instead of once per shard.
struct ProbeItem {
  SERDE_STRUCT_FIELD(shard, uint32_t(0));
  SERDE_STRUCT_FIELD(instanceId, Uuid::zero());
};

struct ProbeBatchReq {
  SERDE_STRUCT_FIELD(items, std::vector<ProbeItem>{});
};

struct ProbeBatchRsp {
  // Aligned with ProbeBatchReq::items.
  SERDE_STRUCT_FIELD(results, std::vector<Result<Void>>{});
};

static_assert(serde::Serializable<ProbeBatchReq>);
static_assert(serde::Serializable<ProbeBatchRsp>);

// Read sessions of one shard, sent to the instance named by its control record.
// Inode ids must not exceed ReadSessionLayout::kMaxId and must map to `shard`.
struct ReadSessionItem {
  SERDE_STRUCT_FIELD(shard, uint32_t(0));
  SERDE_STRUCT_FIELD(instanceId, Uuid::zero());
  SERDE_STRUCT_FIELD(inodes, std::vector<uint64_t>{});
};

// Records the receipt time of every inode. Items are independent.
struct ReportReadSessionsReq {
  SERDE_STRUCT_FIELD(items, std::vector<ReadSessionItem>{});
};

struct ReportReadSessionsRsp {
  // Aligned with ReportReadSessionsReq::items.
  SERDE_STRUCT_FIELD(results, std::vector<Result<Void>>{});
};

// Whether an inode has an unexpired report. A reader can renew its reports
// indefinitely, so the remaining TTL predicts nothing and is not returned.
// One byte on the wire; receivers treat any other value as a malformed reply.
enum class ReadSessionState : uint8_t {
  kIdle = 0,
  kHeld = 1,
};

// The state of every inode. An item fails with kReadSessionNotReady until its
// instance has collected reports for a full TTL.
struct QueryReadSessionsReq {
  SERDE_STRUCT_FIELD(items, std::vector<ReadSessionItem>{});
};

struct ReadSessionReply {
  // Aligned with the item's inodes.
  SERDE_STRUCT_FIELD(states, std::vector<ReadSessionState>{});
  // The directory's report TTL, rounded up to seconds.
  SERDE_STRUCT_FIELD(ttlSeconds, uint32_t(0));
};

struct QueryReadSessionsRsp {
  // Aligned with QueryReadSessionsReq::items.
  SERDE_STRUCT_FIELD(results, std::vector<Result<ReadSessionReply>>{});
};

static_assert(serde::Serializable<ReportReadSessionsReq>);
static_assert(serde::Serializable<ReportReadSessionsRsp>);
static_assert(serde::Serializable<QueryReadSessionsReq>);
static_assert(serde::Serializable<QueryReadSessionsRsp>);

// The region descriptor is published in the FDB control record together with
// the shard mode; there is no RPC for it.
SERDE_SERVICE(MetaCacheDirectorySerde, 0xF2) {
  static constexpr auto kReadonlyMethodIds = std::array<uint16_t, 2>{3, 5};
  SERDE_SERVICE_METHOD(begin, 1, BeginReq, BeginRsp);
  SERDE_SERVICE_METHOD(finish, 2, FinishReq, FinishRsp);
  SERDE_SERVICE_METHOD(probeBatch, 3, ProbeBatchReq, ProbeBatchRsp);
  SERDE_SERVICE_METHOD(reportReadSessions, 4, ReportReadSessionsReq, ReportReadSessionsRsp);
  SERDE_SERVICE_METHOD(queryReadSessions, 5, QueryReadSessionsReq, QueryReadSessionsRsp);
};

}  // namespace hf3fs::meta_cache_directory
