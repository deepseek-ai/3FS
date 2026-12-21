#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <fmt/format.h>
#include <folly/File.h>
#include <folly/ScopeGuard.h>
#include <folly/logging/xlog.h>
#include <iostream>
#include <map>
#include <mutex>
#include <numa.h>
#include <stdexcept>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include "common/logging/LogInit.h"
#include "common/utils/Duration.h"
#include "common/utils/Path.h"
#include "fuse/IoRing.h"
#include "lib/api/fuse.h"
#include "lib/api/hf3fs.h"
#include "lib/api/hf3fs_fuse_io.h"
#include "lib/common/Shm.h"

namespace {
bool tryInitHf3fs() {
  static auto inited = [] {
    auto v = getenv("HF3FS_FUSE_IO_LIB_LOG");
    hf3fs::logging::tryInitOrDie(v && *v ? v : "WARN");
    return true;
  }();
  return inited;
}
}  // namespace

struct Hf3fsLibAliveness {
  std::mutex mtx;
  std::map<std::string, int> mountFds;
};

static Hf3fsLibAliveness alive;

// Opening <mount>/3fs-virt/iovs is not fd bookkeeping. IovsNode::opendir()
// counts open handles per (pid, start time) and sweeps that pid's iov
// registrations when its last releasedir arrives. Holding this fd until the
// process exits therefore enrolls this process in the target mount's iov owner
// tracking, so the daemon drops the '.s' share registration when the process
// exits. Without it, an abruptly exiting sharer would leak the registration:
// the daemon would never learn that the pid is gone.
// fail closed: callers creating a share registration must enroll before creating
// it, so a failure to open the target dir leaves no registration behind. returns
// 0 if the dir was already opened, -errno otherwise.
static int rememberIovDir(const char *mount) {
  std::lock_guard lock(alive.mtx);
  auto it = alive.mountFds.find(mount);
  if (it != alive.mountFds.end()) {
    return 0;
  }
  auto fd = open(fmt::format("{}/3fs-virt/iovs", mount).c_str(), O_DIRECTORY | O_CLOEXEC);
  if (fd < 0) {
    auto err = errno;
    XLOGF(ERR, "failed to open iovs dir for mount {}, errno {}", mount, err);
    return -err;
  }
  alive.mountFds[mount] = fd;
  XLOGF(INFO, "fd {} for mount {}", fd, mount);
  return 0;
}

namespace {
// The usrbio registration protocol of a mount. A daemon that lists "fd-reg" in
// <mount>/3fs-virt/iovs/features takes registrations by file descriptor:
// "fd:<n>" names a memfd buffer, and an io ring adds ",<m>", its doorbell pipe,
// written to instead of posting the /dev/shm submit semaphore. The daemon opens
// both from this process through /proc, so neither side needs the other's
// /dev/shm. Other daemons, and processes with HF3FS_USRBIO_FD_REG=0, keep the
// /dev/shm protocol.
struct IovRegMode {
  bool byFd = false;
  // one doorbell pipe per process and mount. both ends stay open for the life of
  // the process: the daemon opens the read end at every ring registration, and
  // this reader keeps a write from raising SIGPIPE once the daemon lets go
  int doorbellRead = -1;
  int doorbellWrite = -1;
};

std::mutex regModesMutex;
std::map<std::string, IovRegMode> regModes;

// the mode of `mount`, probed on first use; called with regModesMutex held
IovRegMode &regModeLocked(const std::string &mount) {
  auto [it, inserted] = regModes.try_emplace(mount);
  if (!inserted) {
    return it->second;
  }

  std::string why;
  auto env = getenv("HF3FS_USRBIO_FD_REG");
  if (env && !strcmp(env, "0")) {
    why = "disabled by HF3FS_USRBIO_FD_REG=0";
  } else {
    char features[256];
    auto n = readlink(fmt::format("{}/3fs-virt/iovs/features", mount).c_str(), features, sizeof(features) - 1);
    if (n < 0) {
      why = fmt::format("not supported by the daemon ({})", strerror(errno));
    } else {
      features[n] = '\0';
      std::vector<std::string_view> list;
      folly::split(',', std::string_view(features, n), list);
      it->second.byFd = std::find(list.begin(), list.end(), "fd-reg") != list.end();
      if (!it->second.byFd) {
        why = fmt::format("disabled by the daemon (features '{}')", features);
      }
    }
  }
  // one line per process and mount, telling which protocol the process uses
  XLOGF(INFO,
        "usrbio on '{}': registering buffers {}",
        mount,
        it->second.byFd ? std::string("by fd") : fmt::format("by /dev/shm path, fd registration {}", why));
  return it->second;
}

bool regByFd(const char *mount) {
  std::lock_guard lock(regModesMutex);
  return regModeLocked(mount).byFd;
}

// the daemon of `mount` turned down an fd registration (EOPNOTSUPP), e.g. it
// cannot reach this process through /proc: use /dev/shm paths there from now on
void fallBackToShmPath(const char *mount, std::string_view what) {
  std::lock_guard lock(regModesMutex);
  auto &mode = regModeLocked(mount);
  if (mode.byFd) {
    mode.byFd = false;
    XLOGF(WARN,
          "usrbio on '{}': the daemon turned down fd registration of {}, registering by /dev/shm path from now on",
          mount,
          what);
  }
}

// the doorbell of `mount`: returns the read end to register and sets *write,
// or returns -errno
int doorbellOf(const char *mount, int *write) {
  std::lock_guard lock(regModesMutex);
  auto &mode = regModeLocked(mount);
  if (mode.doorbellRead < 0) {
    int p[2];
    if (pipe2(p, O_CLOEXEC | O_NONBLOCK) < 0) {
      return -errno;
    }
    mode.doorbellRead = p[0];
    mode.doorbellWrite = p[1];
  }
  *write = mode.doorbellWrite;
  return mode.doorbellRead;
}

// name of an iov or io ring registration under <mount>/3fs-virt/iovs
std::string iovRegKey(const hf3fs::Uuid &id,
                      size_t block_size,
                      bool is_io_ring,
                      bool for_read,
                      int io_depth,
                      int timeout,
                      uint64_t flags) {
  return fmt::format("{}{}{}{}{}",
                     id.toHexString(),
                     block_size ? fmt::format(".b{}", block_size) : std::string(),
                     is_io_ring ? fmt::format(".{}{}", for_read ? 'r' : 'w', io_depth) : std::string(),
                     is_io_ring ? fmt::format(".t{}", timeout) : std::string(),
                     is_io_ring && flags != 0 ? fmt::format(".f{:b}", flags) : std::string());
}

// creates a memfd buffer and registers it by fd. returns 0, -EOPNOTSUPP when
// the daemon turns it down (the caller falls back to a /dev/shm path), or
// another -errno. sets *doorbell to the write end of an io ring's doorbell
int iovcreateByFd(struct hf3fs_iov *iov,
                  const char *hf3fs_mount_point,
                  size_t size,
                  size_t block_size,
                  int numa,
                  bool is_io_ring,
                  bool for_read,
                  int io_depth,
                  int timeout,
                  uint64_t flags,
                  int *doorbell) {
  if (!size || block_size > size) {
    return -EINVAL;
  }
  auto id = hf3fs::Uuid::random();
  int fd = memfd_create(fmt::format("hf3fs-iov-{}", id.toHexString()).c_str(), MFD_CLOEXEC | MFD_ALLOW_SEALING);
  if (fd < 0) {
    auto err = errno;
    XLOGF(ERR, "memfd_create failed: {}", strerror(err));
    return err == ENOSYS ? -EOPNOTSUPP : -err;
  }
  folly::File file(fd, true);
  // either side mapping a file that later shrank would fault on the lost pages
  if (ftruncate(fd, size) < 0 || fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL) < 0) {
    auto err = errno;
    XLOGF(ERR, "failed to size iov memfd to {} bytes: {}", size, strerror(err));
    return -err;
  }
  auto *buf = (uint8_t *)mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (buf == MAP_FAILED) {
    auto err = errno;
    XLOGF(ERR, "failed to map iov memfd of {} bytes: {}", size, strerror(err));
    return -err;
  }
  if (numa >= 0) {
    numa_tonode_memory(buf, size, numa);
  }
  auto shm = std::make_unique<hf3fs::lib::ShmBuf>(buf, size, block_size, id);

