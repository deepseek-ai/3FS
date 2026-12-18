#include "fuse/virt/RmRfNode.h"

#include <algorithm>
#include <folly/String.h>
#include <folly/logging/xlog.h>
#include <fstream>
#include <set>
#include <sstream>

#include "common/utils/OptionalUtils.h"
#include "common/utils/Path.h"
#include "common/utils/StatusCode.h"
#include "fmt/format.h"
#include "fuse/AsyncFuse.h"
#include "fuse/FuseNotify.h"
#include "fuse/ProcInfo.h"
#include "fuse/RemovalMetrics.h"

namespace hf3fs::fuse {
namespace {
FuseClients &d = AsyncFuse::getFuseClientsInstance();

#ifndef FUSE_READ_ONLY
bool check_rmrf(pid_t pid) {
  // if user is trying to recursive remove with ln -s,
  // ensure that there are no extra spaces in the path entered by the user.
  std::ifstream f("/proc/" + std::to_string(pid) + "/cmdline");
  std::stringstream buffer;
  buffer << f.rdbuf();
  auto cmdline = buffer.str();
  auto args = std::vector<std::string>();
  folly::split('\0', cmdline, args);
  auto bin = args[0];
  auto ln = std::set<std::string>{"ln", "/usr/bin/ln", "/bin/ln"};

  if (ln.contains(bin)) {
    bool doubleDash = false;
    bool skip = false;
    for (size_t pos = 1; pos < args.size(); pos++) {
      auto arg = args[pos];
      if (arg.empty() || std::all_of(arg.begin(), arg.end(), [](auto c) { return c == ' '; })) {
        continue;
      }

      if (arg.starts_with("-") && !doubleDash) {
        if (arg == "--") {
          doubleDash = true;
          skip = false;
        } else {
          skip = true;
        }
        continue;
      }

      if (skip) {
        skip = false;
        continue;
      }

      auto path = Path(arg).lexically_normal();
      if (!path.is_absolute()) {
        XLOGF(CRITICAL,
              "Recursive remove with invalid args, cmdline = '{}', path '{}' is not absolute",
              fmt::join(args.begin(), args.end(), " "),
              path);
        return false;
      }

      static const auto mountPoint = d.fuseMountpoint.lexically_normal();
      static const auto remountPref =
          d.fuseRemountPref ? std::make_optional(d.fuseRemountPref->lexically_normal()) : std::nullopt;
      auto [mpm, pm] = std::mismatch(mountPoint.begin(), mountPoint.end(), path.begin(), path.end());
      auto is3fs = mpm == mountPoint.end();
      if (!is3fs && remountPref) {
        auto [mpm2, pm2] = std::mismatch(remountPref->begin(), remountPref->end(), path.begin(), path.end());
        if (mpm2 == remountPref->end()) {
          pm = pm2;
          is3fs = true;
        }
      }
      if (!is3fs) {
        XLOGF(CRITICAL,
              "Recursive remove with invalid args, cmdline = '{}', path '{}' not on this 3fs, mount {}, remount {}",
              fmt::join(args.begin(), args.end(), " "),
              path,
              mountPoint,
              OptionalFmt(remountPref));
        return false;
      }
    }
  }
  return true;
}
#endif
}  // namespace

#ifndef FUSE_READ_ONLY
CoTask<Result<NameInode>> extractServerDirPath(const char *link, const meta::UserInfo &userInfo) {
  static const auto mountPoint = d.fuseMountpoint.lexically_normal();
  static const auto remountPref =
      d.fuseRemountPref ? std::make_optional(d.fuseRemountPref->lexically_normal()) : std::nullopt;

  auto p = Path(link).lexically_normal();
  if (p.is_relative()) {
    // can only link to absolute paths starting with our own mount point
    co_return makeError(StatusCode::kInvalidArg, "link is not absolute");
  }

  auto [mpm, pm] = std::mismatch(mountPoint.begin(), mountPoint.end(), p.begin(), p.end());
  auto is3fs = mpm == mountPoint.end();
  if (!is3fs && remountPref) {
    auto [mpm2, pm2] = std::mismatch(remountPref->begin(), remountPref->end(), p.begin(), p.end());
    if (mpm2 == remountPref->end()) {
      pm = pm2;
      is3fs = true;
    }
  }

  if (!is3fs) {
    co_return makeError(StatusCode::kInvalidArg,
                        fmt::format("link '{}' is not on this mount of 3fs, mount point '{}' remount prefix '{}'",
                                    link,
                                    mountPoint,
                                    remountPref.value_or("")));
  }

  // auto svrp = Path(pm, p.end());
  auto svrp = Path("/");
  for (auto it = pm; it != p.end(); ++it) {
    svrp /= *it;
  }

  auto fn = svrp.filename();
  auto svrd = svrp.parent_path();
  if (svrp.filename_is_dot()) {
    fn = svrd.filename();
    svrd = svrd.parent_path();
  }

  auto res = co_await d.metaClient->stat(userInfo, meta::InodeId::root(), svrd, false);
  CO_RETURN_ON_ERROR(res);

  co_return NameInode{fn.native(), *res};
}
#endif

CoTryTask<VirtAttrs> RmRfNode::symlink(meta::InodeId,
                                       const std::string &link,
                                       const std::string &name,
                                       const meta::UserInfo &userInfo,
                                       const VirtCaller &caller) {
  (void)name;
  auto tgid = caller.tgid;
#ifdef FUSE_READ_ONLY
  (void)link;
  (void)userInfo;
  (void)tgid;
  co_return makeError(StatusCode::kReadOnlyMode, "read-only fuse build");
#else
  if (d.userConfig.readonly(userInfo)) {
    co_return makeError(StatusCode::kReadOnlyMode, "fuse mounted read-only");
  }

  if (d.config->check_rmrf() && !check_rmrf(tgid)) {
    co_return makeError(StatusCode::kInvalidArg, "invalid rm-rf command line");
  }
  XLOGF(INFO, "Try to recursive remove {}, uid {}, cmdline {}", link, userInfo.uid, proc_cmdline(tgid));
  // the handler replies as soon as this returns, so the metric ends in this
  // function, after the invalidation below, not in a notifier task
  auto guard = recordRemoval("rmrf_symlink", userInfo.uid.toUnderType());

  auto res = co_await extractServerDirPath(link.c_str(), userInfo);
  if (res.hasError()) guard.reportWithCode(res.error().code());
  CO_RETURN_ON_ERROR(res);
  if (res->inode.id == meta::InodeId::root()) {
    // The reply below waits for the parent's dentry invalidation, which takes the
    // parent's i_rwsem while the kernel still holds rm-rf's. The mount root is an
    // ancestor of rm-rf, so a rename from the root into rm-rf takes the two locks
    // in the opposite order.
    XLOGF(WARN, "Reject rm-rf symlink of top-level entry {}, uid {}", res->name, userInfo.uid);
    guard.reportWithCode(MetaCode::kNoPermission);
    co_return makeError(MetaCode::kNoPermission,
                        "rm-rf symlink cannot remove a direct child of the mount root; "
                        "rename it into 3fs-virt/rm-rf or use HF3FS_IOC_REMOVE");
  }
  auto res2 = co_await d.metaClient->remove(userInfo, res->inode.id, res->name, true);
  if (res2.hasError()) guard.reportWithCode(res2.error().code());
  CO_RETURN_ON_ERROR(res2);

  // invalidate the removed dentry before the handler replies;
  // at most 1 thread may wait on lock
  notify_inval_entry(res->inode.id, res->name);
  guard.succ();

  auto attrs = makeVirtSymlink(meta::InodeId::rmRfTemporary(res->inode.id), link, 0777);
  {
    // record the one-shot before the entry reply hands the kernel its
    // reference; the matching forget settles it
    auto locked = oneShots_.wlock();
    auto &slot = (*locked)[attrs.id];
    slot.attrs = attrs;
    ++slot.nlookup;
  }
  co_return attrs;
#endif
}

CoTryTask<VirtAttrs> RmRfNode::getattr(meta::InodeId ino, const meta::UserInfo &ui) {
  if (ino == meta::InodeId::rmRf()) {  // the dir this node is exposed as
    co_return makeVirtDir(ino, 0777);
  }
  {
    auto locked = oneShots_.rlock();
    auto it = locked->find(ino);
    if (it != locked->end()) {
      co_return it->second.attrs;
    }
  }
  co_return co_await VirtNode::getattr(ino, ui);  // not a recorded one-shot: kNotFound
}

CoTask<void> RmRfNode::forget(meta::InodeId ino, uint64_t n) {
  auto locked = oneShots_.wlock();
  auto it = locked->find(ino);
  // clamp instead of underflowing: forgets of the unrecorded mv: reply
  // symlink can land on a recorded rm-rf id (both derive their id from the
  // same parent dir)
  if (it != locked->end() && (it->second.nlookup -= std::min(it->second.nlookup, n)) == 0) {
    locked->erase(it);
  }
  co_return;
}

CoTryTask<void> RmRfNode::renameInto(meta::InodeId srcParent,
                                     const std::string &srcName,
                                     const std::string &,
                                     const meta::UserInfo &userInfo) {
#ifdef FUSE_READ_ONLY
  // unreachable: rename isn't registered in read-only builds; kept for symmetry
  (void)srcParent;
  (void)srcName;
  (void)userInfo;
  co_return makeError(StatusCode::kReadOnlyMode, "read-only fuse build");
#else
  auto guard = recordRemoval("rmrf_rename", userInfo.uid.toUnderType());
  auto res = co_await d.metaClient->remove(userInfo, srcParent, srcName, true);
  guard.reportWithCode(res.hasError() ? res.error().code() : StatusCode::kOK);
  CO_RETURN_ON_ERROR(res);
  co_return Void{};
#endif
}

}  // namespace hf3fs::fuse
