#pragma once

#include <asm-generic/ioctl.h>
#include <cassert>
#include <cstdint>
#include <linux/limits.h>
#include <sys/ioctl.h>
#include <sys/types.h>

namespace hf3fs::lib::fuse {

#define HF3FS_IOCTYPE_ID 'h'
#define HF3FS_IOCTL_PUNCH_HOLE_MAX 1000

struct Hf3fsIoctlIorPollArg {
  uint8_t id[16];
};

struct Hf3fsIoctlGetMountNameArg {
  char str[32];
};

struct Hf3fsIoctlHardlinkArg {
  ino_t ino;
  char str[NAME_MAX];
};

struct Hf3fsIoctlPunchHoleArg {
  int n;
  size_t flags;
  size_t start[HF3FS_IOCTL_PUNCH_HOLE_MAX];
  size_t end[HF3FS_IOCTL_PUNCH_HOLE_MAX];
};

struct Hf3fsIoctlMove {
  uint64_t srcParent;
  char srcName[NAME_MAX + 1];
  uint64_t dstParent;
  char dstName[NAME_MAX + 1];
  bool moveToTrash;
};

struct Hf3fsIoctlRemove {
  uint64_t parent;
  char name[NAME_MAX + 1];
  bool recursive;
};

// Transport for the server-registered Meta JSON operations (capabilities, chown).
// Ordinary FUSE ioctl copies _IOC_SIZE(cmd) bytes in BOTH directions. Capacity
// includes the NUL terminator and is chosen per call. Zero capacity submits the
// request staged by write() on /3fs-virt/meta-json; responses then use read().
// Native and compat callers share this pointer-free byte ABI.
inline constexpr size_t kMetaJsonIoctlMaxCapacity = _IOC_SIZEMASK;

// Per-open blob put policy, shared by dup/fork. Select before the first write or
// fsync and check ioctl success before writing (old daemons reject the command).
// AUTO zero-write close publishes an empty blob without sealing or freezing the
// policy; switching to Manual then controls only the subsequent replacement.
// Manual commits only on fsync/fdatasync; an uncommitted owner's close aborts.
// Same-process dup early close also aborts. A close that abandons a manual put
// succeeds; it does not mean the blob was published. Global sync is not a commit.
enum class BlobCommitMode : uint32_t { Auto = 0, Manual = 1 };

// HF3FS_IOC_CREATE_BLOB_DIR carries a variable-length **JSON** document instead of a
// fixed struct, so ioctl callers must re-encode its 14-bit size field (bits 16..29)
// to the actual payload byte length on every call and match commands with
// isHf3fsIocCreateBlobDir() (the size field varies and cannot be part of a `switch`).
//
// JSON schema (all keys optional except "name"):
//   "name"          leaf directory name (required, no '/', <= NAME_MAX bytes)
//   "perm"          directory mode (octal int), default 0755
//   "chunkSize"     explicit layout, see below
//   "stripeSize"    explicit layout, see below
//   "chainTableId"  explicit layout, see below
//
// The three layout keys are a unit: when all are absent (or 0) the new directory
// inherits the parent directory's layout; otherwise all three must be present and
// non-zero - partial specification has no sane default and is rejected with EINVAL.
// The chains are assigned at creation and stay immutable for the directory's lifetime.

enum {
  HF3FS_IOC_GET_MOUNT_NAME = _IOR(HF3FS_IOCTYPE_ID, 0, Hf3fsIoctlGetMountNameArg),
  HF3FS_IOC_GET_PATH_OFFSET = _IOR(HF3FS_IOCTYPE_ID, 1, uint32_t),
  HF3FS_IOC_GET_MAGIC_NUM = _IOR(HF3FS_IOCTYPE_ID, 2, uint32_t),
  HF3FS_IOC_GET_IOCTL_VERSION = _IOR(HF3FS_IOCTYPE_ID, 3, uint32_t),

