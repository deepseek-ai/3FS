#include <algorithm>
#include <cmath>
#include <compare>
#include <folly/ScopeGuard.h>
#include <folly/lang/Ordering.h>
#include <folly/logging/xlog.h>
#include <limits>
#include <linux/fs.h>
#include <memory>
#include <optional>
#include <sys/stat.h>
#include <type_traits>

#include "common/kv/ITransaction.h"
#include "common/utils/Coroutine.h"
#include "common/utils/Result.h"
#include "common/utils/UtcTime.h"
#include "fbs/meta/Schema.h"
#include "fbs/meta/Service.h"
#include "meta/base/Config.h"
#include "meta/service/MetaOperator.h"
#include "meta/store/ClientTime.h"
#include "meta/store/Inode.h"
#include "meta/store/Utils.h"

namespace hf3fs::meta::server {

class SetAttr {
 public:
  static Result<Void> check(const Inode &inode, const SetAttrReq &req, const Config &config, bool protectedDirectory) {
    RETURN_ON_ERROR(req.valid());
    if (inode.isFile()) RETURN_ON_ERROR(inode.asFile().valid());
    RETURN_ON_ERROR(req.checkInodeFeatures(inode));

    if (protectedDirectory && ((req.uid && *req.uid != Uid(0)) || (req.gid && *req.gid != Gid(0)) ||
                               (req.iflags && !(*req.iflags & FS_IMMUTABLE_FL)))) {
      return makeError(MetaCode::kNoPermission, "GC system directories must remain root-owned and immutable");
    }

    // permission check for setPermission
    if (inode.id.isTreeRoot() && (req.perm || req.uid || req.gid)) {
      XLOGF(WARN, "Don't allow change permission of tree root {}, request {}!", inode.id, req);
      return makeError(MetaCode::kNoPermission, fmt::format("Don't allow change permission of {}", inode.id));
    }
    if (req.iflags.has_value() && *req.iflags != inode.acl.iflags) {
      auto setChainAllocation = !(inode.acl.iflags & FS_CHAIN_ALLOCATION_FL) && (*req.iflags & FS_CHAIN_ALLOCATION_FL);
      if (setChainAllocation && !config.iflags_chain_allocation()) {
        return makeError(MetaCode::kNoPermission, "FS_CHAIN_ALLOCATION_FL disabled");
      }
      auto changed = *req.iflags ^ inode.acl.iflags;
      auto ownerChangeable = config.allow_owner_change_immutable() ? (uint32_t)(FS_HUGE_FILE_FL | FS_IMMUTABLE_FL)
                                                                   : (uint32_t)(FS_HUGE_FILE_FL);
      auto permCheck = req.user.isRoot() || (req.user.uid == inode.acl.uid && changed == (changed & ownerChangeable));
      if (!permCheck) {
        // NOTE: only allow root user set inode flags, file owner can use chattr +/- i, or set FS_HUGE_FILE_FL
        return makeError(MetaCode::kNoPermission, "only root can set iflags");
      }
      XLOGF_IF(CRITICAL, (changed & FS_IMMUTABLE_FL), "Request {} change immutable flag", req);
    }
    if (req.perm.has_value() && *req.perm != inode.acl.perm && !req.user.isRoot() && req.user.uid != inode.acl.uid) {
      // man 2 chmod: The effective UID of the calling process must match the owner of the file, or the process must be
      // privileged (Linux: it must have the CAP_FOWNER capability).
      return makeError(MetaCode::kNoPermission, "no perm to set perm");
    }
    const bool transfer = chownTransfer(inode, req);
    if (transfer) {
      if (!req.transferTarget) {
        return makeError(MetaCode::kNoPermission,
                         "chown-transfer only to a registered user without root, admin or chown-transfer");
      }
      // The new owner must not gain privileges from the transferring user: no set-ID bits, see permAfterSetPermission.
      if (req.perm && (*req.perm & (S_ISUID | S_ISGID))) {
        return makeError(MetaCode::kNoPermission, "chown-transfer can't set set-ID bits");
      }
    }
    if (req.uid.has_value() && *req.uid != inode.acl.uid && !req.user.isRoot() && !transfer) {
      // Only a privileged process (Linux: one with the CAP_CHOWN capability) may change the owner of a file.
      return makeError(MetaCode::kNoPermission, "no perm to set uid");
    }
    if (req.gid.has_value() && *req.gid != inode.acl.gid && !req.user.isRoot() &&
        (req.user.uid != inode.acl.uid ||
         !(req.user.inGroup(*req.gid) || (transfer && req.transferTarget->inGroup(*req.gid))))) {
      // The owner of a file may change the group of the file to any group of which that owner is a member.  A
      // privileged process (Linux: with CAP_CHOWN) may change the group arbitrarily. A transfer may also choose a
      // group of the new owner.
      return makeError(MetaCode::kNoPermission, "no perm to set gid");
    }

    // permission check for utimes
    // To set both file timestamps to the current time (i.e., times is NULL, or both tv_nsec fields specify UTIME_NOW),
    // either:
    //   1. the caller must have write access to the file;
    //   2. the caller's effective user ID must match the owner of the file; or
    //   3. the caller must have appropriate privileges.
    // NOTE: SETATTR_TIME_NOW (-1us) stands for UTIME_NOW
    auto cond1 = inode.acl.checkPermission(req.user, AccessType::WRITE).hasValue();
    auto cond2 = req.user.uid == inode.acl.uid;
    auto cond3 = req.user.isRoot();
    if (req.atime || req.mtime) {
      if ((req.atime && req.atime != SETATTR_TIME_NOW) || (req.mtime && req.mtime != SETATTR_TIME_NOW)) {
        // To make any change other than setting both timestamps to the current time (i.e., times is not NULL, and
        // neither tv_nsec field is UTIME_NOW and neither tv_nsec field is UTIME_OMIT), either condition 2 or 3 above
        // must apply.
        if (!cond2 && !cond3) {
          return makeError(MetaCode::kNoPermission);
        }
      } else {
        if (!cond1 && !cond2 && !cond3) {
          return makeError(MetaCode::kNoPermission);
        }
      }
    }

    // permission check for setLayout
    if (req.layout) {
      if (!inode.isDirectory()) {
        return makeError(MetaCode::kNotDirectory, "setLayout but not directory");
      }
      if (inode.asDirectory().isBlobDir()) {
        // blob chunk ids are addressed through the layout fixed at mkdir, changing it would break addressing
        return makeError(StatusCode::kNotSupported, "blob dir layout is immutable");
      }
      RETURN_ON_ERROR(inode.acl.checkPermission(req.user, AccessType::WRITE));
    }

    if (req.physicalSize) {
      if (!inode.isFile()) {
        return makeError(MetaCode::kNotFile, "setPhysicalSize but not file");
      }
      RETURN_ON_ERROR(inode.acl.checkPermission(req.user, AccessType::WRITE));
    }

    if (!inode.isFile() && req.dynStripe) {
      return makeError(MetaCode::kNotFile, "extend dynStripe but not file");
    }

    return Void{};
  }

