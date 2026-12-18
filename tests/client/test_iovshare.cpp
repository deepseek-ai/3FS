// Manual integration test for hf3fs_iovshare(): one shm buffer registered on
// two 3FS mounts, usrbio I/O on both sides.
//
// usage: test_iovshare <file-on-mount-A> <file-on-mount-B> [--fork-lifecycle]
//
// Both file arguments must already exist: the program resolves each mount point
// with hf3fs_extract_mount_point(), which canonicalises the path and throws if it
// is missing. tests/fuse/run.sh pre-creates them; when running manually, `touch`
// the files first. The program truncates them itself afterwards.
//
// The program:
//   0. checks the hf3fs_iovshare()/hf3fs_iovunshare() contract: self-share,
//      wrapped-handle rejection, iov == src and ior->iov rejection, the
//      '<uuid>.s' registration symlink,
//      repeat share (-EEXIST), unshare through the shared handle and through the
//      owner handle, and repeat unshare (-ENOENT); skipped with --fork-lifecycle
//   1. creates an iov on mount A and shares it to mount B (hf3fs_iovshare)
//   2. writes a pattern to A with POSIX, reads A into the iov with usrbio,
//      writes the iov to B with usrbio, then verifies B with POSIX
//   3. reverses the direction (B -> iov -> A) and verifies A
//
// Exit code 0 means the contract checks passed and both directions produced
// byte-identical data.

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <iostream>
#include <string>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

#include "common/utils/Uuid.h"
#include "lib/api/hf3fs_fuse_io.h"

namespace {

constexpr size_t kIoSize = 4ULL << 20;  // 4 MiB, 3FS page aligned

void fillPattern(std::vector<uint8_t> &buf, uint8_t seed) {
  for (size_t i = 0; i < buf.size(); ++i) {
    buf[i] = static_cast<uint8_t>(seed + (i * 131) % 251);
  }
}

bool posixWrite(int fd, const std::vector<uint8_t> &buf) {
  size_t off = 0;
  while (off < buf.size()) {
    auto n = pwrite(fd, buf.data() + off, buf.size() - off, off);
    if (n <= 0) {
      return false;
    }
    off += static_cast<size_t>(n);
  }
  return fsync(fd) == 0;
}

bool posixRead(int fd, std::vector<uint8_t> &buf) {
  size_t off = 0;
  while (off < buf.size()) {
    auto n = pread(fd, buf.data() + off, buf.size() - off, off);
    if (n <= 0) {
      return false;
    }
    off += static_cast<size_t>(n);
  }
  return true;
}

// usrbio data I/O bypasses the kernel page cache, so after a usrbio write a
// POSIX read may still be served from a stale cached page of an earlier POSIX
// access to the same file. Drop the cached pages before verifying by POSIX.
void dropPageCache(int fd) { (void)posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED); }

bool usrbioIo(struct hf3fs_ior &ior, struct hf3fs_iov &iov, bool read, int fd, size_t len, void *userdata) {
  auto res = hf3fs_prep_io(&ior, &iov, read, iov.base, fd, 0, len, userdata);
  if (res < 0) {
    std::cerr << "prep_io failed: " << res << std::endl;
    return false;
  }
  res = hf3fs_submit_ios(&ior);
  if (res < 0) {
    std::cerr << "submit_ios failed: " << res << std::endl;
    return false;
  }
  struct hf3fs_cqe cqe {};
  res = hf3fs_wait_for_ios(&ior, &cqe, 1, 1, nullptr);
  if (res < 1) {
    std::cerr << "wait_for_ios failed: " << res << std::endl;
    return false;
  }
  if (cqe.result != static_cast<int64_t>(len)) {
    std::cerr << "io result mismatch, got " << cqe.result << ", want " << len << std::endl;
    return false;
  }
  return true;
}

