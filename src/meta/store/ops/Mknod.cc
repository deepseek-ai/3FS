#include <cassert>
#include <folly/logging/xlog.h>
#include <memory>
#include <sys/stat.h>

#include "common/kv/ITransaction.h"
#include "common/utils/Coroutine.h"
#include "common/utils/MagicEnum.hpp"
#include "common/utils/Result.h"
#include "meta/event/Event.h"
#include "meta/store/MetaStore.h"
#include "meta/store/Operation.h"
#include "meta/store/ops/SetAttr.h"

namespace hf3fs::meta::server {

/** MetaStore::mknod: create a FIFO or Unix domain socket inode. */
class MknodOp : public Operation<MknodRsp> {
 public:
  MknodOp(MetaStore &meta, const MknodReq &req)
      : Operation<MknodRsp>(meta),
        req_(req) {}

  OPERATION_TAGS(req_);

  CoTryTask<MknodRsp> run(IReadWriteTransaction &txn) override {
    XLOGF(DBG, "MknodOp {}", req_);

    CHECK_REQUEST(req_);
    // The reply holds the new inode: check before creating it, not when replying.
    if (!(req_.clientFeatures & uint8_t(ClientFeature::SpecialInode))) {
      co_return makeError(StatusCode::kNotSupported, "client lacks SpecialInode feature");
    }

    auto resolveResult = co_await resolve(txn, req_.user).path(req_.path, AtFlags(AT_SYMLINK_NOFOLLOW));
    CO_RETURN_ON_ERROR(resolveResult);
    if (resolveResult->dirEntry.has_value()) {
      auto &entry = *resolveResult->dirEntry;
      if (entry.uuid != Uuid::zero() && entry.uuid == req_.uuid) {
        // this may happens when FDB returns commit_unknown_result, or we failed to send response to client
        XLOGF(CRITICAL, "Mknod already created, dst {}, req {}, uuid {}", entry, req_, req_.uuid);
        auto inode = co_await entry.snapshotLoadInode(txn);
        CO_RETURN_ON_ERROR(inode);
        co_return MknodRsp(std::move(*inode));
      }
      co_return makeError(MetaCode::kExists);
    }

    // check permission and lock
    auto parent = co_await resolveResult->getParentInode(txn);
    CO_RETURN_ON_ERROR(parent);
    CO_RETURN_ON_ERROR(parent->acl.checkPermission(req_.user, AccessType::WRITE));
    CO_RETURN_ON_ERROR(parent->asDirectory().checkLock(req_.client));
    if (!parent->nlink) {
      co_return makeError(MetaCode::kNotFound,
                          fmt::format("{}, Directory {} is removed", req_.path, resolveResult->getParentId()));
    }
    if (parent->asDirectory().isBlobDir()) {
      co_return makeError(StatusCode::kNotSupported, "blob dir doesn't support mknod");
    }

    auto inodeId = co_await allocateInodeId(txn);
    CO_RETURN_ON_ERROR(inodeId);

    assert(req_.path.path.has_value());
    InodeId parentId = resolveResult->getParentId();
    DirEntry entry = DirEntry::newSpecial(parentId, req_.path.path->filename().native(), *inodeId, req_.kind);
    entry.uuid = req_.uuid;
    auto ts = now();
    Inode inode =
        Inode::newSpecial(*inodeId, req_.kind, Acl(req_.user.uid, req_.user.gid, Permission(req_.perm & ALLPERMS)), ts);
    if (parent->acl.perm & S_ISGID) {
      // like create: inherit the group of a set-group-ID directory
      inode.acl.gid = parent->acl.gid;
      inode.acl.perm =
          SetAttr::inheritedGroupPerm(inode.acl.perm, parent->acl.gid, req_.user, config().userGroupsTrusted());
    }

    // NOTE: add parent inode and dirEntry into read conflict set.
    // add parent inode into read conflict set to prevent parent is removed concurrently
    CO_RETURN_ON_ERROR(co_await Inode(parentId).addIntoReadConflict(txn));
    // add directory entry into read conflict set to prevent concurrent create
    CO_RETURN_ON_ERROR(co_await entry.addIntoReadConflict(txn));
    CO_RETURN_ON_ERROR(co_await SetAttr::touchParent(txn, *parent, ts, config().dir_time_granularity()));

    // create inode and dirEntry
    CO_RETURN_ON_ERROR(co_await entry.store(txn));
    CO_RETURN_ON_ERROR(co_await inode.store(txn));

    addEvent(Event::Type::Mknod)
        .addField("parent", entry.parent)
        .addField("name", entry.name)
        .addField("inode", inode.id)
        .addField("kind", std::string(magic_enum::enum_name(req_.kind)))
        .addField("user", req_.user.uid)
        .addField("host", req_.client.hostname)
        .addRequestIps(req_);
    addTrace(
        MetaEventTrace{
            .eventType = Event::Type::Mknod,
            .inodeId = inode.id,
            .parentId = entry.parent,
            .entryName = entry.name,
            .userId = req_.user.uid,
            .client = req_.client,
            .inodeType = InodeType::Special,
        },
        req_);

    co_return MknodRsp(std::move(inode));
  }

 private:
  const MknodReq &req_;
};

MetaStore::OpPtr<MknodRsp> MetaStore::mknod(const MknodReq &req) { return std::make_unique<MknodOp>(*this, req); }

}  // namespace hf3fs::meta::server