  auto target = fmt::format("fd:{}", fd);
  int doorbellWrite = -1;
  if (is_io_ring) {
    auto doorbellRead = doorbellOf(hf3fs_mount_point, &doorbellWrite);
    if (doorbellRead < 0) {
      XLOGF(ERR, "failed to create the usrbio doorbell: {}", strerror(-doorbellRead));
      return doorbellRead;
    }
    target += fmt::format(",{}", doorbellRead);
  }
  auto link = fmt::format("{}/3fs-virt/iovs/{}",
                          hf3fs_mount_point,
                          iovRegKey(id, block_size, is_io_ring, for_read, io_depth, timeout, flags));
  if (symlink(target.c_str(), link.c_str()) < 0) {
    auto err = errno;
    XLOGF(ERR, "failed to register iov '{}' to hf3fs '{}': {}", target, link, strerror(err));
    return -err;
  }
  // a ring is never registered again; a data iov keeps its memfd for hf3fs_iovshare()
  if (!is_io_ring) {
    shm->memfd = file.release();
  }
  shm->isIoRing = is_io_ring;

  iov->base = buf;
  iov->iovh = shm.release();
  memcpy(iov->id, id.data, sizeof(iov->id));
  if (strlen(hf3fs_mount_point) >= sizeof(iov->mount_point)) {
    return -EINVAL;
  }
  strcpy(iov->mount_point, hf3fs_mount_point);
  iov->size = size;
  iov->block_size = block_size;
  iov->numa = numa;
  if (doorbell) {
    *doorbell = doorbellWrite;
  }
  return 0;
}
}  // namespace

bool hf3fs_is_hf3fs(int fd) {
  tryInitHf3fs();

  uint32_t magic = 0;

  auto res = ioctl(fd, hf3fs::lib::fuse::HF3FS_IOC_GET_MAGIC_NUM, &magic);
  if (res) {
    XLOGF(ERR, "hf3fs_is_hf3fs failed: res {}, errno {}", res, errno);
    return false;
  }

  if (magic == HF3FS_SUPER_MAGIC) {
    return true;
  } else {
    XLOGF(ERR, "hf3fs_is_hf3fs failed: magic {}", magic);
    return false;
  }
}

int hf3fs_extract_mount_point(char *hf3fs_mount_point, int size, const char *path) {
  tryInitHf3fs();

  auto s = getenv("HF3FS_FUSE_IO_DONT_CHECKFS_FOR_MP");
  auto checkFs = !(s && !strcmp(s, "yes"));

  //  XLOGF(INFO, "check fs {}", checkFs);

  std::set<boost::filesystem::path> mps;

  auto fp = fopen("/proc/self/mountinfo", "r");
  XLOGF_IF(FATAL, !fp, "cannot read system mount info");
  SCOPE_EXIT { fclose(fp); };

  char line[4096];
  std::vector<std::string> parts;
  while (true) {
    auto cp = fgets(line, sizeof(line), fp);
    if (!cp) {
      break;
    }

    //    XLOGF(INFO, "line {}", line);

    // there are two kinds of mounts:
    // 1. directly mount the whole hf3fs
    // 2. mount some subdirectories separately
    // for case 1, we find the root of the fs directly in the mountinfo
    // for case 2, we find the parent of the 3fs-virt dir

    parts.clear();
    folly::split(' ', line, parts, true);
    //    XLOGF(INFO, "line {} split into {}", line, parts.size());

    if (parts.size() < 10) {
      continue;
    }

    if (checkFs && parts[parts.size() - 3] != "fuse.hf3fs") {
      continue;
    }

    auto mp = boost::filesystem::path(parts[4]).lexically_normal();
    if (mp.filename() == "3fs-virt") {
      mps.insert(mp.parent_path());
    } else {
      try {
        if (boost::filesystem::exists(mp / "3fs-virt")) {
          mps.insert(mp);
        }
      } catch (const boost::filesystem::filesystem_error &) {
        // ignore
      }
    }
  }

  // std::vector<boost : fileystem::path> mpv(mps.begin(), mps.end());
  // std::sort(mpv.begin(), mpv.end(), [](const auto &a, const auto &b) { return a.size() > b.size(); });

  auto rp = boost::filesystem::canonical(boost::filesystem::path(path)).lexically_normal();
  //  for (const auto &mp : mpv) {
  for (auto it = mps.crbegin(); it != mps.crend(); ++it) {
    auto &mp = *it;
    XLOGF(DBG, "got hf3fs mount point {}", mp);
    auto [mpm, rpm] = std::mismatch(mp.begin(), mp.end(), rp.begin(), rp.end());
    if (mpm == mp.end()) {
      if ((int)mp.size() < size) {
        strcpy(hf3fs_mount_point, mp.c_str());
      }
      return mp.size() + 1;
    }
  }

  return -1;
}