int makeRing(struct hf3fs_ior &ior, const char *mp, bool forRead) {
  auto res = hf3fs_iorcreate(&ior, mp, 64, forRead, 0, -1);
  if (res < 0) {
    std::cerr << "iorcreate(" << mp << ", read=" << forRead << ") failed: " << res << std::endl;
  }
  return res;
}

int openRegFile(const char *path, bool truncate) {
  int flags = O_RDWR | O_CREAT | (truncate ? O_TRUNC : 0);
  auto fd = ::open(path, flags, 0644);
  if (fd < 0) {
    std::cerr << "open(" << path << ") failed: " << errno << std::endl;
    return -1;
  }
  auto res = hf3fs_reg_fd(fd, HF3FS_REG_FD_NO_DUPFD);
  if (res < 0) {
    std::cerr << "reg_fd(" << path << ") failed: " << res << std::endl;
    close(fd);
    return -1;
  }
  return fd;
}

int makeFile(const char *path) { return openRegFile(path, true); }

// a registered fd must be deregistered before close (see hf3fs_reg_fd)
void closeRegFd(int fd) {
  if (fd < 0) {
    return;
  }
  hf3fs_dereg_fd(fd);
  close(fd);
}

// count registrations in <mount>/3fs-virt/iovs whose name starts with uuidHex
int countUuidRegs(const char *mount, const char *uuidHex) {
  std::string dir = std::string(mount) + "/3fs-virt/iovs";
  DIR *d = opendir(dir.c_str());
  if (!d) {
    std::cerr << "opendir(" << dir << ") failed: " << errno << std::endl;
    return -1;
  }
  int n = 0;
  auto ulen = std::strlen(uuidHex);
  while (auto *e = readdir(d)) {
    if (std::strncmp(e->d_name, uuidHex, ulen) == 0) {
      ++n;
    }
  }
  closedir(d);
  return n;
}

// readlink() a registration under <mount>/3fs-virt/iovs; errno is preserved on
// failure so the caller can tell ENOENT from other errors
bool readLinkTarget(const std::string &path, std::string &target) {
  char buf[4096];
  auto n = ::readlink(path.c_str(), buf, sizeof(buf));
  if (n < 0) {
    return false;
  }
  target.assign(buf, static_cast<size_t>(n));
  return true;
}