  static bool apply(Inode &inode,
                    const SetAttrReq &req,
                    Duration resolution,
                    uint32_t stripeGrowth,
                    Duration maxAhead,
                    bool userGroupsTrusted) {
    // now we can do update.
    bool dirty = false;
    auto now = nowTime(inode, req, UtcClock::now(), resolution, maxAhead);

    // setPermission, judged against the owner before the change
    const bool transfer = chownTransfer(inode, req);
    dirty |= update(inode.acl.iflags, req.iflags);
    dirty |= update(inode.acl.perm, permAfterSetPermission(inode, req, userGroupsTrusted));
    dirty |= update(inode.acl.uid, req.uid);
    dirty |= update(inode.acl.gid, req.gid);
    if (transfer && !inode.originalOwner) {
      inode.originalOwner = req.user.uid;
      dirty = true;
    }
    // setLayout
    if (req.layout.has_value()) {
      dirty |= update(inode.asDirectory().layout, req.layout);
    }
    // utimes
    dirty |= setTime(inode.atime, req.atime, now, resolution);
    dirty |= setTime(inode.mtime, req.mtime, now, resolution);
    // utimens is an event even for unchanged values: it may absorb pending writes. Permission
    // checks already cover every supplied time; unchanged chmod/chown retain their existing policy.
    auto ctimeEvent = dirty || req.atime.has_value() || req.mtime.has_value();

    // extend
    if (req.dynStripe && inode.asFile().dynStripe && inode.asFile().dynStripe < req.dynStripe) {
      XLOGF_IF(FATAL, !inode.isFile(), "inode {} is not file", inode);

      const auto &layout = inode.asFile().layout;
      auto dynStripe = inode.asFile().dynStripe;
      if (layout.progressiveStripe()) {
        // Share the validated growth rule instead of duplicating a loop which
        // could fail to terminate for corrupt persisted G=0/1.
        dynStripe = layout.roundStripe(req.dynStripe);
      } else {
        const auto growth = std::max(2u, stripeGrowth);
        while (dynStripe < std::min(req.dynStripe, layout.stripeSize)) {
          dynStripe = std::min<uint64_t>(uint64_t(dynStripe) * growth, layout.stripeSize);
        }
      }
      dirty |= update(inode.asFile().dynStripe, dynStripe);
    }

    // setRealLength
    if (req.physicalSize && inode.isFile()) {
      ctimeEvent |= inode.asFile().physicalSize != req.physicalSize.value();
      inode.asFile().physicalSize = req.physicalSize.value();
      dirty = true;
    }

    if (ctimeEvent) {
      advanceAuto(inode.ctime, now);
      dirty = true;
    }
    return dirty;
  }