int hf3fs_iovcreate_general(struct hf3fs_iov *iov,
                            const char *hf3fs_mount_point,
                            size_t size,
                            size_t block_size,
                            int numa,
                            bool is_io_ring,
                            bool for_read,
                            int io_depth,
                            int timeout = 0,
                            uint64_t flags = 0,
                            const char *shm_path = nullptr,
                            int *doorbell = nullptr) {
  tryInitHf3fs();

  if (!iov) {
    return -EINVAL;
  }

  if (strlen(hf3fs_mount_point) >= sizeof(iov->mount_point)) {
    XLOGF(ERR, "mount point too long '{}'", hf3fs_mount_point);
    return -EINVAL;
  }

  if (doorbell) {
    *doorbell = -1;  // no doorbell: post the /dev/shm submit semaphore
  }
  // a caller-chosen shm_path asks for that file system, so it stays a path
  if (!shm_path && regByFd(hf3fs_mount_point)) {
    auto res = iovcreateByFd(iov,
                             hf3fs_mount_point,
                             size,
                             block_size,
                             numa,
                             is_io_ring,
                             for_read,
                             io_depth,
                             timeout,
                             flags,
                             doorbell);
    if (res != -EOPNOTSUPP) {
      if (res == 0) {
        rememberIovDir(hf3fs_mount_point);
      }
      return res;
    }
    fallBackToShmPath(hf3fs_mount_point, is_io_ring ? "an io ring" : "an iov");
  }

  bool use_shm_open = (shm_path == nullptr);
  std::string p;
  if (use_shm_open) {
    p = fmt::format("/hf3fs-iov-{}", hf3fs::Uuid::random());
  } else {
    p = fmt::format("{}/hf3fs-iov-{}", shm_path, hf3fs::Uuid::random());
  }

  hf3fs::lib::ShmBuf *shm;
  try {
    shm = new hf3fs::lib::ShmBuf(p,
                                 size,
                                 block_size,
                                 numa,
                                 hf3fs::meta::Uid(getuid()),
                                 getpid(),
                                 getppid(),
                                 use_shm_open);
  } catch (const std::runtime_error &e) {
    XLOGF(ERR, "failed to create/map shm for iov {}", e.what());
    return -EIO;
  }

  bool succ = false;
  SCOPE_EXIT {
    if (!succ) {
      delete shm;
    }
  };

  hf3fs::Path target;
  if (use_shm_open) {
    target = hf3fs::Path("/dev/shm") / p;
  } else {
    target = hf3fs::Path(p);
  }
  auto link = fmt::format("{}/3fs-virt/iovs/{}{}{}{}{}",
                          hf3fs_mount_point,
                          shm->id.toHexString(),
                          block_size ? fmt::format(".b{}", block_size) : std::string(),
                          is_io_ring ? fmt::format(".{}{}", for_read ? 'r' : 'w', io_depth) : std::string(),
                          is_io_ring ? fmt::format(".t{}", timeout) : std::string(),
                          is_io_ring && flags != 0 ? fmt::format(".f{:b}", flags) : std::string());
  auto lres = symlink(target.c_str(), link.c_str());
  if (lres < 0) {
    XLOGF(ERR, "failed to register iov '{}' to hf3fs '{}'", target, link);
    return -errno;
  }
  if (is_io_ring) {
    shm->maybeUnlinkShm();
  }
  // let hf3fs_iovshare() recognise that this handle belongs to an io ring and
  // refuse to share it as a data iov
  shm->isIoRing = is_io_ring;

  iov->base = shm->bufStart;
  iov->iovh = shm;
  memcpy(iov->id, shm->id.data, sizeof(iov->id));

  if (strlen(hf3fs_mount_point) >= sizeof(iov->mount_point)) {
    return -EINVAL;
  }
  strcpy(iov->mount_point, hf3fs_mount_point);
  iov->size = size;
  iov->block_size = block_size;
  iov->numa = numa;

  succ = true;

  // enroll this process in the mount's iov-owner tracking so the daemon sweeps
  // this process's registrations when it exits. a failure only costs that sweep,
  // so the registration stands and
  // rememberIovDir() has already logged the error.
  rememberIovDir(hf3fs_mount_point);

  return 0;
}

void hf3fs_iovdestroy_general(struct hf3fs_iov *iov,
                              bool is_io_ring,
                              bool for_read,
                              int io_depth,
                              int timeout = 0,
                              uint64_t flags = 0) {
  tryInitHf3fs();

  if (!iov) {
    return;
  }

  if (!iov->iovh) {  // not allocated by hf3fs_iovalloc(), cannot be freed by hf3fs_iovfree()
    if (!is_io_ring) {
      XLOGF(ERR, "cannot iovfree() an iov created by iovwrap()");
    }
    return;
  }

  hf3fs::Uuid id;
  memcpy(id.data, iov->id, sizeof(id.data));

  auto link = fmt::format("{}/3fs-virt/iovs/{}{}{}{}{}",
                          iov->mount_point,
                          id.toHexString(),
                          iov->block_size ? fmt::format(".b{}", iov->block_size) : std::string(),
                          is_io_ring ? fmt::format(".{}{}", for_read ? 'r' : 'w', io_depth) : std::string(),
                          is_io_ring ? fmt::format(".t{}", timeout) : std::string(),
                          is_io_ring && flags != 0 ? fmt::format(".f{:b}", flags) : std::string());
  unlink(link.c_str());

  auto *shm = static_cast<hf3fs::lib::ShmBuf *>(iov->iovh);
  if (!is_io_ring) {
    shm->maybeUnlinkShm();
  }
  delete (hf3fs::lib::ShmBuf *)iov->iovh;
  iov->iovh = nullptr;
}

int hf3fs_iovcreate(struct hf3fs_iov *iov, const char *hf3fs_mount_point, size_t size, size_t block_size, int numa) {
  tryInitHf3fs();

  return hf3fs_iovcreate_general(iov, hf3fs_mount_point, size, block_size, numa, false, true, 0);
}

int hf3fs_iovcreate2(struct hf3fs_iov *iov,
                     const char *hf3fs_mount_point,
                     size_t size,
                     size_t block_size,
                     int numa,
                     const char *shm_path) {
  tryInitHf3fs();

  return hf3fs_iovcreate_general(iov, hf3fs_mount_point, size, block_size, numa, false, true, 0, 0, 0, shm_path);
}

int hf3fs_iovopen(struct hf3fs_iov *iov,
                  const uint8_t id[16],
                  const char *hf3fs_mount_point,
                  size_t size,
                  size_t block_size,
                  int numa) {
  tryInitHf3fs();

  hf3fs::Uuid uuid;
  memcpy(uuid.data, id, sizeof(uuid.data));

  auto link = fmt::format("{}/3fs-virt/iovs/{}{}",
                          hf3fs_mount_point,
                          uuid.toHexString(),
                          block_size ? fmt::format(".b{}", block_size) : std::string());
  char target[16];
  auto n = readlink(link.c_str(), target, sizeof(target));
  if (n >= 3 && !memcmp(target, "fd:", 3)) {
    XLOGF(ERR, "hf3fs_iovopen: iov '{}' is registered by fd and has no shm file to open", link);
    return -EOPNOTSUPP;
  }
  auto shm_path_c = realpath(link.c_str(), nullptr);
  if (!shm_path_c) {
    XLOGF(ERR, "hf3fs_iovopen realpath failed with errno {}", errno);
    return -errno;
  }
  auto shm_path = std::string(shm_path_c);
  free(shm_path_c);

  hf3fs::lib::ShmBuf *shm;
  try {
    shm = new hf3fs::lib::ShmBuf(shm_path, 0, size, block_size, uuid, false);
  } catch (const std::runtime_error &e) {
    XLOGF(ERR, "hf3fs_iovopen failed to map shm for iov {}", e.what());
    return -EIO;
  }

  bool succ = false;
  SCOPE_EXIT {
    if (!succ) {
      delete shm;
    }
  };

  iov->base = shm->bufStart;
  iov->iovh = shm;
  memcpy(iov->id, shm->id.data, sizeof(iov->id));

  if (strlen(hf3fs_mount_point) >= sizeof(iov->mount_point)) {
    return -EINVAL;
  }
  strcpy(iov->mount_point, hf3fs_mount_point);
  iov->size = size;
  iov->block_size = block_size;
  iov->numa = numa;

  succ = true;

  return 0;
}

