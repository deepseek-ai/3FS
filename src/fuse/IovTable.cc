#include "IovTable.h"

#include <fcntl.h>
#include <folly/File.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <iostream>
#include <sys/mman.h>

#include "IoRing.h"
#include "fbs/meta/Common.h"
#include "fuse/IovFdRegister.h"

namespace hf3fs::fuse {

using hf3fs::lib::IorAttrs;

const Path linkPref = "/dev/shm";

void IovTable::init(const Path &mount, int cap) {
  mountName = mount.native();
  iovs = std::make_unique<AtomicSharedPtrTable<lib::ShmBuf>>(cap);
  // std::vector<folly::atomic_shared_ptr<lib::ShmBuf>> iovs(cap);
  // std::swap(iovs, iovs);
}

struct IovAttrs {
  Uuid id;
  size_t blockSize = 0;
  bool isIoRing = false;
  bool forRead = true;
  int ioDepth = 0;
  std::optional<IorAttrs> iora;
  // this registration came from hf3fs_iovshare(): the key carries a '.s'
  // suffix, and removing the registration must not unlink the owner's shm
  bool shared = false;
};

static Result<IovAttrs> parseKey(const char *key) {
  IovAttrs iova;

  std::vector<std::string> fnParts;
  folly::split('.', key, fnParts);

  auto idRes = Uuid::fromHexString(fnParts[0]);
  RETURN_ON_ERROR(idRes);
  iova.id = *idRes;

  for (size_t i = 1; i < fnParts.size(); ++i) {
    auto dec = fnParts[i];
    switch (dec[0]) {
      case 'b': {  // block size
        auto i = atoll(dec.c_str() + 1);
        if (i <= 0) {
          return makeError(StatusCode::kInvalidArg, "invalid block size set in shm key");
        }
        iova.blockSize = (size_t)i;
        break;
      }

      case 's': {  // share registration created by hf3fs_iovshare()
        if (dec == "s") {
          iova.shared = true;
        } else {
          return makeError(StatusCode::kInvalidArg, "unknown suffix '{}' in shm key", dec);
        }
        break;
      }

      case 'r':
      case 'w': {  // is io ring
        auto i = atoll(dec.c_str() + 1);
        // if (i < 0) {
        //   return makeError(StatusCode::kInvalidArg, "invalid io depth set in shm key");
        // }
        iova.isIoRing = true;
        iova.forRead = dec[0] == 'r';
        iova.ioDepth = i;
        break;
      }

      case 't': {
        if (!iova.iora) {
          iova.iora = IorAttrs{};
        }
        auto i = atoi(dec.c_str() + 1);
        if (i < 0) {
          return makeError(StatusCode::kInvalidArg, "invalid io job check timeout {}", dec.c_str() + 1);
        }
        iova.iora->timeout = Duration(std::chrono::nanoseconds((uint64_t)i * 1000000));
        break;
      }

      case 'f': {
        if (!iova.iora) {
          iova.iora = IorAttrs{};
        }
        char *ep;
        auto i = strtoull(dec.c_str() + 1, &ep, 2);
        if (*ep != 0 || i < 0) {
          return makeError(StatusCode::kInvalidArg, "invalid io exec flags {}", dec.c_str() + 1);
        }
        iova.iora->flags = i;
        break;
      }

      case 'p':  // should be io ring, priority: no longer honored, accepted for released clients
        if (!iova.iora) {
          iova.iora = IorAttrs{};
        }
        switch (dec.c_str()[1]) {
          case 'l':
          case 'h':
          case 'n':
          case '\0':
            break;
          default:
            return makeError(StatusCode::kInvalidArg, "invalid priority set in shm key");
        }
        break;
    }
  }

  if (!iova.isIoRing && iova.iora) {
    return makeError(StatusCode::kInvalidArg, "ioring attrs set for non-ioring");
  }
  if (iova.isIoRing && iova.shared) {
    return makeError(StatusCode::kInvalidArg, "share registration cannot be an ioring");
  }

  return iova;
}

std::optional<int> IovTable::iovDesc(meta::InodeId iid) {
  if (iid.virtTag() != meta::InodeId::VirtTag::kIov || iid.virtPayload() < meta::InodeId::kIovEntryBase) {
    return std::nullopt;  // the iovs dir itself, a submit-ios sem, or a foreign id
  }
  auto desc = iid.virtPayload() - meta::InodeId::kIovEntryBase;
  if (desc > (uint64_t)std::numeric_limits<int>::max()) {
    return std::nullopt;
  }
  return (int)desc;
}

Result<std::pair<VirtAttrs, std::shared_ptr<lib::ShmBuf>>> IovTable::addIov(const char *key,
                                                                            const Path &shmPath,
                                                                            int memFd,
                                                                            pid_t pid,
                                                                            uint64_t pidStartTime,
                                                                            const meta::UserInfo &ui,
                                                                            folly::Executor::KeepAlive<> exec,
                                                                            storage::client::StorageClient &sc) {
  static monitor::DistributionRecorder mapTimesCount("fuse.iov.times",
                                                     monitor::TagSet{{monitor::TagKey::kMountName, mountName}});
  static monitor::DistributionRecorder mapBytesDist("fuse.iov.bytes",
                                                    monitor::TagSet{{monitor::TagKey::kMountName, mountName}});
  static monitor::CountRecorder shmSizeCount("fuse.iov.total_bytes",
                                             monitor::TagSet{{monitor::TagKey::kMountName, mountName}},
                                             false);
  static monitor::LatencyRecorder allocLatency("fuse.iov.latency.map",
                                               monitor::TagSet{{monitor::TagKey::kMountName, mountName}});
  static monitor::DistributionRecorder ibRegBytesDist("fuse.iov.bytes.ib_reg",
                                                      monitor::TagSet{{monitor::TagKey::kMountName, mountName}});
  static monitor::LatencyRecorder ibRegLatency("fuse.iov.latency.ib_reg",
                                               monitor::TagSet{{monitor::TagKey::kMountName, mountName}});

  auto iovaRes = parseKey(key);
  RETURN_ON_ERROR(iovaRes);

  folly::File pathFd;
  size_t shmSize = 0;
  if (memFd >= 0) {
    struct stat st;
    if (fstat(memFd, &st) == -1 || !S_ISREG(st.st_mode)) {
      return makeError(StatusCode::kInvalidArg, "failed to stat shm path or it's not a regular file");
    }
    shmSize = (size_t)st.st_size;
  } else {
    // path registration: open the named file ourselves and check the opened
    // descriptor, without following a final symlink, so the daemon can only
    // map (and later unlink) a shared-memory file of the caller's own --
    // never an arbitrary host file it happens to be able to reach
    int fd = ::open(shmPath.c_str(), O_RDWR | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
      return makeError(StatusCode::kInvalidArg, "failed to stat shm path or it's not a regular file");
    }
    pathFd = folly::File(fd, true);
    auto sizeRes = checkPathIovFile(pathFd.fd(), ui.uid.toUnderType(), iovaRes->shared);
    RETURN_ON_ERROR(sizeRes);
    shmSize = *sizeRes;
  }

  if (!shmSize) {
    return makeError(StatusCode::kInvalidArg, "empty shm file");
  } else if (iovaRes->blockSize > shmSize) {
    return makeError(StatusCode::kInvalidArg, "invalid block size set in shm key");
  } else if (iovaRes->isIoRing && IoRing::ioRingEntries(shmSize) <= 0) {
    return makeError(StatusCode::kInvalidArg, "shm too small for an io ring");
  } else if (iovaRes->isIoRing && iovaRes->ioDepth > IoRing::ioRingEntries(shmSize)) {
    return makeError(StatusCode::kInvalidArg, "invalid io batch size set in shm key");
  }

  while (true) {
    auto iovdRes = iovs->alloc();
    if (!iovdRes) {
      return makeError(ClientAgentCode::kTooManyOpenFiles, "too many iovs allocated");
    }
    auto iovd = *iovdRes;
    bool dealloc = true;
    SCOPE_EXIT {
      if (dealloc) {
        iovs->dealloc(iovd);
      }
    };

    XLOGF(DBG, "iov desc allocated {}", iovd);

    auto start = SteadyClock::now();
    auto uids = std::to_string(ui.uid.toUnderType());

    // map the descriptor that was checked above, by fd or by path: the
    // mapping keeps the file alive after the descriptor is closed
    const int mappedFd = memFd >= 0 ? memFd : pathFd.fd();
    auto *mapped = mmap(nullptr, shmSize, PROT_READ | PROT_WRITE, MAP_SHARED, mappedFd, 0);
    if (mapped == MAP_FAILED) {
      return makeError(ClientAgentCode::kIovShmFail, fmt::format("failed to map iov memory: {}", strerror(errno)));
    }
    lib::ShmBuf *buf = new lib::ShmBuf((uint8_t *)mapped, shmSize, iovaRes->blockSize, iovaRes->id);
    buf->path = shmPath;
    buf->fdRegistered = memFd >= 0;

    std::shared_ptr<lib::ShmBuf> shm(
        buf,
        [uids,
         &shmSizeCount = shmSizeCount,
         &mapTimesCount = mapTimesCount,
         &mapBytesDist = mapBytesDist,
         &allocLatency = allocLatency,
         &ibRegLatency = ibRegLatency](auto p) {
          auto start = SteadyClock::now();
          folly::coro::blockingWait(p->deregisterForIO());
          auto now = SteadyClock::now();
          ibRegLatency.addSample(now - start,
                                 monitor::TagSet{{monitor::TagKey::kInstance, "dereg"}, {monitor::TagKey::kUid, uids}});

          start = now;
          p->unmapBuf();
          allocLatency.addSample(SteadyClock::now() - start,
                                 monitor::TagSet{{monitor::TagKey::kInstance, "free"}, {monitor::TagKey::kUid, uids}});

          mapTimesCount.addSample(1,
                                  monitor::TagSet{{monitor::TagKey::kInstance, "free"}, {monitor::TagKey::kUid, uids}});
          mapBytesDist.addSample(p->size,
                                 monitor::TagSet{{monitor::TagKey::kInstance, "free"}, {monitor::TagKey::kUid, uids}});
          shmSizeCount.addSample(-p->size);

          delete p;
        });

    allocLatency.addSample(SteadyClock::now() - start,
                           monitor::TagSet{{monitor::TagKey::kInstance, "alloc"}, {monitor::TagKey::kUid, uids}});
    mapTimesCount.addSample(1, monitor::TagSet{{monitor::TagKey::kInstance, "alloc"}, {monitor::TagKey::kUid, uids}});
    mapBytesDist.addSample(shm->size,
                           monitor::TagSet{{monitor::TagKey::kInstance, "alloc"}, {monitor::TagKey::kUid, uids}});
    shmSizeCount.addSample(shm->size, monitor::TagSet{{monitor::TagKey::kUid, uids}});

    shm->key = key;
    shm->user = ui.uid;
    shm->isShared = iovaRes->shared;
    shm->pid = pid;
    shm->pidStartTime = pidStartTime;
    shm->isIoRing = iovaRes->isIoRing;
    shm->forRead = iovaRes->forRead;
    shm->ioDepth = iovaRes->ioDepth;
    shm->iora = iovaRes->iora;

    // std::shared_ptr<lib::ShmBuf> empty;
    // if (!iov.compare_exchange_strong(empty, shm)) {
    //   continue;
    // }

    // the idx should be reserved by us
    iovs->table[iovd].store(shm);

    start = SteadyClock::now();
    auto recordMetrics = [blockSize = shm->blockSize, start, uids]() mutable {
      ibRegBytesDist.addSample(blockSize,
                               monitor::TagSet{{monitor::TagKey::kInstance, "reg"}, {monitor::TagKey::kUid, uids}});
      ibRegLatency.addSample(SteadyClock::now() - start,
                             monitor::TagSet{{monitor::TagKey::kInstance, "reg"}, {monitor::TagKey::kUid, uids}});
    };

    if (!iovaRes->isIoRing) {  // io ring bufs don't need to be registered for ib io
      folly::coro::blockingWait(shm->registerForIO(exec, sc, recordMetrics));
    }

    {
      std::unique_lock lock(iovdLock_);
      iovds_[key] = iovd;
    }

    {
      std::unique_lock lock(shmLock);
      shmsById[iovaRes->id] = iovd;
    }

    XLOGF(DBG, "iov {} with id {} set to desc {} uid {} shm uid {}", key, shm->id, iovd, ui.uid, shm->user);

    auto statRes = statIov(iovd, ui);
    RETURN_ON_ERROR(statRes);

    dealloc = false;
    return std::make_pair(*statRes, iovaRes->isIoRing ? shm : std::shared_ptr<lib::ShmBuf>());
  }
}

Result<std::shared_ptr<lib::ShmBuf>> IovTable::rmIov(const char *key, const meta::UserInfo &ui) {
  XLOGF(DBG, "to rm iov {}", key);

  auto res = lookupIov(key, ui);
  RETURN_ON_ERROR(res);

  {
    std::unique_lock lock(iovdLock_);
    if (!iovds_.erase(key)) {
      return makeError(MetaCode::kNotFound, std::string("iov key not found ") + key);
    }
  }

  {
    auto res = parseKey(key);

    std::unique_lock lock(shmLock);
    shmsById.erase(res->id);
  }

  auto iovd = iovDesc(res->id);
  auto shm = iovs->table[*iovd].load();
  iovs->remove(*iovd);

  return shm;
}

Result<VirtAttrs> IovTable::statIov(int iovd, const meta::UserInfo &ui) {
  if (iovd < 0 || iovd >= (int)iovs->table.size()) {
    return makeError(MetaCode::kNotFound, "invalid iov desc");
  }

  auto shm = iovs->table[iovd].load();
  if (!shm) {
    return makeError(MetaCode::kNotFound,
                     fmt::format("iov desc {} not found, next avail {}", iovd, iovs->slots.nextAvail.load()));
  }

  if (shm->user != ui.uid) {
    XLOGF(ERR, "statting user {} iov belongs to {}", ui.uid, shm->user);
    return makeError(MetaCode::kNoPermission, "iov not for user");
  }

  XLOGF(DBG, "iovd stat ok {}", iovd);

  auto path = shm->useShmOpen ? (linkPref / shm->path) : shm->path;
  return makeVirtSymlink(meta::InodeId::iov(iovd), path.native(), 0400, ui.uid.toUnderType(), ui.gid.toUnderType());
}

Result<VirtAttrs> IovTable::lookupIov(const char *key, const meta::UserInfo &ui) {
  XLOGF(DBG, "looking up iov {}", key);

  int iovd = -1;
  {
    std::shared_lock lock(iovdLock_);
    auto it = iovds_.find(key);
    if (it == iovds_.end()) {
      return makeError(MetaCode::kNotFound, std::string("iov key not found ") + key);
    } else {
      iovd = it->second;
    }
  }

  return statIov(iovd, ui);
}

// std::string IovTable::nextAvail(const meta::UserInfo &) const {
//   std::string res;
//   {
//     std::shared_lock lock(lock_);
//     if (nextAvail_ == (int)iovs.size()) {
//       if (free_.empty()) {
//         res = "N/A";
//       } else {
//         res = std::to_string(free_.back());
//       }
//     } else {
//       res = std::to_string(nextAvail_);
//     }
//   }

//   auto crs = lookupNextAvail().data().asFile().length - res.size() - 1;
//   for (size_t i = 0; i < crs; ++i) {
//     res += '\r';
//   }

//   return res + '\n';
// }

VirtEntries IovTable::listIovs(const meta::UserInfo &ui) {
  auto n = iovs->slots.nextAvail.load();
  auto entries = std::make_shared<std::vector<VirtEntry>>();
  entries->reserve(n + 3);

  for (int alias = 0; alias < meta::InodeId::kIovSemCount; ++alias) {
    entries->push_back(VirtEntry{IoRingTable::semName(alias), IoRingTable::lookupSem(alias)});
  }

  for (int i = 0; i < n; ++i) {
    auto iov = iovs->table[i].load();
    if (!iov || iov->user != ui.uid) {
      continue;
    }

    auto path = iov->useShmOpen ? (linkPref / iov->path) : iov->path;
    entries->push_back(VirtEntry{
        iov->key,
        makeVirtSymlink(meta::InodeId::iov(i), path.native(), 0400, ui.uid.toUnderType(), ui.gid.toUnderType())});
  }

  return entries;
}
}  // namespace hf3fs::fuse
