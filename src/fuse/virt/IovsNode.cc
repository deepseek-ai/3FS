#include "fuse/virt/IovsNode.h"

#include <fcntl.h>
#include <folly/logging/xlog.h>
#include <unistd.h>

#include "common/monitor/Recorder.h"
#include "common/utils/Path.h"
#include "common/utils/StatusCode.h"
#include "fuse/AsyncFuse.h"
#include "fuse/IovFdRegister.h"
#include "fuse/ProcInfo.h"
#include "lib/api/fuse.h"

namespace hf3fs::fuse {
namespace {
FuseClients &d = AsyncFuse::getFuseClientsInstance();

struct PollHandle : VirtFileHandle {
  explicit PollHandle(meta::Uid uid)
      : uid(uid) {}
  ~PollHandle() override {
    if (ring) ring->poll.detach();
  }
  meta::Uid uid;
  std::mutex mutex;
  std::shared_ptr<IoRing> ring;
};

VirtAttrs pollAttrs() {
  VirtAttrs attrs;
  attrs.id = meta::InodeId::iorPoll();
  attrs.mode = S_IFREG | 0444;
  return attrs;
}

// read at every lookup and readlink: the switch is startup-only
VirtAttrs featuresAttrs() {
  return makeVirtSymlink(meta::InodeId::iovFeatures(),
                         d.config->iov_fd_register() ? std::string(kIovFdRegFeature) : std::string("none"),
                         0444);
}

// registrations by protocol: instance "fd", "path", or "fd_rejected" (the
// library then retries with a /dev/shm path)
void countRegistration(std::string_view how) {
  static monitor::CountRecorder registrations("fuse.iov.register",
                                              monitor::TagSet{{monitor::TagKey::kMountName, d.iovs.mountName}});
  registrations.addSample(1, monitor::TagSet{{monitor::TagKey::kInstance, std::string(how)}});
}

// what an fd registration hands over: the memory, and an io ring's doorbell
struct FdRegistration {
  folly::File mem;
  folly::File doorbell;
  std::pair<dev_t, ino_t> doorbellPipe{};
};

Result<FdRegistration> openFdRegistration(const IovFdTarget &target, const VirtCaller &caller) {
  if (!d.config->iov_fd_register()) {
    return makeError(StatusCode::kNotSupported, "fd registration is disabled");
  }
  FdRegistration reg;
  auto mem = openCallerFd(caller.tgid, caller.tid, target.memFd, O_RDWR);
  RETURN_ON_ERROR(mem);
  RETURN_ON_ERROR(checkIovMemory(mem->fd(), caller.uid));
  reg.mem = std::move(*mem);
  if (target.doorbellFd >= 0) {
    auto doorbell = openCallerFd(caller.tgid, caller.tid, target.doorbellFd, O_RDONLY | O_NONBLOCK);
    RETURN_ON_ERROR(doorbell);
    auto pipe = checkIovDoorbell(doorbell->fd(), caller.uid);
    RETURN_ON_ERROR(pipe);
    reg.doorbell = std::move(*doorbell);
    reg.doorbellPipe = *pipe;
  }
  return reg;
}

folly::Unexpected<Status> rejectFdRegistration(const std::string &name, const VirtCaller &caller, Status error) {
  XLOGF(WARN,
        "fd registration of iov {} by pid {} uid {} rejected: {}",
        name,
        caller.tgid,
        caller.uid,
        error.describe());
  countRegistration("fd_rejected");
  return makeError(std::move(error));
}
}  // namespace

CoTryTask<VirtAttrs> IovsNode::lookup(meta::InodeId, const std::string &name, const meta::UserInfo &ui) {
  if (name == "poll-ior") co_return pollAttrs();
  if (name == kIovFeaturesName) co_return featuresAttrs();
  for (int alias = 0; alias < meta::InodeId::kIovSemCount; ++alias) {
    if (d.iors.semName(alias) == name) {
      co_return d.iors.lookupSem(alias);
    }
  }
  co_return d.iovs.lookupIov(name.c_str(), ui);
}

CoTryTask<VirtAttrs> IovsNode::getattr(meta::InodeId ino, const meta::UserInfo &ui) {
  if (ino == meta::InodeId::iorPoll()) co_return pollAttrs();
  if (ino == meta::InodeId::iovFeatures()) co_return featuresAttrs();
  if (ino == meta::InodeId::iovDir()) {  // the dir this node is exposed as
    co_return makeVirtDir(ino, 0777);
  }
  if (auto dyn = dynEntry(ino, ui)) {
    co_return std::move(*dyn);
  }
  co_return co_await VirtNode::getattr(ino, ui);  // not a live entry: kNotFound
}

CoTryTask<VirtEntries> IovsNode::list(meta::InodeId, const meta::UserInfo &ui) {
  auto entries = d.iovs.listIovs(ui);
  entries->push_back(VirtEntry{"poll-ior", pollAttrs()});
  entries->push_back(VirtEntry{std::string(kIovFeaturesName), featuresAttrs()});
  co_return entries;
}

CoTryTask<VirtAttrs> IovsNode::symlink(meta::InodeId,
                                       const std::string &link,
                                       const std::string &name,
                                       const meta::UserInfo &userInfo,
                                       const VirtCaller &caller) {
  // "fd:<n>[,<doorbell>]" registers by fd, anything else is a path to open
  auto fdTarget = parseIovFdTarget(link);
  if (fdTarget) {
    CO_RETURN_ON_ERROR(*fdTarget);
  }
  FdRegistration fdReg;
  if (fdTarget) {
    auto opened = openFdRegistration(**fdTarget, caller);
    if (!opened) {
      co_return rejectFdRegistration(name, caller, std::move(opened.error()));
    }
    fdReg = std::move(*opened);
  }

  auto res = d.iovs.addIov(name.c_str(),
                           Path(link),
                           fdTarget ? fdReg.mem.fd() : -1,
                           caller.tgid,
                           proc_starttime(caller.tgid),
                           userInfo,
                           &d.client->tpg().bgThreadPool().randomPick(),
                           *d.storageClient);
  fdReg.mem.close();  // the mapping keeps the memory
  CO_RETURN_ON_ERROR(res);

  auto &[attrs, ior] = *res;
  // rings registered by fd must name a doorbell, and only they may
  if (fdTarget && (bool)ior != (bool)fdReg.doorbell) {
    d.iovs.rmIov(name.c_str(), userInfo);
    co_return makeError(StatusCode::kInvalidArg,
                        ior ? "an io ring registered by fd needs a doorbell" : "only io rings take a doorbell");
  }
  if (ior) {
    std::shared_ptr<void> doorbell;
    bool sharedDoorbell = false;
    if (fdTarget) {
      auto attached = d.doorbells.attach(std::move(fdReg.doorbell),
                                         fdReg.doorbellPipe.first,
                                         fdReg.doorbellPipe.second,
                                         sharedDoorbell);
      if (!attached) {
        d.iovs.rmIov(name.c_str(), userInfo);
        co_return rejectFdRegistration(name, caller, std::move(attached.error()));
      }
      doorbell = std::move(*attached);
    }
    auto res2 = d.iors.addIoRing(d.fuseRemountPref.value_or(d.fuseMountpoint),
                                 res->second,
                                 name,
                                 userInfo,
                                 ior->forRead,
                                 ior->bufStart,
                                 ior->size,
                                 ior->ioDepth,
                                 *ior->iora,
                                 std::move(doorbell));
    if (!res2) {
      d.iovs.rmIov(name.c_str(), userInfo);
      CO_RETURN_ERROR(res2);
    }
    // record the ior index for later removal
    res->second->iorIndex = *res2;
    // one line per ring: tells which protocol each usrbio process uses
    XLOGF(INFO,
          "io ring {} registered by pid {} uid {} through {}",
          name,
          caller.tgid,
          caller.uid,
          fdTarget ? fmt::format("fd, {} doorbell", sharedDoorbell ? "shared" : "new")
                   : fmt::format("shm path {}", link));
  } else {
    XLOGF(DBG, "iov {} registered by pid {} uid {} through {}", name, caller.tgid, caller.uid, link);
  }
  countRegistration(fdTarget ? "fd" : "path");
  co_return attrs;
}

CoTryTask<void> IovsNode::unlink(meta::InodeId, const std::string &name, const meta::UserInfo &userInfo) {
  for (int alias = 0; alias < meta::InodeId::kIovSemCount; ++alias) {
    if (d.iors.semName(alias) == name) {
      co_return makeError(MetaCode::kNoPermission, "cannot unlink a submit-ios semaphore");
    }
  }

  auto res = d.iovs.rmIov(name.c_str(), userInfo);
  CO_RETURN_ON_ERROR(res);
  if (*res && (*res)->isIoRing) {
    d.iors.rmIoRing((*res)->iorIndex);
  }
  co_return Void{};
}

CoTryTask<std::unique_ptr<VirtFileHandle>> IovsNode::open(meta::InodeId ino, int flags, const meta::UserInfo &ui) {
  if (ino != meta::InodeId::iorPoll() || (flags & O_ACCMODE) != O_RDONLY || (flags & (O_CREAT | O_TRUNC | O_APPEND))) {
    co_return makeError(MetaCode::kNoPermission, "poll-ior is read-only");
  }
  if (!d.config->enable_fuse_poll()) co_return makeError(StatusCode::kNotSupported, "FUSE polling is disabled");
  co_return std::make_unique<PollHandle>(ui.uid);
}

CoTryTask<void> IovsNode::ioctl(VirtFileHandle &fh, unsigned int cmd, std::span<const char> input) {
  auto *handle = dynamic_cast<PollHandle *>(&fh);
  if (!handle || cmd != lib::fuse::HF3FS_IOC_IOR_POLL || input.size() != sizeof(lib::fuse::Hf3fsIoctlIorPollArg)) {
    co_return makeError(StatusCode::kInvalidArg, "invalid poll-ior binding");
  }
  std::lock_guard handleLock(handle->mutex);
  if (handle->ring) co_return makeError(StatusCode::kInvalidArg, "poll-ior is already bound");
  Uuid id;
  memcpy(id.data, input.data(), sizeof(id.data));
  std::shared_ptr<lib::ShmBuf> shm;
  {
    std::shared_lock lock(d.iovs.shmLock);
    auto it = d.iovs.shmsById.find(id);
    if (it != d.iovs.shmsById.end()) shm = d.iovs.iovs->table[it->second].load();
  }
  if (!shm || shm->id != id || !shm->isIoRing) {
    co_return makeError(MetaCode::kNotFound, "IOR not found");
  }
  if (shm->user != handle->uid) co_return makeError(MetaCode::kNoPermission, "IOR belongs to another user");
  int index = shm->iorIndex.load();
  if (index < 0 || index >= (int)d.iors.ioRings->table.size()) {
    co_return makeError(MetaCode::kNotFound, "IOR not registered");
  }
  auto ring = d.iors.ioRings->table[index].load();
  if (!ring || !ring->usesShm(shm)) co_return makeError(MetaCode::kNotFound, "IOR was removed");
  if (!ring->poll.attach()) co_return makeError(StatusCode::kInvalidArg, "IOR is closed or already has a poll fd");
  handle->ring = std::move(ring);
  co_return Void{};
}

CoTryTask<unsigned> IovsNode::poll(VirtFileHandle &fh, std::function<int()> notify) {
  auto *handle = dynamic_cast<PollHandle *>(&fh);
  if (!handle) co_return POLLERR;
  std::lock_guard lock(handle->mutex);
  if (!handle->ring) co_return POLLERR;
  co_return handle->ring->poll.poll(std::move(notify), [&] { return handle->ring->cqeCount() > 0; });
}

CoTask<void> IovsNode::opendir(DirHandle &dh) {
  dh.iovDir = true;
  dh.pid = proc_tgid(dh.pid);
  dh.pidStartTime = proc_starttime(dh.pid);
  // if the owner can't be identified (pid from an unmappable pid ns, or gone from /proc
  // already), leave the handle unowned so its release never sweeps iovs of other processes
  if (dh.knownIovOwner()) {
    std::lock_guard lock(d.iovDirOpensMutex);
    ++d.iovDirOpens[{dh.pid, dh.pidStartTime}];
  }
  co_return;
}

CoTask<void> IovsNode::releasedir(DirHandle &dh) {
  if (dh.knownIovOwner()) {
    // the usrbio lib holds an fd of the iovs dir from the first iov registration until the whole
    // fork family exits, so its RELEASEDIR means the owner is gone. but the owner may legitimately
    // opendir()+closedir() the dir while alive (e.g. listing its iovs), and each opendir() is a
    // separate fuse dir handle with its own RELEASEDIR; sweep only when the last handle of the
    // process is released. releases may also arrive late and out of order, after the pid has been
    // reused by a new process, so iovs are matched by (pid, start time), not by pid alone
    bool lastOpen = false;
    {
      std::lock_guard lock(d.iovDirOpensMutex);
      auto it = d.iovDirOpens.find({dh.pid, dh.pidStartTime});
      if (it == d.iovDirOpens.end() || --it->second <= 0) {
        if (it != d.iovDirOpens.end()) {
          d.iovDirOpens.erase(it);
        }
        lastOpen = true;
      }
    }
    auto &iovs = *d.iovs.iovs;
    auto n = lastOpen ? iovs.slots.nextAvail.load() : 0;
    for (int i = 0; i < n; ++i) {
      auto iov = iovs.table[i].load();
      if (iov && iov->pid == dh.pid && iov->pidStartTime == dh.pidStartTime) {
        XLOGF(INFO, "unlinking iov {} symlink from dead pid {}", iov->key, dh.pid);
        auto res = d.iovs.rmIov(iov->key.c_str(), meta::UserInfo{iov->user, meta::Gid{iov->user.toUnderType()}});
        if (!res || !*res) {
          continue;
        }
        if ((*res)->isIoRing) {
          d.iors.rmIoRing((*res)->iorIndex);
        } else if (!(*res)->isShared && !(*res)->fdRegistered &&
                   removeRegisteredShmFile((*res)->path, (*res)->user.toUnderType())) {
          XLOGF(INFO, "unlinked shm file {} left by dead pid {}", (*res)->path, dh.pid);
        }
      }
    }
  }
  co_return;
}

std::optional<Result<VirtAttrs>> IovsNode::dynEntry(meta::InodeId ino, const meta::UserInfo &ui) {
  for (int alias = 0; alias < meta::InodeId::kIovSemCount; ++alias) {
    if (ino == meta::InodeId::iovSem(alias)) {
      return Result<VirtAttrs>(d.iors.lookupSem(alias));
    }
  }
  if (auto iovd = d.iovs.iovDesc(ino)) {
    return d.iovs.statIov(*iovd, ui);
  }
  return std::nullopt;
}

}  // namespace hf3fs::fuse