  HF3FS_IOC_RECURSIVE_RM = _IOR(HF3FS_IOCTYPE_ID, 10, uint32_t),
  HF3FS_IOC_FSYNC = _IOR(HF3FS_IOCTYPE_ID, 11, uint32_t),
  HF3FS_IOC_HARDLINK = _IOW(HF3FS_IOCTYPE_ID, 12, Hf3fsIoctlHardlinkArg),
  HF3FS_IOC_PUNCH_HOLE = _IOW(HF3FS_IOCTYPE_ID, 13, Hf3fsIoctlPunchHoleArg),
  HF3FS_IOC_MOVE = _IOW(HF3FS_IOCTYPE_ID, 14, Hf3fsIoctlMove),
  HF3FS_IOC_REMOVE = _IOW(HF3FS_IOCTYPE_ID, 15, Hf3fsIoctlRemove),
  // The static size (1 byte) is only a placeholder: the payload is a variable-length
  // JSON document, so the size field must be re-encoded to the actual length at the
  // call site. Match with isHf3fsIocCreateBlobDir(), never switch on this constant.
  HF3FS_IOC_CREATE_BLOB_DIR = _IOW(HF3FS_IOCTYPE_ID, 16, uint8_t),
  // Input is a native-endian uint32_t (BlobCommitMode), no output.
  HF3FS_IOC_BLOB_SET_COMMIT_MODE = _IOW(HF3FS_IOCTYPE_ID, 17, uint32_t),
  HF3FS_IOC_META_JSON = _IOC(_IOC_READ | _IOC_WRITE, HF3FS_IOCTYPE_ID, 18, 0),
  HF3FS_IOC_IOR_POLL = _IOW(HF3FS_IOCTYPE_ID, 19, Hf3fsIoctlIorPollArg),
  // No payload. Requires a writable ordinary-file FD. Selects a mount-local
  // per-file policy: a fdatasync that confirms the length (the mount's
  // fdatasync_update_length) asks Meta whether lazy EOF can be used.
  // Full sync may clear the remote flag; it does not revoke this local policy.
  HF3FS_IOC_ENABLE_LAZY_EOF = _IO(HF3FS_IOCTYPE_ID, 20),
};

// Match the JSON command family independently of its caller-selected capacity.
static inline constexpr bool isHf3fsIocMetaJson(unsigned int cmd) {
  constexpr unsigned int sizeMask = _IOC_SIZEMASK << _IOC_SIZESHIFT;
  return (cmd & ~sizeMask) == HF3FS_IOC_META_JSON;
}

// Zero is reserved for command-file submission. A nonzero buffer holds input
// and output JSON strings, each including its terminating NUL. Invalid sizes
// return an unrecognized command (0), never wrap into a zero-capacity submit.
static inline constexpr unsigned int hf3fsIocMetaJsonCmd(size_t capacity) {
  if (capacity > kMetaJsonIoctlMaxCapacity) return 0;
  return HF3FS_IOC_META_JSON | (static_cast<unsigned int>(capacity) << _IOC_SIZESHIFT);
}

// The ioctl size field is set to the JSON byte length on each call, so the full
// command value is not a compile-time constant. Match the command while ignoring
// that field.
static inline bool isHf3fsIocCreateBlobDir(unsigned int cmd) {
  constexpr unsigned int kSizeMask = (_IOC_SIZEMASK << _IOC_SIZESHIFT);
  return (cmd & ~kSizeMask) == (HF3FS_IOC_CREATE_BLOB_DIR & ~kSizeMask);
}

// Build the command for a JSON payload of `len` bytes (python/C callers). The size
// field is 14 bits (_IOC_SIZEMASK = 16383): a larger `len` would overflow into the
// direction bits and produce a command that matches nothing (opaque ENOTTY), so it
// is rejected here. Real payloads (a name plus a few integer keys) stay far below.
static inline unsigned int hf3fsIocCreateBlobDirCmd(size_t len) {
  assert(len <= _IOC_SIZEMASK);
  return (HF3FS_IOC_CREATE_BLOB_DIR & ~(_IOC_SIZEMASK << _IOC_SIZESHIFT)) |
         ((unsigned int)(len & _IOC_SIZEMASK) << _IOC_SIZESHIFT);
}

}  // namespace hf3fs::lib::fuse