void hf3fs_iovunlink(struct hf3fs_iov *iov) {
  tryInitHf3fs();

  // a wrapped handle (hf3fs_iovwrap) and a shared handle (hf3fs_iovshare) both
  // have an empty iovh: they do not own the shm and must not unlink it
  if (!iov || !iov->iovh) {
    return;
  }

  auto *shm = static_cast<hf3fs::lib::ShmBuf *>(iov->iovh);
  shm->maybeUnlinkShm();
}

void hf3fs_iovdestroy(struct hf3fs_iov *iov) {
  tryInitHf3fs();

  hf3fs_iovdestroy_general(iov, false, true, 0);
}

size_t hf3fs_ior_size(int entries) { return hf3fs::fuse::IoRing::bytesRequired(entries); }

int hf3fs_iovwrap(struct hf3fs_iov *iov,
                  void *buf,
                  const uint8_t id[16],
                  const char *hf3fs_mount_point,
                  size_t size,
                  size_t block_size,
                  int numa) {
  tryInitHf3fs();

  if (!iov) {
    return -EINVAL;
  }

  if (strlen(hf3fs_mount_point) >= sizeof(iov->mount_point)) {
    XLOGF(ERR, "mount point too long '{}'", hf3fs_mount_point);
    return -EINVAL;
  }

  iov->iovh = nullptr;

  iov->base = (uint8_t *)buf;
  memcpy(iov->id, id, sizeof(iov->id));

  if (strlen(hf3fs_mount_point) >= sizeof(iov->mount_point)) {
    return -EINVAL;
  }
  strcpy(iov->mount_point, hf3fs_mount_point);
  iov->size = size;
  iov->block_size = block_size;
  iov->numa = numa;

  if (numa >= 0) {
    numa_tonode_memory(buf, size, numa);
  }

  return 0;
}

namespace {
// name of an iov registration under <mount>/3fs-virt/iovs, without the mount
// prefix: <uuid>[.b<block_size>][.s]. the trailing '.s' marks a share
// registration created by hf3fs_iovshare(); the daemon only drops the link for
// those and never unlinks the owner's shm file.
std::string iovLinkName(const hf3fs::Uuid &id, size_t block_size, bool shared = false) {
  return fmt::format("{}{}{}",
                     id.toHexString(),
                     block_size ? fmt::format(".b{}", block_size) : std::string(),
                     shared ? ".s" : "");
}

// st_dev of the directory that actually holds a mount's iov registrations.
// hf3fs_extract_mount_point() may return the local parent directory of a
// separately bind-mounted 3fs-virt, so the mount point's own device says nothing
// about which daemon serves it. <mount>/3fs-virt/iovs is the namespace the
// registration lands in, so it identifies the daemon. returns false when it
// cannot be stat'ed.
bool iovsDirDevice(const char *mount, dev_t &dev) {
  struct stat st {};
  if (::stat(fmt::format("{}/3fs-virt/iovs", mount).c_str(), &st) != 0) {
    XLOGF(DBG, "cannot stat iovs dir of hf3fs mount '{}', errno {}", mount, errno);
    return false;
  }
  dev = st.st_dev;
  return true;
}

}  // namespace

int hf3fs_iovshare(struct hf3fs_iov *iov, const struct hf3fs_iov *src, const char *hf3fs_mount_point) {
  tryInitHf3fs();

  if (!iov || !src || !hf3fs_mount_point || !*hf3fs_mount_point) {
    return -EINVAL;
  }
  // iov == src would overwrite the source handle while building the shared one,
  // destroying the caller's owner iov
  if (iov == src) {
    XLOGF(ERR, "cannot share an iov to itself");
    return -EINVAL;
  }
  if (strlen(hf3fs_mount_point) >= sizeof(iov->mount_point)) {
    XLOGF(ERR, "mount point too long '{}'", hf3fs_mount_point);
    return -EINVAL;
  }
  if (!src->iovh) {
    XLOGF(ERR, "cannot share an iov with no registered shm (wrapped iov)");
    return -EINVAL;
  }

  auto *shm = static_cast<hf3fs::lib::ShmBuf *>(src->iovh);
  if (shm->isIoRing) {
    XLOGF(ERR, "cannot share an io ring buffer");
    return -EINVAL;
  }
  if (memcmp(shm->id.data, src->id, sizeof(src->id)) != 0) {
    XLOGF(ERR, "iov id mismatch, refusing to share");
    return -EINVAL;
  }

  // self-share: sharing an iov back to its own mount would register a second
  // entry for the same shm in one daemon (the daemon indexes buffers by uuid, so
  // the second registration would overwrite the owner's entry). compare the path
  // first, then the iovs directories' device ids, so a differently spelled path
  // or a bind mount of the same daemon is rejected too; if either iovs dir
  // cannot be stat'ed, fall back to the path comparison.
  bool sameMount = strcmp(hf3fs_mount_point, src->mount_point) == 0;
  if (!sameMount) {
    dev_t srcDev = 0;
    dev_t dstDev = 0;
    bool srcIovs = iovsDirDevice(src->mount_point, srcDev);
    bool dstIovs = iovsDirDevice(hf3fs_mount_point, dstDev);
    sameMount = srcIovs && dstIovs && srcDev == dstDev;
  }
  if (sameMount) {
    XLOGF(ERR, "cannot share iov '{}' to its own mount '{}'", src->mount_point, hf3fs_mount_point);
    return -EINVAL;
  }

  hf3fs::Uuid uuid;
  memcpy(uuid.data, src->id, sizeof(uuid.data));
  // a buffer registered by fd has no shm file: the target daemon must take fd registrations too
  bool byFd = shm->memfd >= 0;
  if (byFd && !regByFd(hf3fs_mount_point)) {
    XLOGF(ERR,
          "cannot share iov to '{}': the buffer is registered by fd and that mount takes /dev/shm paths only "
          "(HF3FS_USRBIO_FD_REG=0 keeps usrbio buffers in /dev/shm)",
          hf3fs_mount_point);
    return -EOPNOTSUPP;
  }
  auto shmPath = byFd ? hf3fs::Path(fmt::format("fd:{}", shm->memfd))
                      : (shm->useShmOpen ? (hf3fs::Path("/dev/shm") / shm->path) : shm->path);
  auto link = fmt::format("{}/3fs-virt/iovs/{}", hf3fs_mount_point, iovLinkName(uuid, src->block_size, true));

  // enroll in the target mount's pid tracking *before* creating the
  // registration: a share link is only swept when this process exits if the
  // daemon knows the process as an owner of that iovs dir. if the open fails,
  // fail closed and create no registration at all.
  auto dirRes = rememberIovDir(hf3fs_mount_point);
  if (dirRes < 0) {
    return dirRes;
  }

  // roll back our own registration if the wrap below fails: a failed
  // hf3fs_iovshare() must not leave a '.s' link behind, or a retry would get
  // -EEXIST for a share that never worked.
  bool linked = false;
  SCOPE_EXIT {
    if (linked) {
      ::unlink(link.c_str());
    }
  };

  if (symlink(shmPath.c_str(), link.c_str()) < 0) {
    auto err = errno;
    if (err == EEXIST) {  // keep the existing link: the caller learns it is already shared to this mount
      // only a pre-existing share registration produces -EEXIST; self-share and
      // same-daemon aliases are rejected with -EINVAL above
      XLOGF(ERR, "iov '{}' is already shared to hf3fs '{}'", shmPath, hf3fs_mount_point);
      return -EEXIST;
    }
    XLOGF(ERR, "failed to share iov '{}' to hf3fs '{}': {}", shmPath, link, strerror(err));
    if (byFd && err == EOPNOTSUPP) {
      fallBackToShmPath(hf3fs_mount_point, "a shared iov");
    }
    return -err;
  }
  linked = true;

  // pass -1 instead of src->numa: the pages already belong to the owner, and
  // numa_tonode_memory() would walk the whole buffer (GBs in practice) just to
  // re-bind pages that are already on the right node. the shared handle only
  // inherits the owner's numa id after the wrap.
  auto res = hf3fs_iovwrap(iov,
                           src->base,
                           reinterpret_cast<const uint8_t *>(src->id),
                           hf3fs_mount_point,
                           src->size,
                           src->block_size,
                           -1);
  if (res < 0) {
    XLOGF(ERR, "failed to wrap shared iov for hf3fs '{}': {}", hf3fs_mount_point, res);
    return res;  // SCOPE_EXIT drops the registration created above
  }
  linked = false;
  iov->numa = src->numa;

  XLOGF(INFO, "shared iov '{}' to hf3fs '{}' as '{}'", shmPath, hf3fs_mount_point, link);
  return 0;
}

