#include "common/net/NodeSharedConcurrency.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <fcntl.h>
#include <folly/ScopeGuard.h>
#include <sys/file.h>
#include <sys/random.h>
#include <sys/sem.h>
#include <sys/stat.h>
#include <unistd.h>

#include "common/net/NodeSharedPermissions.h"

namespace hf3fs::net {
namespace {

constexpr short kCapacity = 4096;
constexpr uint32_t kFormat = 0x33465301;
constexpr char kFilename[] = "hf3fs_rdma_concurrency_v1";
constexpr int32_t kInactive = -1;
constexpr int32_t kCreating = -2;

// Persist the random key before creating anything in the kernel. Even if the creator is
// killed between semget and initialization, the next opener can find the same set.
struct Record {
  uint32_t format;
  key_t key;
  int32_t semid;
  uint32_t reserved;
  uint64_t cookie;
  uint64_t fileDevice;
  uint64_t fileInode;
};

// sem[0] is capacity minus in-flight. The other semaphores identify this particular
// rendezvous file. All values, including the cookie, are initialized in one atomic semop.
constexpr size_t kSemaphoreCount = 6;
constexpr unsigned short kSignature = 0x3346;
using Values = std::array<unsigned short, kSemaphoreCount>;

auto osError(const char *op, int error = errno) {
  return makeError(StatusCode::kOSError, fmt::format("RDMA concurrency {} failed (errno {})", op, error));
}

Result<Record> readRecord(int fd, bool first, const struct stat &info) {
  if (!S_ISREG(info.st_mode) || info.st_size > static_cast<off_t>(sizeof(Record))) {
    return makeError(StatusCode::kInvalidConfig, "invalid RDMA concurrency rendezvous file");
  }
  Record record{};
  ssize_t size = TEMP_FAILURE_RETRY(pread(fd, &record, sizeof(record), 0));
  if (size < 0) {
    return osError("read rendezvous file");
  }
  if (size == sizeof(record)) {
    if (record.format != kFormat || record.key == IPC_PRIVATE || record.fileDevice != info.st_dev ||
        record.fileInode != info.st_ino || record.semid < kCreating) {
      return makeError(StatusCode::kInvalidConfig, "invalid RDMA concurrency rendezvous record");
    }
    return record;
  }
  if (!first) {
    return makeError(StatusCode::kInvalidConfig, "incomplete active RDMA concurrency file");
  }

  // A short record can only be an interrupted first write. No semaphore is created until
  // the entire record has been written. Never replace a complete record during reattach.
  record.format = kFormat;
  record.fileDevice = info.st_dev;
  record.fileInode = info.st_ino;
  record.semid = kInactive;
  do {
    if (TEMP_FAILURE_RETRY(getrandom(&record.cookie, sizeof(record.cookie), 0)) != sizeof(record.cookie)) {
      return osError("getrandom");
    }
    record.key = static_cast<key_t>(record.cookie & 0x7fffffff);
    if (record.key != IPC_PRIVATE && semget(record.key, 0, 0) == -1) {
      if (errno == ENOENT) {
        break;
      }
      if (errno != EACCES) {
        return osError("probe IPC key");
      }
    }
  } while (true);
  if (TEMP_FAILURE_RETRY(pwrite(fd, &record, sizeof(record), 0)) != sizeof(record)) {
    return osError("write rendezvous file");
  }
  return record;
}

Values initialValues(const Record &record) {
  Values values{kCapacity, kSignature};
  uint64_t cookie = record.cookie;
  for (size_t i = 2; i < values.size(); ++i) {
    values[i] = cookie & 0x7fff;
    cookie >>= 15;
  }
  return values;
}

union Semun {
  semid_ds *buf;
  unsigned short *array;
};

Result<Void> saveId(int fd, int32_t id) {
  if (TEMP_FAILURE_RETRY(pwrite(fd, &id, sizeof(id), offsetof(Record, semid))) != sizeof(id)) {
    return osError("journal semaphore identity");
  }
  return Void{};
}

Result<int> openSet(int fd, Record record, bool first, bool rootOwnedRecord) {
  int id = semget(record.key, 0, 0);
  if (id < 0 && errno == ENOENT && first) {
    // Journal the creation intent before semget. Preserve the old ID until we
    // know its key is vacant, so a recycled key always fails the identity check.
    RETURN_ON_ERROR(saveId(fd, kCreating));
    record.semid = kCreating;
    id = semget(record.key, kSemaphoreCount, IPC_CREAT | IPC_EXCL | kNodeSharedMode);
    if (id < 0 && errno == EEXIST) {
      RETURN_ON_ERROR(saveId(fd, kInactive));
      return makeError(StatusCode::kInvalidConfig, "RDMA concurrency IPC key was claimed by another creator");
    }
  }
  if (id < 0) {
    return osError("semget");
  }
  if (record.semid != id && !(first && record.semid == kCreating)) {
    return makeError(StatusCode::kInvalidConfig, "RDMA concurrency semaphore ID changed");
  }
  semid_ds stat{};
  if (semctl(id, 0, IPC_STAT, Semun{.buf = &stat}) == -1) {
    return osError("IPC_STAT");
  }
  if (stat.sem_nsems != kSemaphoreCount) {
    return makeError(StatusCode::kInvalidConfig, "RDMA concurrency IPC key collides with another semaphore set");
  }

  const auto initial = initialValues(record);
  Values values{};
  if (semctl(id, 0, GETALL, Semun{.array = values.data()}) == -1) {
    return osError("GETALL");
  }
  if (!std::equal(initial.begin() + 1, initial.end(), values.begin() + 1)) {
    if (!first || record.semid != kCreating || stat.sem_otime != 0 || values != Values{}) {
      return makeError(StatusCode::kInvalidConfig, "RDMA concurrency semaphore identity mismatch");
    }

    // Linux initializes new semaphores to zero. A creator killed just after semget leaves
    // a pristine set. Test for zero and stamp the whole set atomically, so this operation
    // never overwrites active admissions or clears the kernel's SEM_UNDO entries.
    std::array<sembuf, kSemaphoreCount * 2> init{};
    for (unsigned short i = 0; i < kSemaphoreCount; ++i) {
      init[i] = {i, 0, IPC_NOWAIT};
      init[i + kSemaphoreCount] = {i, static_cast<short>(initial[i]), IPC_NOWAIT};
    }
    if (TEMP_FAILURE_RETRY(semop(id, init.data(), init.size())) == -1) {
      return osError("initialize semaphore set");
    }
  }
  if (record.semid != id) RETURN_ON_ERROR(saveId(fd, id));
  if (rootOwnedRecord && stat.sem_perm.cuid == 0 &&
      shouldUpgradeNodeSharedPermissions(stat.sem_perm.uid, stat.sem_perm.mode)) {
    stat.sem_perm.mode = kNodeSharedMode;
    if (semctl(id, 0, IPC_SET, Semun{.buf = &stat}) == -1) {
      return osError("upgrade semaphore permissions");
    }
  }
  return id;
}

}  // namespace

Result<std::shared_ptr<NodeSharedConcurrency>> NodeSharedConcurrency::open(const Path &directory) {
  FdWrapper dir(::open(directory.c_str(), O_DIRECTORY | O_RDONLY | O_CLOEXEC));
  if (!dir.valid()) {
    return osError("open directory");
  }
  if (TEMP_FAILURE_RETRY(flock(dir, LOCK_EX)) == -1) {
    return osError("lock directory");
  }
  int directoryFd = dir;
  SCOPE_EXIT { flock(directoryFd, LOCK_UN); };
  constexpr int flags = O_RDWR | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW;
  FdWrapper membership(openat(directoryFd, kFilename, flags | O_CREAT | O_EXCL, kNodeSharedMode));
  if (membership.valid()) {
    // Joining users need write access even if the creator has a restrictive umask.
    if (fchmod(membership, kNodeSharedMode) != 0) {
      return osError("chmod rendezvous file");
    }
  } else if (errno == EEXIST) {
    // Linux protected_regular can reject O_CREAT on another user's file in /dev/shm.
    membership = openat(directoryFd, kFilename, flags);
  }
  if (!membership.valid()) {
    return osError("open rendezvous file");
  }
  bool first = TEMP_FAILURE_RETRY(flock(membership, LOCK_EX | LOCK_NB)) == 0;
  if (!first && errno != EWOULDBLOCK) {
    return osError("check active participants");
  }
  struct stat info {};
  if (fstat(membership, &info) == -1) {
    return osError("stat rendezvous file");
  }
  auto record = readRecord(membership, first, info);
  RETURN_ON_ERROR(record);
  auto id = openSet(membership, *record, first, info.st_uid == 0);
  RETURN_ON_ERROR(id);
  if (shouldUpgradeNodeSharedPermissions(info.st_uid, info.st_mode) && fchmod(membership, kNodeSharedMode) != 0) {
    return osError("upgrade rendezvous permissions");
  }
  if (TEMP_FAILURE_RETRY(flock(membership, LOCK_SH)) == -1) {
    return osError("join semaphore set");
  }
  return std::shared_ptr<NodeSharedConcurrency>(new NodeSharedConcurrency(*id, std::move(dir), std::move(membership)));
}

NodeSharedConcurrency::NodeSharedConcurrency(int semid, FdWrapper directory, FdWrapper membership)
    : semid_(semid),
      pid_(getpid()),
      directory_(std::move(directory)),
      membership_(std::move(membership)) {}

NodeSharedConcurrency::~NodeSharedConcurrency() {
  // fork inherits open file descriptions but does not inherit the parent's SEM_UNDO
  // ledger. Children open their own handle. Do not convert the inherited parent's lock.
  if (getpid() != pid_) {
    return;
  }
  if (auto held = held_.load(std::memory_order_relaxed); held != 0) {
    sembuf release{0, static_cast<short>(held), SEM_UNDO | IPC_NOWAIT};
    if (TEMP_FAILURE_RETRY(semop(semid_, &release, 1)) == -1) {
      XLOGF(ERR, "RDMA concurrency failed to return outstanding permits, errno {}", errno);
    }
  }

  if (TEMP_FAILURE_RETRY(flock(directory_, LOCK_EX)) == -1) {
    XLOGF(ERR, "RDMA concurrency failed to lock directory for cleanup, errno {}", errno);
    return;
  }
  // Serialize departure with both attach and other departures, including when multiple
  // clients live in this process. The last clean closer removes the set. SIGKILL drops
  // membership locks and returns permits; the next opener reuses the journaled set.
  if (TEMP_FAILURE_RETRY(flock(membership_, LOCK_EX | LOCK_NB)) == 0) {
    if (semctl(semid_, 0, IPC_RMID) == -1 && errno != EIDRM && errno != EINVAL) {
      XLOGF(ERR, "RDMA concurrency failed to remove semaphore set {}, errno {}", semid_, errno);
    }
  } else if (errno != EWOULDBLOCK) {
    XLOGF(ERR, "RDMA concurrency failed to check membership, errno {}", errno);
  }
  // Drop membership before unlocking the directory, so the next departing process
  // observes an accurate membership count. Do not unlink the rendezvous inode.
  membership_.close();
  flock(directory_, LOCK_UN);
}

Result<bool> NodeSharedConcurrency::tryAcquire(uint32_t callerLimit) {
  if (getpid() != pid_) {
    return makeError(StatusCode::kInvalidArg, "RDMA concurrency handle inherited across fork");
  }
  if (callerLimit == 0) {
    return false;
  }
  auto limit = std::min<uint32_t>(callerLimit, kCapacity);
  short required = static_cast<short>(kCapacity - limit + 1);
  // Looking at (and restoring) 'required' free slots and then taking one is atomic.
  // Only the final decrement changes the process's undo ledger.
  sembuf ops[] = {{0, static_cast<short>(-required), IPC_NOWAIT},
                  {0, required, IPC_NOWAIT},
                  {0, -1, SEM_UNDO | IPC_NOWAIT}};
  if (TEMP_FAILURE_RETRY(semop(semid_, ops, std::size(ops))) == -1) {
    if (errno == EAGAIN) {
      return false;
    }
    return osError("acquire");
  }
  held_.fetch_add(1, std::memory_order_relaxed);
  return true;
}

Result<Void> NodeSharedConcurrency::release() {
  if (getpid() != pid_) {
    return makeError(StatusCode::kInvalidArg, "RDMA concurrency handle inherited across fork");
  }
  uint32_t held = held_.load(std::memory_order_relaxed);
  do {
    if (held == 0) {
      return makeError(StatusCode::kInvalidArg, "RDMA concurrency handle has no permit to release");
    }
  } while (!held_.compare_exchange_weak(held, held - 1, std::memory_order_relaxed));
  sembuf op{0, 1, SEM_UNDO | IPC_NOWAIT};
  if (TEMP_FAILURE_RETRY(semop(semid_, &op, 1)) == -1) {
    held_.fetch_add(1, std::memory_order_relaxed);
    return osError("release");
  }
  return Void{};
}

}  // namespace hf3fs::net