// The two-way I/O flow below cannot check the rejection and cleanup rules of
// hf3fs_iovshare() without breaking its own state, so check them first on the
// owner iov. Every check leaves the owner iov untouched and removes the
// throwaway share registration before returning; a failure here exits non-zero
// before any real I/O runs.
int runShareContractChecks(struct hf3fs_iov &iovA, const char *mpA, const char *mpB) {
  hf3fs::Uuid uuid;
  std::memcpy(uuid.data, iovA.id, sizeof(uuid.data));
  auto hex = uuid.toHexString();
  std::string ownerLink = std::string(mpA) + "/3fs-virt/iovs/" + hex;
  std::string shareLink = std::string(mpB) + "/3fs-virt/iovs/" + hex + ".s";

  // self-share must be rejected
  struct hf3fs_iov self {};
  auto res = hf3fs_iovshare(&self, &iovA, mpA);
  if (res != -EINVAL) {
    std::cerr << "contract: iovshare to the source mount returned " << res << ", want -EINVAL" << std::endl;
    return 1;
  }
  // the same mount reached through a different path spelling must be rejected as
  // well; the path string differs, so this exercises the iovs-dir st_dev check
  std::string alias = std::string(mpA) + "/";
  struct hf3fs_iov aliasShare {};
  res = hf3fs_iovshare(&aliasShare, &iovA, alias.c_str());
  if (res != -EINVAL) {
    std::cerr << "contract: iovshare through an alias of the source mount returned " << res << ", want -EINVAL"
              << std::endl;
    // if the rejection regressed, the call may have created a '.s' registration
    // on the source mount; unshare it before failing so the test leaks nothing
    hf3fs_iovunshare(&aliasShare, alias.c_str());
    return 1;
  }

  // the same handle as output and source must be rejected before it can
  // overwrite the owner handle
  struct hf3fs_iov selfAlias = iovA;
  res = hf3fs_iovshare(&selfAlias, &selfAlias, mpB);
  if (res != -EINVAL) {
    std::cerr << "contract: iovshare with iov == src returned " << res << ", want -EINVAL" << std::endl;
    return 1;
  }
  if (selfAlias.iovh != iovA.iovh || selfAlias.base != iovA.base ||
      std::memcmp(selfAlias.id, iovA.id, sizeof(iovA.id)) != 0) {
    std::cerr << "contract: rejected iov == src modified the source handle" << std::endl;
    return 1;
  }

  // an io ring's data iov cannot be shared: rings are never shared
  struct hf3fs_ior ring {};
  if (makeRing(ring, mpA, false) < 0) {
    std::cerr << "contract: cannot create an io ring for the ring-share check" << std::endl;
    return 1;
  }
  struct hf3fs_iov ringShare {};
  res = hf3fs_iovshare(&ringShare, &ring.iov, mpB);
  hf3fs_iordestroy(&ring);
  if (res != -EINVAL) {
    std::cerr << "contract: iovshare of ior->iov returned " << res << ", want -EINVAL" << std::endl;
    return 1;
  }

  // a wrapped handle has no shm registration and cannot be shared. wrapping the
  // owner buffer is enough here: it only builds the handle, no I/O is done.
  struct hf3fs_iov wrapped {};
  res = hf3fs_iovwrap(&wrapped,
                      iovA.base,
                      reinterpret_cast<const uint8_t *>(iovA.id),
                      mpA,
                      iovA.size,
                      iovA.block_size,
                      -1);
  if (res < 0) {
    std::cerr << "contract: iovwrap failed: " << res << std::endl;
    return 1;
  }
  struct hf3fs_iov wrappedShare {};
  res = hf3fs_iovshare(&wrappedShare, &wrapped, mpB);
  if (res != -EINVAL) {
    std::cerr << "contract: iovshare of a wrapped iov returned " << res << ", want -EINVAL" << std::endl;
    return 1;
  }

  // the share registration is '<uuid>.s' and points at the owner's shm
  struct hf3fs_iov shared {};
  res = hf3fs_iovshare(&shared, &iovA, mpB);
  if (res < 0) {
    std::cerr << "contract: iovshare failed: " << res << std::endl;
    return 1;
  }
  std::string ownerTarget, shareTarget;
  if (!readLinkTarget(ownerLink, ownerTarget)) {
    std::cerr << "contract: readlink(" << ownerLink << ") failed: " << errno << std::endl;
    hf3fs_iovunshare(&shared, mpB);
    return 1;
  }
  if (!readLinkTarget(shareLink, shareTarget)) {
    std::cerr << "contract: readlink(" << shareLink << ") failed: " << errno << std::endl;
    hf3fs_iovunshare(&shared, mpB);
    return 1;
  }
  if (ownerTarget != shareTarget) {
    std::cerr << "contract: share registration points to '" << shareTarget << "', want '" << ownerTarget << "'"
              << std::endl;
    hf3fs_iovunshare(&shared, mpB);
    return 1;
  }
  if (shared.base != iovA.base) {
    std::cerr << "contract: shared base differs from the owner base" << std::endl;
    hf3fs_iovunshare(&shared, mpB);
    return 1;
  }
  // the two readlink checks above are the registration check: the owner link and
  // the '.s' share link both exist and point at the same shm. do not depend on a
  // readdir count here, its cache can report a stale directory.

  // sharing the same iov to the same mount twice is not allowed
  struct hf3fs_iov again {};
  res = hf3fs_iovshare(&again, &iovA, mpB);
  if (res != -EEXIST) {
    std::cerr << "contract: second iovshare to the same mount returned " << res << ", want -EEXIST" << std::endl;
    hf3fs_iovunshare(&shared, mpB);
    return 1;
  }

  // unshare through the shared handle removes only the share registration; the
  // owner link must survive
  res = hf3fs_iovunshare(&shared, mpB);
  if (res != 0) {
    std::cerr << "contract: iovunshare failed: " << res << std::endl;
    return 1;
  }
  std::string gone;
  errno = 0;
  if (readLinkTarget(shareLink, gone) || errno != ENOENT) {
    std::cerr << "contract: share registration is still reachable after unshare" << std::endl;
    return 1;
  }
  if (!readLinkTarget(ownerLink, gone)) {
    std::cerr << "contract: owner registration disappeared after unshare: " << errno << std::endl;
    return 1;
  }

  // the owner handle may also be passed to unshare: it removes the '.s'
  // registration but must not clear the owner handle, which stays usable
  struct hf3fs_iov shared2 {};
  res = hf3fs_iovshare(&shared2, &iovA, mpB);
  if (res < 0) {
    std::cerr << "contract: second iovshare failed: " << res << std::endl;
    return 1;
  }
  res = hf3fs_iovunshare(&iovA, mpB);
  if (res != 0) {
    std::cerr << "contract: iovunshare through the owner handle returned " << res << ", want 0" << std::endl;
    hf3fs_iovunshare(&shared2, mpB);
    return 1;
  }
  if (iovA.iovh == nullptr || iovA.base == nullptr || std::memcmp(iovA.id, uuid.data, sizeof(iovA.id)) != 0) {
    std::cerr << "contract: unshare through the owner handle cleared the owner handle" << std::endl;
    return 1;
  }
  errno = 0;
  if (readLinkTarget(shareLink, gone) || errno != ENOENT) {
    std::cerr << "contract: share registration is still reachable after owner-handle unshare" << std::endl;
    return 1;
  }
  if (!readLinkTarget(ownerLink, gone)) {
    std::cerr << "contract: owner registration disappeared after owner-handle unshare: " << errno << std::endl;
    return 1;
  }
  // the owner iov must still be registered with a working shm: reopen it from
  // mount A (the caller's I/O checks below also keep using iovA itself)
  struct hf3fs_iov reopened {};
  res = hf3fs_iovopen(&reopened, reinterpret_cast<const uint8_t *>(iovA.id), mpA, iovA.size, iovA.block_size, -1);
  if (res < 0 || reopened.base == nullptr) {
    std::cerr << "contract: owner iov cannot be reopened after owner-handle unshare: " << res << std::endl;
    return 1;
  }
  // deliberately not destroyed: hf3fs_iovdestroy() also removes the owner
  // registration symlink, which iovA still needs below; the mapping is released
  // when the test process exits

  // a second unshare through the shared handle (already cleared) has nothing to
  // remove
  res = hf3fs_iovunshare(&shared, mpB);
  if (res != -ENOENT) {
    std::cerr << "contract: second iovunshare returned " << res << ", want -ENOENT" << std::endl;
    return 1;
  }

  std::cout << "iovshare contract checks: PASS" << std::endl;
  return 0;
}