int hf3fs_iovunshare(struct hf3fs_iov *iov, const char *hf3fs_mount_point) {
  tryInitHf3fs();

  if (!iov || !hf3fs_mount_point || !*hf3fs_mount_point) {
    return -EINVAL;
  }
  if (strlen(hf3fs_mount_point) >= sizeof(iov->mount_point)) {
    XLOGF(ERR, "mount point too long '{}'", hf3fs_mount_point);
    return -EINVAL;
  }

  // remove only the share registration '<uuid>[.b<size>].s'; the shm itself
  // belongs to the source iov and is left untouched. either the shared handle
  // returned by hf3fs_iovshare() or the source/owner iov (same uuid and block
  // size) may be passed. if the mount has no such registration, return -ENOENT:
  // the iov was never shared there, was already unshared, or is unrelated.
  hf3fs::Uuid uuid;
  memcpy(uuid.data, iov->id, sizeof(uuid.data));
  auto link = fmt::format("{}/3fs-virt/iovs/{}", hf3fs_mount_point, iovLinkName(uuid, iov->block_size, true));
  if (unlink(link.c_str()) < 0) {
    auto err = errno;
    if (err == ENOENT) {
      XLOGF(ERR, "no share registration '{}' on '{}' (never shared or already unshared)", link, hf3fs_mount_point);
    } else {
      XLOGF(ERR, "failed to unshare iov '{}' from hf3fs '{}': {}", link, hf3fs_mount_point, strerror(err));
    }
    return -err;
  }
  XLOGF(INFO, "removed share registration '{}' from hf3fs '{}'", link, hf3fs_mount_point);

  // clear the passed handle only when it is a shared/wrapped handle
  // (iovh == nullptr): it owns no shm, so unshare is its only cleanup and the
  // caller never needs hf3fs_iovdestroy() for it. an owner handle (iovh !=
  // nullptr, e.g. the source iov was passed instead of the shared one) must be
  // left intact: the caller keeps using it and destroys it with
  // hf3fs_iovdestroy().
  if (!iov->iovh) {
    iov->base = nullptr;
    memset(iov->id, 0, sizeof(iov->id));
    iov->mount_point[0] = '\0';
    iov->size = 0;
    iov->block_size = 0;
    iov->numa = -1;
  }
  return 0;
}

struct Hf3fsIorHandle {
  std::unique_ptr<hf3fs::fuse::IoRing> ior;
  sem_t *submitSem;
  int submitted;
  folly::File pollFd;
  // write end of the mount's doorbell pipe for a ring registered by fd, which
  // has no submit semaphore; -1 otherwise
  int doorbell = -1;
};

// tells the daemon to look at the rings: submitted IOs or freed CQ slots
static inline void ringDoorbell(Hf3fsIorHandle &iorh) {
  if (iorh.doorbell >= 0) {
    char c = 0;
    // EAGAIN means the pipe is full of wakeups the daemon has yet to consume
    [[maybe_unused]] auto n = ::write(iorh.doorbell, &c, 1);
  } else {
    sem_post(iorh.submitSem);
  }
}

static int cqeSem(sem_t *&sem, const char *hf3fs_mount_point) {
  tryInitHf3fs();

  auto link = fmt::format("{}/3fs-virt/iovs/submit-ios", hf3fs_mount_point);
  std::vector<char> target(256);

  while (true) {
    auto lres = readlink(link.c_str(), target.data(), target.size());
    if (lres < 0) {
      return -errno;
    } else if (lres >= (ssize_t)target.size()) {
      XLOGF(ERR, "hf3fs reports strange link target for submit sem");
      // target.resize(target.size() * 2);
      // continue;
      return -EIO;
    } else {
      break;
    }
  }

  auto semPath = hf3fs::Path(target).lexically_normal();
  static const auto devShm = hf3fs::Path("/dev/shm");

  auto [sm, pm] = std::mismatch(devShm.begin(), devShm.end(), semPath.begin(), semPath.end());
  auto it = pm;
  if (sm != devShm.end() || it == semPath.end() || ++it != semPath.end() || pm->native().size() <= 4 ||
      pm->native().substr(0, 4) != "sem.") {
    XLOGF(ERR, "invalid submit sem name from hf3fs '{}'", semPath);
    return -EIO;
  }

  auto semName = std::string("/") + (pm->c_str() + 4);
  XLOGF(DBG, "sem name from hf3fs '{}'", semName);
  sem = sem_open(semName.c_str(), 0);
  if (!sem) {
    return -errno;
  }

  return 0;
}

