#include "fuse/FuseNotify.h"

#include <cerrno>
#include <folly/Function.h>
#include <optional>

#include "common/monitor/MetricTags.h"
#include "common/monitor/Recorder.h"
#include "fuse/AsyncFuse.h"

namespace hf3fs::fuse {
namespace {
FuseClients &d = AsyncFuse::getFuseClientsInstance();

// One kernel notification call, from the notifier threads or inline from a
// handler. The kernel takes the parent directory lock for entry notifications,
// so fuse.notify.current staying above zero means a call is blocked in the kernel.
// Not a template: one recorder per process, a second registration is fatal.
void timedNotify(std::string_view kind, folly::FunctionRef<int(fuse_session *)> notify) {
  static monitor::OperationRecorder recorder("fuse.notify");
  auto guard = recorder.record(monitor::TagSet{{monitor::TagKey::kInstance, std::string(kind)}});
  std::optional<int> ret;
  d.notifier.notify([&](fuse_session *session) { ret = notify(session); });
  if (!ret) {
    guard.dismiss();  // no session: nothing was sent to the kernel
    return;
  }
  // ENOENT: the kernel no longer caches the entry or inode, nothing to drop
  guard.report(*ret == 0 || *ret == -ENOENT);
}
}  // namespace

meta::InodeId real_ino(fuse_ino_t ino) {
  if (ino == FUSE_ROOT_ID) {
    return meta::InodeId::root();
  }
  if (ino == FUSE_ROOT_ID + 1) {
    return meta::InodeId::gcRoot();
  }
  return meta::InodeId(ino);
}

fuse_ino_t linux_ino(meta::InodeId ino) {
  if (ino == meta::InodeId::root()) {
    return FUSE_ROOT_ID;
  }
  if (ino == meta::InodeId::gcRoot()) {
    return FUSE_ROOT_ID + 1;
  }
  return ino.u64();
}

void notify_inval_inode(meta::InodeId inodeId) {
  timedNotify("inval_inode", [&](fuse_session *session) {
    return fuse_lowlevel_notify_inval_inode(session, linux_ino(inodeId), -1, 0);
  });
}

void notify_inval_entry(meta::InodeId parent, std::string name) {
  // Expire only marks the dentry for re-lookup on next access instead of recursively
  // invalidating the whole subtree, which avoids holding the directory inode lock for
  // a long time. Whether the kernel supports expire (FUSE_EXPIRE_ONLY, protocol 7.38+)
  // is probed once at mount time in handleInit() and cached in d.supportExpireEntry;
  // d.config->notify_entry_expire() is a hot-updatable rollback switch (set to false to
  // force the old invalidate interface at runtime).
  if (d.supportExpireEntry.load() && d.config->notify_entry_expire()) {
    timedNotify("expire_entry", [&](fuse_session *session) {
      return fuse_lowlevel_notify_expire_entry(session, linux_ino(parent), name.c_str(), name.size());
    });
  } else {
    timedNotify("inval_entry", [&](fuse_session *session) {
      return fuse_lowlevel_notify_inval_entry(session, linux_ino(parent), name.c_str(), name.size());
    });
  }
}

}  // namespace hf3fs::fuse