// child process: open the owner's iov from mount A (cross-process), share it to
// mount B and write a pattern through the shared buffer
int childShareAndWrite(const struct hf3fs_iov &ownerIov, const char *mpA, const char *mpB, const char *fileB) {
  struct hf3fs_iov src {};
  auto res =
      hf3fs_iovopen(&src, reinterpret_cast<const uint8_t *>(ownerIov.id), mpA, ownerIov.size, ownerIov.block_size, -1);
  if (res < 0) {
    std::cerr << "child: iovopen failed " << res << std::endl;
    return 10;
  }
  struct hf3fs_iov shared {};
  res = hf3fs_iovshare(&shared, &src, mpB);
  if (res < 0) {
    std::cerr << "child: iovshare failed " << res << std::endl;
    return 11;
  }
  auto fd = makeFile(fileB);
  if (fd < 0) {
    return 12;
  }
  struct hf3fs_ior ior {};
  if (makeRing(ior, mpB, false) < 0) {
    closeRegFd(fd);
    return 13;
  }
  std::vector<uint8_t> pattern(kIoSize);
  fillPattern(pattern, 33);
  std::memcpy(shared.base, pattern.data(), kIoSize);
  if (!usrbioIo(ior, shared, false, fd, kIoSize, reinterpret_cast<void *>(0x31))) {
    hf3fs_iordestroy(&ior);
    closeRegFd(fd);
    return 14;
  }
  hf3fs_iordestroy(&ior);
  closeRegFd(fd);
  std::cout << "child: write through shared buffer to mount B done" << std::endl;
  std::cout.flush();
  return 0;
}