// `doorbell` >= 0 for a ring registered by fd, otherwise the ring posts the
// mount's /dev/shm submit semaphore
static int iorwrapImpl(struct hf3fs_ior *ior,
                       void *buf,
                       const char *hf3fs_mount_point,
                       size_t size,
                       bool for_read,
                       int io_depth,
                       int priority,
                       int timeout,
                       uint64_t flags,
                       int doorbell) {
  if (!ior || !buf || !hf3fs_mount_point || !*hf3fs_mount_point || !hf3fs::fuse::IoRing::ioRingEntries(size) ||
      timeout < 0) {
    return -EINVAL;
  }

  auto iorh = std::make_unique<Hf3fsIorHandle>(
      Hf3fsIorHandle{std::make_unique<hf3fs::fuse::IoRing>(
                         std::shared_ptr<hf3fs::lib::ShmBuf>{},
                         "",
                         hf3fs::meta::UserInfo{hf3fs::meta::Uid{geteuid()}, hf3fs::meta::Gid{getegid()}, ""},
                         for_read,
                         (uint8_t *)buf,
                         size,
                         io_depth,
                         hf3fs::Duration(std::chrono::nanoseconds((uint64_t)timeout * 1000000)),
                         flags,
                         false),
                     nullptr,
                     0,
                     {},
                     doorbell});
  if (strlen(hf3fs_mount_point) >= sizeof(ior->mount_point)) {
    XLOGF(ERR, "mount point too long '{}'", hf3fs_mount_point);
    return -EINVAL;
  }

  if (doorbell < 0) {
    auto res = cqeSem(iorh->submitSem, hf3fs_mount_point);
    if (res < 0) {
      return res;
    }
  }

  ior->iorh = iorh.release();

  strcpy(ior->mount_point, hf3fs_mount_point);
  ior->for_read = for_read;
  ior->io_depth = io_depth;
  ior->priority = priority;
  ior->timeout = timeout;
  ior->flags = flags;
  ior->iov.size = size;
  return 0;
}

int hf3fs_iorwrap(struct hf3fs_ior *ior,
                  void *buf,
                  const char *hf3fs_mount_point,
                  size_t size,
                  bool for_read,
                  int io_depth,
                  int priority,
                  int timeout,
                  uint64_t flags) {
  tryInitHf3fs();
  // the caller registered the ring itself, by path: it posts the submit semaphore
  return iorwrapImpl(ior, buf, hf3fs_mount_point, size, for_read, io_depth, priority, timeout, flags, -1);
}

static int iorcreateImpl(struct hf3fs_ior *ior,
                         const char *hf3fs_mount_point,
                         int entries,
                         bool for_read,
                         int io_depth,
                         int priority,
                         int timeout,
                         int numa,
                         uint64_t flags) {
  auto iov_size = hf3fs_ior_size(entries);
  int doorbell = -1;
  auto res = hf3fs_iovcreate_general(&ior->iov,
                                     hf3fs_mount_point,
                                     iov_size,
                                     0,
                                     numa,
                                     true,
                                     for_read,
                                     io_depth,
                                     timeout,
                                     flags,
                                     nullptr,
                                     &doorbell);
  if (res < 0) {
    XLOGF(ERR, "ioring create failed: hf3fs_iovcreate_general failed {}", res);
    return res;
  }

  res = iorwrapImpl(ior,
                    ior->iov.base,
                    hf3fs_mount_point,
                    ior->iov.size,
                    for_read,
                    io_depth,
                    priority,
                    timeout,
                    flags,
                    doorbell);
  if (res < 0) {
    hf3fs_iovdestroy_general(&ior->iov, true, for_read, io_depth, timeout, flags);
    XLOGF(ERR, "ioring create failed: hf3fs_iorwrap failed {}", res);
    return res;
  }

  return 0;
}

int hf3fs_iorcreate(struct hf3fs_ior *ior,
                    const char *hf3fs_mount_point,
                    int entries,
                    bool for_read,
                    int io_depth,
                    int numa) {
  return hf3fs_iorcreate2(ior, hf3fs_mount_point, entries, for_read, io_depth, 0, numa);
}

int hf3fs_iorcreate2(struct hf3fs_ior *ior,
                     const char *hf3fs_mount_point,
                     int entries,
                     bool for_read,
                     int io_depth,
                     int priority,
                     int numa) {
  return hf3fs_iorcreate3(ior, hf3fs_mount_point, entries, for_read, io_depth, priority, 0, numa);
}

int hf3fs_iorcreate3(struct hf3fs_ior *ior,
                     const char *hf3fs_mount_point,
                     int entries,
                     bool for_read,
                     int io_depth,
                     int priority,
                     int timeout,
                     int numa) {
  tryInitHf3fs();

  if (!ior || !hf3fs_mount_point || !*hf3fs_mount_point || timeout < 0) {
    return -EINVAL;
  }

  return iorcreateImpl(ior, hf3fs_mount_point, entries, for_read, io_depth, priority, timeout, numa, 0);
}

int hf3fs_iorcreate4(struct hf3fs_ior *ior,
                     const char *hf3fs_mount_point,
                     int entries,
                     bool for_read,
                     int io_depth,
                     int timeout,
                     int numa,
                     uint64_t flags) {
  tryInitHf3fs();

  if (!ior || !hf3fs_mount_point || !*hf3fs_mount_point || timeout < 0) {
    return -EINVAL;
  }

  return iorcreateImpl(ior, hf3fs_mount_point, entries, for_read, io_depth, 0, timeout, numa, flags);
}

int hf3fs_iorcreate5(struct hf3fs_ior *ior,
                     const char *hf3fs_mount_point,
                     int entries,
                     bool for_read,
                     int numa,
                     uint64_t flags) {
  tryInitHf3fs();
  flags |= HF3FS_IOR_STRICT_BATCH;

  if (!ior || !hf3fs_mount_point || !*hf3fs_mount_point) {
    return -EINVAL;
  }

  return iorcreateImpl(ior, hf3fs_mount_point, entries, for_read, 0, 0, 0, numa, flags);
}

void hf3fs_iordestroy(struct hf3fs_ior *ior) {
  tryInitHf3fs();

  if (!ior) {
    return;
  }

  hf3fs_iovdestroy_general(&ior->iov, true, ior->for_read, ior->io_depth, ior->timeout, ior->flags);

  if (ior->iorh) {
    delete (Hf3fsIorHandle *)ior->iorh;
    ior->iorh = nullptr;
  }
}

struct Hf3fsRegisteredFd {
  Hf3fsRegisteredFd(int f, int df, hf3fs::meta::InodeId i, int s)
      : fd(f),
        dupfd(df),
        iid(i),
        status(s) {}
  ~Hf3fsRegisteredFd() {
    if (dupfd >= 0) {
      close(dupfd);
    }
  }

  int fd;
  int dupfd;
  hf3fs::meta::InodeId iid;
  int status;
};