  // A user with the chown-transfer capability (flat::UserCapabilities) transferring an inode of any type it owns to
  // another user: the one chown a non-root caller may do. The target must be in `req.transferTarget`, validated by
  // MetaOperator::setAttr. The transferred inode drops its set-ID bits and records the transferring user in
  // `originalOwner`; that user loses ownership, so it can't repeat or undo the transfer.
  static bool chownTransfer(const Inode &inode, const SetAttrReq &req) {
    return req.uid && *req.uid != inode.acl.uid && !req.user.isRoot() &&
           req.user.capabilities.has(flat::UserCapabilities::kChownTransfer) && req.user.uid == inode.acl.uid;
  }

  // S_ISGID with S_IXGRP grants the group on execution; without S_IXGRP it marks mandatory locking and grants nothing.
  static bool execSetGid(Permission perm) { return (perm & (S_ISGID | S_IXGRP)) == (S_ISGID | S_IXGRP); }

  // Drop the set-ID bits that grant privileges on execution: S_ISUID and an executable S_ISGID. The sticky bit stays.
  static Permission dropPrivileges(Permission perm) {
    return Permission(perm & ~(S_ISUID | (execSetGid(perm) ? S_ISGID : 0)));
  }

  // A data change (writable open, truncate) of a regular file by a non-root user, the owner included, drops the
  // privileges like Linux file_remove_privs without CAP_FSETID, a mode change and so a ctime event. Writes bypass
  // meta, so the writable open stands for them. Returns whether the inode changed.
  static bool killPrivileges(Inode &inode, const flat::UserInfo &user, UtcTime now) {
    if (!inode.isFile() || user.isRoot() || !update(inode.acl.perm, dropPrivileges(inode.acl.perm))) return false;
    advanceAuto(inode.ctime, now);
    return true;
  }

  // Group-based stripping needs the caller's groups, trusted only from the user store (Config::userGroupsTrusted).
  // Otherwise the mode is kept, leaving the decision to the kernel for FUSE requests.
  static bool outsideGroup(const flat::UserInfo &user, Gid gid, bool userGroupsTrusted) {
    return userGroupsTrusted && !user.isRoot() && !user.inGroup(gid);
  }

  // A file inheriting the group of a set-group-ID directory keeps S_ISGID with S_IXGRP only if its creator is root or
  // a member of that group, like Linux mode_strip_sgid. Directories always inherit S_ISGID (see Mkdirs).
  static Permission inheritedGroupPerm(Permission perm, Gid gid, const flat::UserInfo &user, bool userGroupsTrusted) {
    if (!execSetGid(perm) || !outsideGroup(user, gid, userGroupsTrusted)) return perm;
    return Permission(perm & ~S_ISGID);
  }

  // The mode after a setPermission request, following Linux chown/chmod:
  // - chown/chgrp of a regular file by root or the owner drops the privileges, even with unchanged IDs (Linux treats
  //   root like other users here); a mode in the same request replaces the current one, like chown then chmod.
  //   check() also lets other users pass unchanged IDs, which stay without effect.
  // - chmod by a non-root owner outside the resulting group drops S_ISGID. check() lets a non-owner pass only an
  //   unchanged mode, which is kept.
  static std::optional<Permission> permAfterSetPermission(const Inode &inode,
                                                          const SetAttrReq &req,
                                                          bool userGroupsTrusted) {
    const bool owner = req.user.uid == inode.acl.uid;
    if (chownTransfer(inode, req)) {
      // Whatever the inode type, a transferred inode carries no set-ID bit; check() rejects them in `req.perm`.
      return Permission(req.perm.value_or(inode.acl.perm) & ~(S_ISUID | S_ISGID));
    }
    if (req.perm) {
      if (owner && outsideGroup(req.user, req.gid.value_or(inode.acl.gid), userGroupsTrusted)) {
        return Permission(*req.perm & ~S_ISGID);
      }
      return req.perm;
    }
    if ((req.uid || req.gid) && inode.isFile() && (owner || req.user.isRoot())) return dropPrivileges(inode.acl.perm);
    return std::nullopt;
  }

