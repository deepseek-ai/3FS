#pragma once

#include "common/serde/CallContext.h"
#include "fbs/meta/Service.h"
#include "meta/service/JsonOperations.h"
#include "meta/service/MetaOperator.h"

namespace hf3fs::meta::server {

class MetaSerdeService : public serde::ServiceWrapper<MetaSerdeService, MetaSerde> {
 public:
  MetaSerdeService(MetaOperator &meta, RootAccessPolicy::MetaIpsProvider metaIps = {})
      : meta_(meta),
        rootAccess_(meta.config().root_access(), std::move(metaIps)) {}

  Result<Void> startRootAccess() { return rootAccess_.start(); }

  serde::MethodAccess dynamicAccess(uint16_t methodId, const void *req) const {
    if (methodId == MetaSerde<>::kJsonRequestMethodId) {
      return JsonOperations::access(*static_cast<const JsonReq *>(req));
    }
    return MetaSerde<>::dynamicAccessWithPolicy(methodId, req, meta_.config().recursive_remove_root_requires_admin());
  }

#define META_SERVICE_METHOD(NAME, REQ, RESP)                                        \
  CoTryTask<RESP> NAME(serde::CallContext &ctx, REQ req) {                          \
    req.peerIp = ctx.transport() ? ctx.peer() : std::string();                      \
    if constexpr (std::is_same_v<REQ, RemoveReq> || std::is_same_v<REQ, RenameReq>) \
      return invokeRemoval<RESP>(std::move(req), &MetaOperator::NAME);              \
    else                                                                            \
      return meta_.NAME(std::move(req));                                            \
  }

  META_SERVICE_METHOD(statFs, StatFsReq, StatFsRsp);
  META_SERVICE_METHOD(stat, StatReq, StatRsp);
  META_SERVICE_METHOD(create, CreateReq, CreateRsp);
  META_SERVICE_METHOD(mkdirs, MkdirsReq, MkdirsRsp);
  META_SERVICE_METHOD(symlink, SymlinkReq, SymlinkRsp);
  META_SERVICE_METHOD(hardLink, HardLinkReq, HardLinkRsp);
  META_SERVICE_METHOD(remove, RemoveReq, RemoveRsp);
  META_SERVICE_METHOD(open, OpenReq, OpenRsp);
  META_SERVICE_METHOD(sync, SyncReq, SyncRsp);
  META_SERVICE_METHOD(close, CloseReq, CloseRsp);
  META_SERVICE_METHOD(rename, RenameReq, RenameRsp);
  META_SERVICE_METHOD(list, ListReq, ListRsp);
  META_SERVICE_METHOD(truncate, TruncateReq, TruncateRsp);
  META_SERVICE_METHOD(getRealPath, GetRealPathReq, GetRealPathRsp);
  META_SERVICE_METHOD(setAttr, SetAttrReq, SetAttrRsp);
  META_SERVICE_METHOD(pruneSession, PruneSessionReq, PruneSessionRsp);
  META_SERVICE_METHOD(dropUserCache, DropUserCacheReq, DropUserCacheRsp);
  META_SERVICE_METHOD(authenticate, AuthReq, AuthRsp);
  META_SERVICE_METHOD(lockDirectory, LockDirectoryReq, LockDirectoryRsp);
  META_SERVICE_METHOD(testRpc, TestRpcReq, TestRpcRsp);
  META_SERVICE_METHOD(batchStat, BatchStatReq, BatchStatRsp);
  META_SERVICE_METHOD(batchStatByPath, BatchStatByPathReq, BatchStatByPathRsp);
  META_SERVICE_METHOD(startMigration, StartMigrationReq, StartMigrationRsp);
  META_SERVICE_METHOD(completeMigration, CompleteMigrationReq, CompleteMigrationRsp);
  META_SERVICE_METHOD(removeSecondLayout, RemoveSecondLayoutReq, RemoveSecondLayoutRsp);
  META_SERVICE_METHOD(batchUpdateAtime, BatchUpdateAtimeReq, BatchUpdateAtimeRsp);
  META_SERVICE_METHOD(jsonRequest, JsonReq, JsonRsp);
  META_SERVICE_METHOD(reportReadSessions, ReportReadSessionsReq, ReportReadSessionsRsp);
  META_SERVICE_METHOD(queryReadSessions, QueryReadSessionsReq, QueryReadSessionsRsp);
  META_SERVICE_METHOD(mknod, MknodReq, MknodRsp);
#undef META_SERVICE_METHOD

 private:
  // remove and move-to-trash execute at ingress; neither is forwarded.
  template <typename Rsp, typename Req>
  CoTryTask<Rsp> invokeRemoval(Req req, CoTryTask<Rsp> (MetaOperator::*method)(Req)) {
    if (!req.user.isRoot()) co_return co_await (meta_.*method)(std::move(req));
    if constexpr (std::is_same_v<Req, RenameReq>) {
      if (!req.moveToTrash) co_return co_await (meta_.*method)(std::move(req));
    }
    auto policy = rootAccess_.snapshot();
    bool recursive = true;  // move-to-trash
    if constexpr (std::is_same_v<Req, RemoveReq>) recursive = req.recursive;
    const bool restricted = policy->enabled(recursive);
    // Only log targets and identity, never the complete request or token.
    auto target = [&] {
      if constexpr (std::is_same_v<Req, RemoveReq>)
        return fmt::format("path={}, recursive={}", req.path, req.recursive);
      else
        return fmt::format("src={}, dest={}, moveToTrash=true", req.src, req.dest);
    }();
    auto context = fmt::format("op={}, uid={}, gid={}, peerIp={}, client={}, requestId={}, target={}",
                               MetaSerde<>::getRpcName(req),
                               req.user.uid,
                               req.user.gid,
                               req.peerIp,
                               req.client,
                               req.uuid,
                               target);
    // Never trust wire clientIp/forward fields to authorize a deletion.
    if (restricted && !policy->allows(req.peerIp)) {
      XLOGF(CRITICAL, "Root access denied: {}, reason=IP not allowed", context);
      co_return makeError(MetaCode::kNoPermission, "Root deletion rejected by IP policy");
    }
    XLOGF(WARN,
          "Root operation admitted: {}, reason={}",
          context,
          restricted ? "IP allowed" : "outside enabled operations");
    auto result = co_await (meta_.*method)(std::move(req));
    XLOGF(WARN,
          "Root operation completed: {}, statusCode={}",
          context,
          result.hasError() ? result.error().code() : StatusCode::kOK);
    co_return result;
  }

  MetaOperator &meta_;
  RootAccessPolicy rootAccess_;
};

}  // namespace hf3fs::meta::server