static int noFiles() {
  tryInitHf3fs();

  struct rlimit lim;
  auto ret = getrlimit(RLIMIT_NOFILE, &lim);
  if (ret < 0) {
    XLOGF(FATAL, "cannot get limit of numer of open files");
  }

  return lim.rlim_max;
}

using Hf3fsRegisteredFds = std::vector<folly::atomic_shared_ptr<Hf3fsRegisteredFd>>;
static Hf3fsRegisteredFds regfds(noFiles());

std::string get_path_from_fd(int fd) {
  char linkPath[64];
  std::snprintf(linkPath, sizeof(linkPath), "/proc/self/fd/%d", fd);

  std::array<char, PATH_MAX> buf{};

  ssize_t len = ::readlink(linkPath, buf.data(), buf.size() - 1);
  if (len == -1) {
    std::cerr << "readlink failed for fd " << fd << ": " << std::strerror(errno) << '\n';
    return {};
  }

  buf[len] = '\0';
  return std::string(buf.data());
}

int hf3fs_reg_fd(int fd, uint64_t flags) {
  tryInitHf3fs();

  auto is3fs = hf3fs_is_hf3fs(fd);
  if (!is3fs || fd >= (int)regfds.size()) {
    XLOGF(ERR, "hf3fs_reg_fd {}: EBADF is3fs={} regfds={} path={}", fd, is3fs, regfds.size(), get_path_from_fd(fd));
    return EBADF;
  } else if (regfds[fd].load()) {
    XLOGF(ERR, "hf3fs_reg_fd {}: registered", fd);
    return EINVAL;
  }

  struct statx stx;
  auto sres = statx(fd, "", AT_EMPTY_PATH | AT_STATX_DONT_SYNC, STATX_INO, &stx);
  if (sres < 0) {
    XLOGF(ERR, "hf3fs_reg_fd {}: statx failed {}, path={}", fd, errno, get_path_from_fd(fd));
    return errno;
  }

  int dupfd = -1;
  if ((flags & HF3FS_REG_FD_DUPFD) && !(flags & HF3FS_REG_FD_NO_DUPFD)) {
    dupfd = dup(fd);
    if (dupfd < 0) {
      XLOGF(ERR, "hf3fs_reg_fd {}: dupfd failed {}", fd, errno);
      return errno;
    } else if (regfds[dupfd].load()) {
      close(dupfd);
      XLOGF(ERR, "hf3fs_reg_fd {}: dupfd {} registered", fd, dupfd);
      return EINVAL;
    }
  }

  int status = fcntl(fd, F_GETFL);

  std::shared_ptr<Hf3fsRegisteredFd> empty;
  auto regfd = std::make_shared<Hf3fsRegisteredFd>(fd, dupfd, hf3fs::meta::InodeId{stx.stx_ino}, status);
  if (!regfds[fd].compare_exchange_strong(empty, regfd)) {
    XLOGF(ERR, "hf3fs_reg_fd {}: compare_exchange_strong fd failed", fd);
    return EINVAL;  // already registered by another thread
  }
  if (dupfd >= 0 && !regfds[dupfd].compare_exchange_strong(empty, regfd)) {
    empty.reset();
    regfds[fd].store(empty);
    XLOGF(ERR, "hf3fs_reg_fd {}: compare_exchange_strong dupfd {} failed", fd, dupfd);
    return EINVAL;
  }

  return dupfd >= 0 ? -dupfd : 0;
}

void hf3fs_dereg_fd(int fd) {
  tryInitHf3fs();

  if (fd < 0 || fd >= (int)regfds.size()) {
    return;
  }

  std::shared_ptr<Hf3fsRegisteredFd> empty;
  auto regfd = regfds[fd].load();
  if (!regfd) {
    return;
  }
  auto regfd2 = regfd;
  if (regfd->dupfd >= 0) {
    regfds[regfd->dupfd].compare_exchange_strong(regfd2, empty);
  }
  regfds[fd].compare_exchange_strong(regfd, empty);
}

int hf3fs_io_entries(const struct hf3fs_ior *ior) { return hf3fs::fuse::IoRing::ioRingEntries(ior->iov.size); }

int hf3fs_prep_io(struct hf3fs_ior *ior,
                  const struct hf3fs_iov *iov,
                  bool read,
                  void *ptr,
                  int fd,
                  size_t off,
                  uint64_t len,
                  void *userdata) {
  tryInitHf3fs();

  auto p = (uint8_t *)ptr;
  if (!ior || !ior->iorh || read != ior->for_read || !iov || len == 0 || !iov->base || p < iov->base ||
      len > iov->size || static_cast<size_t>(p - iov->base) > iov->size - len || fd == INT_MIN) {
    return -EINVAL;
  }
  auto afd = abs(fd);
  if (afd >= (int)regfds.size()) {
    return -EINVAL;
  }

  XLOGF(DBG, "iov {} base {} size {}", (void *)iov, (void *)iov->base, iov->size);

  auto regfd = regfds[afd].load();
  if (!regfd) {  // fd not registered
    return -EBADF;
  }

  int status = regfd->status;
  if ((read && (status & O_ACCMODE) == O_WRONLY) || (!read && (status & O_ACCMODE) == O_RDONLY)) {
    return -EACCES;
  }

  auto &iorh = *(Hf3fsIorHandle *)ior->iorh;
  auto &ring = *iorh.ior;

  auto idx = ring.slots.alloc();
  if (!idx) {  // ring is full
    return -EAGAIN;
  }

  auto &args = ring.ringSection[*idx];
  memcpy(args.bufId, iov->id, sizeof(iov->id));
  args.bufOff = p - iov->base;
  args.fileIid = regfd->iid.u64();
  args.fileOff = off;
  args.ioLen = len;
  args.userdata = userdata;
  args.setSubmit(false);

  XLOGF(DBG, "sqe head before add {} to add {}", ring.sqeHead.load(), *idx);

  {
    auto strictBatch = ring.flags & HF3FS_IOR_STRICT_BATCH;
    auto res = strictBatch ? ring.addSqeOnly(*idx, userdata, iorh.submitted) : ring.addSqe(*idx, userdata);
    if (!res) {
      // Out-of-order completions can free args before the oldest job retires SQEs.
      ring.slots.dealloc(*idx);
      return -EAGAIN;
    }
    // only strict batch mode reads this counter; in non-strict mode nothing resets
    // it, so keeping it would overflow eventually
    if (strictBatch) {
      iorh.submitted++;
    }
  }

  XLOGF(DBG,
        "sqe head after add {} added {}",
        ring.sqeHead.load(),
        ring.sqeSection[(ring.sqeHead.load() - 1 + ring.entries) % ring.entries].index);

  hf3fs::Uuid id;
  memcpy(id.data, ior->iov.id, sizeof(id.data));
  XLOGF(DBG, "added sqe to job");

  for (int i = 0; i < 4; ++i) {
    XLOGF(DBG, "sqe #{} {}", i, ring.sqeSection[i].index);
  }

  return *idx;
}