  // One operation sample for NOW fields and ctime, independent of explicit atime/mtime values.
  // Keep the existing client-clock eligibility policy; fallback samples already have meta granularity.
  static UtcTime nowTime(const Inode &inode,
                         const SetAttrReq &req,
                         UtcTime now,
                         Duration resolution,
                         Duration maxAhead) {
    auto ownerOrRoot = req.user.isRoot() || req.user.uid == inode.acl.uid;
    return req.clientTime && inode.isFile() && ownerOrRoot
               ? checkedClientTime(*req.clientTime, now, maxAhead, "utimes", resolution)
               : now.castGranularity(resolution);
  }

  // Explicit times are floored to resolution, the client clock sample is kept at 1us.
  static bool setTime(UtcTime &v, std::optional<UtcTime> nv, UtcTime timeNow, Duration resolution) {
    if (!nv) {
      return false;
    }
    auto t = *nv == SETATTR_TIME_NOW ? timeNow : nv->castGranularity(resolution);
    if (t == v) {
      return false;
    }
    v = t;
    return true;
  }

  // Advance one timestamp by at least 1us, saturating at the representable maximum. Data writes
  // use this independently for mtime/ctime, except for the selective future-mtime recovery path.
  static void advanceAuto(UtcTime &v, UtcTime sample) {
    auto us = v.toMicroseconds();
    auto next = us == std::numeric_limits<int64_t>::max() ? us : us + 1;
    v = std::max(sample, UtcTime::fromMicroseconds(next));
  }

  // Parent directory mtime/ctime after an entry change, at most once per granularity (0: never). Both
  // take the meta clock sample and the throttle looks at the older one, so neither an explicit future
  // mtime nor any client clock can stop the updates. Unlike POSIX, which sets mtime to now, an explicit
  // future mtime is kept: entry changes advance it, never lower it. Returns whether the parent changed.
  static bool touchParent(Inode &parent, UtcTime now, Duration granularity) {
    auto gran = granularity.asUs().count();
    auto oldest = std::min(parent.mtime, parent.ctime).toMicroseconds();
    if (gran <= 0 || oldest > now.toMicroseconds() - gran) {
      return false;
    }
    advanceAuto(parent.mtime, now);
    advanceAuto(parent.ctime, now);
    return true;
  }

  static CoTryTask<void> touchParent(IReadWriteTransaction &txn, Inode &parent, UtcTime now, Duration granularity) {
    if (touchParent(parent, now, granularity)) {
      CO_RETURN_ON_ERROR(co_await parent.addIntoReadConflict(txn));
      CO_RETURN_ON_ERROR(co_await parent.store(txn));
    }
    co_return Void{};
  }

  // The read sample of a sync/close, kept at 1us. atime is best-effort: a plain max, no ctime event.
  static bool updateAtime(UtcTime &v, std::optional<UtcTime> sample) {
    if (!sample || *sample <= v) {
      return false;
    }
    v = *sample;
    return true;
  }

  template <typename T>
  static bool update(T &v, std::optional<T> nv) {
    static_assert(!std::is_same_v<T, UtcTime>);
    if (nv.has_value() && nv != v) {
      v = *nv;
      return true;
    } else {
      return false;
    }
  }

  template <typename T>
  static bool update(T &v, T nv) {
    if (nv != v) {
      v = nv;
      return true;
    } else {
      return false;
    }
  }

  static void addEvent(auto &op, const SetAttrReq &req, const Inode &inode) {
    if (req.uid || req.gid || req.perm || req.iflags) {
      auto &event = op.addEvent(Event::Type::SetPermission)
                        .addField("inode", inode.id.toHexString())
                        .addField("user", req.user.uid)
                        .addField("host", req.client.hostname)
                        .addRequestIps(req)
                        .addField("perm", serde::toJsonString(inode.acl));
      if (inode.originalOwner) event.addField("originalOwner", inode.originalOwner->toUnderType());
      op.addTrace(MetaEventTrace{.eventType = Event::Type::SetPermission,
                                 .inodeId = inode.id,
                                 .userId = req.user.uid,
                                 .client = req.client,
                                 .extraInfo = serde::toJsonString(inode.acl)},
                  req);
    }
  }
};

}  // namespace hf3fs::meta::server