// owner survives the sharer: the sharer's share registration must be dropped
// without unlinking the shm, so the owner can share again afterwards
int runForkLifecycle(const struct hf3fs_iov &iovA, const char *mpA, const char *mpB, const char *fileB) {
  hf3fs::Uuid uuid;
  std::memcpy(uuid.data, iovA.id, sizeof(uuid.data));
  auto hex = uuid.toHexString();

  auto before = countUuidRegs(mpB, hex.c_str());
  std::cout << "fork lifecycle: registrations on B before = " << before << std::endl;
  if (before != 0) {
    std::cerr << "unexpected pre-existing share registration on B" << std::endl;
    return 1;
  }

  pid_t pid = fork();
  if (pid == 0) {
    auto rc = childShareAndWrite(iovA, mpA, mpB, fileB);
    std::fflush(nullptr);
    _exit(rc);
  }
  if (pid < 0) {
    std::cerr << "fork failed: " << errno << std::endl;
    return 1;
  }
  int status = 0;
  waitpid(pid, &status, 0);
  if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
    std::cerr << "sharer child failed, rc=" << (WIFEXITED(status) ? WEXITSTATUS(status) : -1) << std::endl;
    return 1;
  }
  // the daemon's releasedir cleanup is asynchronous: retry the re-share itself
  // instead of polling the directory listing. the listing may be served from a
  // stale FUSE readdir cache (it can report 0 entries while the link still
  // exists), whereas -EEXIST from symlink() is authoritative.
  constexpr int kSweepTimeoutMs = 5000;
  constexpr int kSweepIntervalMs = 10;
  struct hf3fs_iov iovB2 {};
  int res = -EEXIST;
  for (int waited = 0;; waited += kSweepIntervalMs) {
    res = hf3fs_iovshare(&iovB2, &iovA, mpB);
    if (res != -EEXIST || waited >= kSweepTimeoutMs) {
      break;
    }
    usleep(kSweepIntervalMs * 1000);
  }
  if (res < 0) {
    std::cerr << "owner re-share after sharer exit failed: " << res << std::endl;
    return 1;
  }

  // the owner's own registration must still be there
  std::string ownerLink = std::string(mpA) + "/3fs-virt/iovs/" + hex;
  std::string ownerTarget;
  if (!readLinkTarget(ownerLink, ownerTarget)) {
    std::cerr << "owner registration on A is missing: readlink(" << ownerLink << ") failed: " << errno << std::endl;
    return 1;
  }

  // verify the data written by the child through the shared buffer
  auto fdB = openRegFile(fileB, false);
  if (fdB < 0) {
    return 1;
  }
  std::vector<uint8_t> verify(kIoSize), expect(kIoSize);
  fillPattern(expect, 33);
  dropPageCache(fdB);
  auto ok = posixRead(fdB, verify) && std::memcmp(verify.data(), expect.data(), kIoSize) == 0;
  closeRegFd(fdB);
  if (!ok) {
    std::cerr << "cross-process write through the shared buffer did not land" << std::endl;
    return 1;
  }
  std::cout << "fork lifecycle: cross-process write via shared buffer: PASS" << std::endl;

  // the owner re-share above already proved that the sharer's cleanup dropped
  // only the registration and left the shm in place (an unlinked shm would fail
  // with ENOENT, not succeed).
  auto fdB2 = makeFile(fileB);
  if (fdB2 < 0) {
    hf3fs_iovunshare(&iovB2, mpB);
    return 1;
  }
  struct hf3fs_ior ior {};
  if (makeRing(ior, mpB, false) < 0) {
    closeRegFd(fdB2);
    hf3fs_iovunshare(&iovB2, mpB);
    return 1;
  }
  std::vector<uint8_t> pattern(kIoSize);
  fillPattern(pattern, 77);
  std::memcpy(iovB2.base, pattern.data(), kIoSize);
  ok = usrbioIo(ior, iovB2, false, fdB2, kIoSize, reinterpret_cast<void *>(0x41));
  hf3fs_iordestroy(&ior);
  if (!ok) {
    closeRegFd(fdB2);
    hf3fs_iovunshare(&iovB2, mpB);
    return 1;
  }
  std::vector<uint8_t> verify2(kIoSize);
  dropPageCache(fdB2);
  ok = posixRead(fdB2, verify2) && std::memcmp(verify2.data(), pattern.data(), kIoSize) == 0;
  closeRegFd(fdB2);
  hf3fs_iovunshare(&iovB2, mpB);
  if (!ok) {
    std::cerr << "verify after owner re-share failed" << std::endl;
    return 1;
  }
  std::cout << "fork lifecycle: owner re-share + IO after sharer exit: PASS" << std::endl;
  return 0;
}

}  // namespace