int hf3fs_submit_ios(const struct hf3fs_ior *ior) {
  tryInitHf3fs();

  if (!ior || !ior->iorh) {
    return -EINVAL;
  }

  auto &iorh = *(Hf3fsIorHandle *)ior->iorh;

  auto &ring = *iorh.ior;
  for (int i = 0; i < 4; ++i) {
    XLOGF(DBG, "sqe #{} {} {}", i, ring.sqeSection[i].index, (void *)&ring.sqeSection[i]);
  }

  if (ring.flags & HF3FS_IOR_STRICT_BATCH) {
    // submit(0) would re-mark a stale sqe whose slot may have been reused
    if (iorh.submitted > 0) {
      ring.submit(iorh.submitted);
    }
    // only strict batches count their IOs, other rings may be submitted from several threads
    iorh.submitted = 0;
  }
  ringDoorbell(iorh);

  return 0;
}

int hf3fs_ior_get_fd(const struct hf3fs_ior *ior) {
  tryInitHf3fs();
  if (!ior || !ior->iorh) return -EINVAL;
  if (memcmp(ior->iov.id, hf3fs::Uuid::zero().data, sizeof(ior->iov.id)) == 0) return -EOPNOTSUPP;
  auto &handle = *(Hf3fsIorHandle *)ior->iorh;
  if (handle.pollFd.fd() >= 0) return handle.pollFd.fd();
  auto path = fmt::format("{}/3fs-virt/iovs/poll-ior", ior->mount_point);
  int fd = open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
  if (fd < 0) return errno == ENOENT ? -EOPNOTSUPP : -errno;
  folly::File file(fd, true);
  hf3fs::lib::fuse::Hf3fsIoctlIorPollArg arg;
  memcpy(arg.id, ior->iov.id, sizeof(arg.id));
  if (ioctl(fd, hf3fs::lib::fuse::HF3FS_IOC_IOR_POLL, &arg) < 0) return -errno;
  handle.pollFd = std::move(file);
  return fd;
}

int hf3fs_wait_for_ios(const struct hf3fs_ior *ior,
                       struct hf3fs_cqe *cqes,
                       int cqec,
                       int min_results,
                       const struct timespec *abs_timeout) {
  tryInitHf3fs();

  if (cqec <= 0 || !ior || !ior->iorh) {
    return -EINVAL;
  }

  if (min_results > cqec) {
    min_results = cqec;
  }

  auto &iorh = *(Hf3fsIorHandle *)ior->iorh;
  auto &ring = *iorh.ior;

  int filled = 0;
  do {
    auto done = ring.cqeCount();
    if (done) {
      done = std::min(done, cqec - filled);
      for (auto i = 0; i < done; ++i) {
        auto t = ring.cqeTail.load();
        if (t == ring.cqeHead.load()) {  // empty, drained by another consumer?
          break;
        }
        const auto &cqe = ring.cqeSection[t];

        XLOGF(DBG, "filled {} t {} idx {} res {}", filled, t, cqe.index, cqe.result);

        // first record the info in curr cqe tail, if we inc first, the info may be overwritten
        cqes[filled].index = cqe.index;
        cqes[filled].result = cqe.result;
        cqes[filled].userdata = cqe.userdata;

        // then we inc the tail, to make sure we're the only one taking it as output
        if (!ring.cqeTail.compare_exchange_strong(
                t,
                (t + 1) % ring.entries)) {  // another thread is also popping out cqe, we'll yield
          break;
        }

        // if we own the cqe, we can add it to our output
        // if inc'ing cqe tail failed in the prev step, discard the recorded cqe info by not inc'ing filled
        ++filled;
        ring.slots.dealloc(cqe.index);
      }

      // post sem to signal the available slots in cqe section
      // do NOT call hf3fs_submit_ios() here: in strict batch mode it would publish
      // sqes prepped but not yet submitted by another thread, and race on iorh.submitted
      ringDoorbell(iorh);
      continue;
    }

    if (filled >= min_results) {  // no more immediate results and we've got enough
      return filled;
    }

    struct timespec start;
    if (clock_gettime(CLOCK_REALTIME, &start) < 0) {
      continue;
    }
    auto ts = start;

    if (abs_timeout &&
        (abs_timeout->tv_sec < ts.tv_sec ||
         (abs_timeout->tv_sec == ts.tv_sec && abs_timeout->tv_nsec <= ts.tv_nsec))) {  // already timed out
      return filled;
    }

    auto nsec = ts.tv_nsec + 1000000;  // 1 ms
    ts.tv_nsec = nsec % 1000000000;
    ts.tv_sec = ts.tv_sec + nsec / 1000000000;
    if (abs_timeout && ts.tv_sec >= abs_timeout->tv_sec) {
      ts.tv_sec = abs_timeout->tv_sec;
      ts.tv_nsec = std::min(ts.tv_nsec, abs_timeout->tv_nsec);
    }

    // wait for cqe sem, don't care if it succeeds, times out, or even fails
    // we check the cqe section again in any case
    sem_timedwait(ring.cqeSem.get(), &ts);
  } while (filled < cqec);

  // FUSE notifies once per batch; pass the notification on if our output filled before the CQ emptied.
  if (ring.cqeCount() > 0) {
    int pending = 0;
    if (sem_getvalue(ring.cqeSem.get(), &pending) == 0 && pending <= 0) {
      sem_post(ring.cqeSem.get());
    }
  }

  return filled;
}

int hf3fs_hardlink(const char *target, const char *link_name) {
  tryInitHf3fs();

  int fd = open(target, O_RDONLY);
  if (fd == -1) {
    return errno;
  }
  SCOPE_EXIT { close(fd); };
  std::filesystem::path link_path(link_name);
  hf3fs::lib::fuse::Hf3fsIoctlHardlinkArg arg;
  struct stat buf;
  auto res = stat(link_path.parent_path().c_str(), &buf);
  if (res != 0) {
    return errno;
  }
  arg.ino = buf.st_ino;
  auto linkName = link_path.filename().string();
  if (linkName.size() >= sizeof(arg.str)) {
    return ENAMETOOLONG;
  }
  memcpy(arg.str, linkName.c_str(), linkName.size() + 1);
  res = ioctl(fd, hf3fs::lib::fuse::HF3FS_IOC_HARDLINK, &arg);
  if (res != 0) {
    return errno;
  }
  return 0;
}

int hf3fs_punchhole(int fd, int n, const size_t *start, const size_t *end, size_t flags) {
  tryInitHf3fs();

  if (n < 0 || n > HF3FS_IOCTL_PUNCH_HOLE_MAX) {
    return EINVAL;
  }
  hf3fs::lib::fuse::Hf3fsIoctlPunchHoleArg arg;
  arg.n = n;
  arg.flags = flags;
  for (int i = 0; i < n; i++) {
    arg.start[i] = start[i];
    arg.end[i] = end[i];
  }
  auto res = ioctl(fd, hf3fs::lib::fuse::HF3FS_IOC_PUNCH_HOLE, &arg);
  if (res != 0) {
    return errno;
  }
  return 0;
}
