#include "common/net/NodeSharedRDMABandwidth.h"

#include <cmath>
#include <fcntl.h>
#include <folly/ScopeGuard.h>
#include <folly/lang/Bits.h>
#include <limits>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>

#include "common/net/NodeSharedPermissions.h"
#include "common/utils/TokenBucketRateLimiter.h"

namespace hf3fs::net {
namespace {

// The mapped ABI contains naturally aligned integers only. Linux's native lock-free
// atomic operations operate on the same physical word at any mapping address.
static_assert(__atomic_always_lock_free(sizeof(uint64_t), nullptr));
constexpr uint64_t kMagic = 0x3346534257303032;  // 3FSBW002

struct Policy {
  uint64_t rate;
  uint64_t burstBits;
  bool operator==(const Policy &) const = default;
};

enum class JoinMode { RequireMatch, FollowPublished };

Result<Policy> makePolicy(uint64_t lineRate, double ratio, double burstSeconds) {
  if (!std::isfinite(ratio) || ratio < 0 || ratio > 1 || !std::isfinite(burstSeconds) || burstSeconds < 0 ||
      burstSeconds > static_cast<double>(std::numeric_limits<int64_t>::max()) / 1e9) {
    return makeError(StatusCode::kInvalidConfig, "invalid shared RDMA bandwidth ratio or burst");
  }
  uint64_t rate = static_cast<uint64_t>(static_cast<long double>(lineRate) * ratio);
  if (ratio > 0 && rate == 0) {
    return makeError(StatusCode::kInvalidConfig, "shared RDMA bandwidth requires a known positive port rate");
  }
  return Policy{rate, folly::bit_cast<uint64_t>(burstSeconds == 0 ? 0.0 : burstSeconds)};
}

Result<Void> lockFile(int fd) {
  while (flock(fd, LOCK_EX) != 0) {
    if (errno != EINTR) {
      return MAKE_ERROR_F(StatusCode::kIOError, "lock shared RDMA bandwidth file: errno {}", errno);
    }
  }
  return Void{};
}

// The exclusive flock serializes joins and policy updates. Each participating open
// file description holds its own read lock, which the kernel also drops on exit.
struct flock membershipLock(short type) {
  struct flock lock {};
  lock.l_type = type;
  lock.l_whence = SEEK_SET;
  lock.l_len = 1;
  return lock;
}

Result<bool> hasOtherParticipants(int fd) {
  auto probe = membershipLock(F_WRLCK);
  if (fcntl(fd, F_OFD_GETLK, &probe) != 0) {
    return MAKE_ERROR_F(StatusCode::kIOError, "query shared RDMA bandwidth membership: errno {}", errno);
  }
  return probe.l_type != F_UNLCK;
}

Result<Void> setMembership(int fd, bool participating) {
  auto lock = membershipLock(participating ? F_RDLCK : F_UNLCK);
  if (fcntl(fd, F_OFD_SETLK, &lock) != 0) {
    return MAKE_ERROR_F(StatusCode::kIOError, "change shared RDMA bandwidth membership: errno {}", errno);
  }
  return Void{};
}

}  // namespace

struct NodeSharedRDMABandwidth::State {
  uint64_t magic;
  uint64_t generation;
  Policy slots[2];
  alignas(64) uint64_t tat;

  // A single store publishes the complete inactive slot. If a writer dies before
  // publication, readers continue using the previous policy. The generation also
  // detects a second update that recycles the slot while a reader is copying it.
  Policy policy() const {
    uint64_t before;
    Policy copy;
    do {
      before = __atomic_load_n(&generation, __ATOMIC_SEQ_CST);
      const auto &slot = slots[before % 2];
      copy.rate = __atomic_load_n(&slot.rate, __ATOMIC_SEQ_CST);
      copy.burstBits = __atomic_load_n(&slot.burstBits, __ATOMIC_SEQ_CST);
    } while (__atomic_load_n(&generation, __ATOMIC_SEQ_CST) != before);
    return copy;
  }

  void publish(const Policy &policy) {
    auto next = __atomic_load_n(&generation, __ATOMIC_SEQ_CST) + 1;
    auto &slot = slots[next % 2];
    __atomic_store_n(&slot.rate, policy.rate, __ATOMIC_SEQ_CST);
    __atomic_store_n(&slot.burstBits, policy.burstBits, __ATOMIC_SEQ_CST);
    __atomic_store_n(&generation, next, __ATOMIC_SEQ_CST);
  }