int main(int argc, char **argv) {
  bool forkMode = (argc == 4 && std::strcmp(argv[3], "--fork-lifecycle") == 0);
  if (argc < 3 || argc > 4 || (argc == 4 && !forkMode)) {
    std::cerr << "usage: " << argv[0] << " <file-on-mount-A> <file-on-mount-B> [--fork-lifecycle]" << std::endl;
    return 2;
  }

  char mpA[4096] = {};
  char mpB[4096] = {};
  if (hf3fs_extract_mount_point(mpA, sizeof(mpA), argv[1]) < 0 ||
      hf3fs_extract_mount_point(mpB, sizeof(mpB), argv[2]) < 0) {
    std::cerr << "failed to extract mount points from arguments" << std::endl;
    return 2;
  }
  std::cout << "mount A: " << mpA << "\nmount B: " << mpB << std::endl;
  if (strcmp(mpA, mpB) == 0) {
    std::cerr << "the two files must be on different mounts" << std::endl;
    return 2;
  }

  struct hf3fs_iov iovA {};
  struct hf3fs_iov iovB {};
  struct hf3fs_ior iorReadA {
  }, iorWriteA{}, iorReadB{}, iorWriteB{};
  int fdA = -1, fdB = -1;
  int rc = 1;
  bool shared = false;

  std::vector<uint8_t> pattern(kIoSize), verify(kIoSize);

  auto res = hf3fs_iovcreate(&iovA, mpA, kIoSize, 0, -1);
  if (res < 0) {
    std::cerr << "iovcreate failed: " << res << std::endl;
    return 1;
  }
  std::cout << "created iovA on mount A, size " << iovA.size << std::endl;

  if (forkMode) {
    if (runForkLifecycle(iovA, mpA, mpB, argv[2]) == 0) {
      rc = 0;
    }
    goto cleanup;
  }

  // rejection/cleanup rules first, on a temporary share registration, so a
  // regression in the API fails here instead of confusing the I/O checks below.
  // the fork-mode branch returns before this: sharing happens in the child before
  // the parent opens the target mount's iovs directory, so each process owns the
  // iovs-dir handle its registrations belong to. the fork lifecycle case does not
  // need these owner-only contract checks.
  if (runShareContractChecks(iovA, mpA, mpB) != 0) {
    goto cleanup;
  }

  res = hf3fs_iovshare(&iovB, &iovA, mpB);
  if (res < 0) {
    std::cerr << "iovshare failed: " << res << std::endl;
    goto cleanup;
  }
  shared = true;
  std::cout << "shared iov to mount B, base " << static_cast<void *>(iovB.base) << std::endl;
  if (iovB.base != iovA.base) {
    std::cerr << "unexpected: shared iov base differs from source base" << std::endl;
    goto cleanup;
  }

  if (makeRing(iorReadA, mpA, true) < 0 || makeRing(iorWriteA, mpA, false) < 0 || makeRing(iorReadB, mpB, true) < 0 ||
      makeRing(iorWriteB, mpB, false) < 0) {
    goto cleanup;
  }

  fdA = makeFile(argv[1]);
  fdB = makeFile(argv[2]);
  if (fdA < 0 || fdB < 0) {
    goto cleanup;
  }

  // direction 1: POSIX write A -> usrbio read A -> usrbio write B -> POSIX verify B
  fillPattern(pattern, 7);
  if (!posixWrite(fdA, pattern)) {
    std::cerr << "posix write A failed" << std::endl;
    goto cleanup;
  }
  if (!usrbioIo(iorReadA, iovA, true, fdA, kIoSize, reinterpret_cast<void *>(0x11))) {
    std::cerr << "usrbio read A failed" << std::endl;
    goto cleanup;
  }
  if (std::memcmp(iovA.base, pattern.data(), kIoSize) != 0) {
    std::cerr << "buffer mismatch after usrbio read A" << std::endl;
    goto cleanup;
  }
  if (!usrbioIo(iorWriteB, iovB, false, fdB, kIoSize, reinterpret_cast<void *>(0x12))) {
    std::cerr << "usrbio write B failed" << std::endl;
    goto cleanup;
  }
  dropPageCache(fdB);
  if (!posixRead(fdB, verify) || std::memcmp(verify.data(), pattern.data(), kIoSize) != 0) {
    std::cerr << "verify B after shared write failed" << std::endl;
    goto cleanup;
  }
  std::cout << "direction A -> buffer -> B: PASS" << std::endl;

  // direction 2: POSIX write B -> usrbio read B -> usrbio write A -> POSIX verify A
  fillPattern(pattern, 99);
  if (!posixWrite(fdB, pattern)) {
    std::cerr << "posix write B failed" << std::endl;
    goto cleanup;
  }
  if (!usrbioIo(iorReadB, iovB, true, fdB, kIoSize, reinterpret_cast<void *>(0x21))) {
    std::cerr << "usrbio read B failed" << std::endl;
    goto cleanup;
  }
  if (std::memcmp(iovB.base, pattern.data(), kIoSize) != 0) {
    std::cerr << "buffer mismatch after usrbio read B" << std::endl;
    goto cleanup;
  }
  if (!usrbioIo(iorWriteA, iovA, false, fdA, kIoSize, reinterpret_cast<void *>(0x22))) {
    std::cerr << "usrbio write A failed" << std::endl;
    goto cleanup;
  }
  dropPageCache(fdA);
  if (!posixRead(fdA, verify) || std::memcmp(verify.data(), pattern.data(), kIoSize) != 0) {
    std::cerr << "verify A after shared write failed" << std::endl;
    goto cleanup;
  }
  std::cout << "direction B -> buffer -> A: PASS" << std::endl;

  rc = 0;

cleanup:
  if (shared) {
    res = hf3fs_iovunshare(&iovB, mpB);
    if (res < 0) {
      std::cerr << "iovunshare failed: " << res << std::endl;
      if (rc == 0) {
        rc = 1;
      }
    }
  }
  if (iovA.iovh) {
    hf3fs_iovdestroy(&iovA);
  }
  if (iorReadA.iorh) hf3fs_iordestroy(&iorReadA);
  if (iorWriteA.iorh) hf3fs_iordestroy(&iorWriteA);
  if (iorReadB.iorh) hf3fs_iordestroy(&iorReadB);
  if (iorWriteB.iorh) hf3fs_iordestroy(&iorWriteB);
  closeRegFd(fdA);
  closeRegFd(fdB);

  std::cout << (rc == 0 ? "RESULT: PASS" : "RESULT: FAIL") << std::endl;
  return rc;
}