  Result<bool> join(int fd, const Policy &requested, bool hasParticipants, JoinMode mode) {
    bool differs = policy() != requested;
    bool conflict = differs && hasParticipants;
    if (conflict && mode == JoinMode::RequireMatch) {
      return makeError(StatusCode::kInvalidConfig, "shared RDMA bandwidth policy mismatch");
    }
    RETURN_ON_ERROR(setMembership(fd, true));
    if (differs && !hasParticipants) publish(requested);
    return !conflict;
  }
};

Result<std::unique_ptr<NodeSharedRDMABandwidth>> NodeSharedRDMABandwidth::open(const Path &directory,
                                                                               std::string_view deviceName,
                                                                               uint8_t portNum,
                                                                               uint64_t lineRateBytesPerSec,
                                                                               double ratio,
                                                                               double burstSeconds,
                                                                               bool participate) {
  if (deviceName.empty() || deviceName.find('/') != std::string_view::npos ||
      deviceName.find('\0') != std::string_view::npos || portNum == 0) {
    return makeError(StatusCode::kInvalidConfig, "invalid RDMA device name or port number");
  }
  auto requested = makePolicy(lineRateBytesPerSec, ratio, burstSeconds);
  RETURN_ON_ERROR(requested);
  auto filename = fmt::format("hf3fs_rdma_bandwidth_{}_{}", deviceName, portNum);
  auto path = directory / filename;
  // Serialize creation and fchmod so a concurrent opener never sees the creator's umask.
  FdWrapper dir(::open(directory.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
  if (!dir.valid()) {
    return MAKE_ERROR_F(StatusCode::kIOError, "open shared RDMA bandwidth directory {}: errno {}", directory, errno);
  }
  RETURN_ON_ERROR(lockFile(dir));
  constexpr int flags = O_RDWR | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC;
  FdWrapper fd(openat(dir, filename.c_str(), flags | O_CREAT | O_EXCL, kNodeSharedMode));
  if (fd.valid()) {
    if (fchmod(fd, kNodeSharedMode) != 0) {
      return MAKE_ERROR_F(StatusCode::kIOError, "chmod shared RDMA bandwidth file {}: errno {}", path, errno);
    }
  } else if (errno == EEXIST) {
    // /dev/shm is sticky. Open an existing participant's file using its normal access permissions.
    fd = openat(dir, filename.c_str(), flags);
  }
  if (!fd.valid()) {
    return MAKE_ERROR_F(StatusCode::kIOError, "open shared RDMA bandwidth file {}: errno {}", path, errno);
  }
  const int rawFd = fd;
  RETURN_ON_ERROR(lockFile(rawFd));
  SCOPE_EXIT { flock(rawFd, LOCK_UN); };

  auto hasParticipants = hasOtherParticipants(fd);
  RETURN_ON_ERROR(hasParticipants);
  struct stat info {};
  if (fstat(fd, &info) != 0) {
    return MAKE_ERROR_F(StatusCode::kIOError, "stat shared RDMA bandwidth file {}: errno {}", path, errno);
  }
  bool validSize = info.st_size == sizeof(State) || (info.st_size == 0 && !*hasParticipants);
  if (!S_ISREG(info.st_mode) || !validSize) {
    return MAKE_ERROR_F(StatusCode::kInvalidConfig, "invalid shared RDMA bandwidth file {}", path);
  }
  // Reserve backing storage before first access through mmap. A sparse mapping on
  // a full tmpfs could otherwise SIGBUS when the initializer writes the header.
  if (info.st_size == 0) {
    if (auto error = posix_fallocate(fd, 0, sizeof(State))) {
      return MAKE_ERROR_F(StatusCode::kIOError, "allocate shared RDMA bandwidth file {}: errno {}", path, error);
    }
  }
  auto *state = static_cast<State *>(mmap(nullptr, sizeof(State), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
  if (state == MAP_FAILED) {
    return MAKE_ERROR_F(StatusCode::kIOError, "map shared RDMA bandwidth file {}: errno {}", path, errno);
  }
  auto unmap = folly::makeGuard([&] { munmap(state, sizeof(State)); });
  if (!*hasParticipants && state->magic == 0) {
    // Zero-filled files start with an unlimited policy and no reservations.
    __atomic_store_n(&state->magic, kMagic, __ATOMIC_RELEASE);
  } else if (state->magic != kMagic) {
    return MAKE_ERROR_F(StatusCode::kInvalidConfig, "unknown shared RDMA bandwidth file format {}", path);
  }
  if (shouldUpgradeNodeSharedPermissions(info.st_uid, info.st_mode) && fchmod(fd, kNodeSharedMode) != 0) {
    return MAKE_ERROR_F(StatusCode::kIOError,
                        "upgrade shared RDMA bandwidth file {} permissions: errno {}",
                        path,
                        errno);
  }
  dir.close();
  if (participate) {
    RETURN_ON_ERROR_MSG_WRAP(state->join(fd, *requested, *hasParticipants, JoinMode::RequireMatch),
                             "attach to {}",
                             path);
  }
  auto bucket = std::unique_ptr<NodeSharedRDMABandwidth>(
      new NodeSharedRDMABandwidth(std::move(fd), state, lineRateBytesPerSec, participate));
  unmap.dismiss();
  return bucket;
}

NodeSharedRDMABandwidth::~NodeSharedRDMABandwidth() { munmap(state_, sizeof(State)); }

Result<bool> NodeSharedRDMABandwidth::setParticipating(bool participate, double ratio, double burstSeconds) {
  std::lock_guard guard(updateMutex_);
  if (!participate && !participating_) return true;
  RETURN_ON_ERROR(lockFile(fd_));
  SCOPE_EXIT { flock(fd_, LOCK_UN); };
  if (!participate) {
    RETURN_ON_ERROR(setMembership(fd_, false));
    participating_ = false;
    return true;
  }
  auto requested = makePolicy(lineRateBytesPerSec_, ratio, burstSeconds);
  RETURN_ON_ERROR(requested);
  auto hasParticipants = hasOtherParticipants(fd_);
  RETURN_ON_ERROR(hasParticipants);
  auto joined = state_->join(fd_, *requested, participating_ || *hasParticipants, JoinMode::FollowPublished);
  RETURN_ON_ERROR(joined);
  participating_ = true;
  return *joined;
}

std::optional<Duration> NodeSharedRDMABandwidth::reserve(uint64_t bytes, Duration maxWait) const {
  auto policy = state_->policy();
  if (bytes == 0 || policy.rate == 0) {
    return Duration::zero();
  }
  struct timespec now {};
  if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) {
    return std::nullopt;
  }
  uint64_t nanos = static_cast<uint64_t>(now.tv_sec) * 1'000'000'000 + now.tv_nsec;
  return TokenBucketRateLimiter::reserveWithin(
      bytes,
      policy.rate,
      folly::bit_cast<double>(policy.burstBits),
      maxWait,
      nanos,
      __atomic_load_n(&state_->tat, __ATOMIC_RELAXED),
      [&](uint64_t &tat, uint64_t next) {
        return __atomic_compare_exchange_n(&state_->tat, &tat, next, true, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
      });
}

Result<Void> NodeSharedRDMABandwidth::updatePolicy(double oldRatio,
                                                   double oldBurstSeconds,
                                                   double newRatio,
                                                   double newBurstSeconds) {
  auto oldPolicy = makePolicy(lineRateBytesPerSec_, oldRatio, oldBurstSeconds);
  RETURN_ON_ERROR(oldPolicy);
  auto newPolicy = makePolicy(lineRateBytesPerSec_, newRatio, newBurstSeconds);
  RETURN_ON_ERROR(newPolicy);

  std::lock_guard guard(updateMutex_);
  if (!participating_) {
    return makeError(StatusCode::kInvalidConfig, "dormant shared RDMA bandwidth mapping cannot update policy");
  }
  RETURN_ON_ERROR(lockFile(fd_));
  SCOPE_EXIT { flock(fd_, LOCK_UN); };
  auto published = state_->policy();
  if (published != *newPolicy) {
    if (published != *oldPolicy) {
      return makeError(StatusCode::kInvalidConfig, "conflicting shared RDMA bandwidth policy update");
    }
    state_->publish(*newPolicy);
  }
  return Void{};
}

}  // namespace hf3fs::net
