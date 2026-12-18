#pragma once

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>
#include <sys/types.h>

#define HF3FS_SUPER_MAGIC 0x8f3f5fff  // hf3fs fff

typedef void *hf3fs_iov_handle;

// for data src/dst when writing to/reading from hf3fs storage
// also as the base buffer for ior
// however, if you already has a shared buffer, skip hf3fs_iovwrap() and go for hf3fs_iorwrap() directly
struct hf3fs_iov {
  uint8_t *base;
  hf3fs_iov_handle iovh;

  char id[16];
  char mount_point[256];
  size_t size;
  size_t block_size;
  int numa;
};

typedef void *hf3fs_ior_handle;

// for submitting ios to/reaping results from hf3fs fuse
struct hf3fs_ior {
  struct hf3fs_iov iov;
  hf3fs_ior_handle iorh;

  char mount_point[256];
  bool for_read;
  // io_depth > 0 to make the io worker to process io_depth ios each time
  // say when reading exactly one sample batch for training
  // == 0 to process all the prepared ios ASAP
  // notice that hf3fs_submit_ios() is just a last resort hint to the io worker
  // which may process prepared ios before they're submitted so long as it discovers them
  //  < 0 means to process ios ASAP but not more than -io_depth ios each time
  // in case there are too many ios to finish in a reasonable time
  int io_depth;
  int priority;  // no longer used, see hf3fs_iorcreate2()
  int timeout;
  uint64_t flags;
};

struct hf3fs_cqe {
  int32_t index;
  int32_t reserved;
  int64_t result;
  void *userdata;
};

// 1 for yes, 0 for no
bool hf3fs_is_hf3fs(int fd);

// returns length of the mount point + 1 if it is a valid path on an hf3fs instance
// return -1 if it is not a valid path on an hf3fs instance
// if the returned size is larger than the size in args,
// the passed-in hf3fs_mount_pooint buffer is not long enough
int hf3fs_extract_mount_point(char *hf3fs_mount_point, int size, const char *path);

// 0 for success, -errno for error
// iov ptr itself should be allocated by caller, it could be on either stack or heap
// the pointer hf3fs_mount_point will be copied into the corresponding field in hf3fs_iov
// it should not be too long
// without a shm_path, the buffer is a memfd registered by file descriptor when the
// mount's daemon takes that (3fs-virt/iovs/features lists "fd-reg"), and a file in
// /dev/shm otherwise; HF3FS_USRBIO_FD_REG=0 always uses /dev/shm. io rings follow
// the same choice.
int hf3fs_iovcreate(struct hf3fs_iov *iov, const char *hf3fs_mount_point, size_t size, size_t block_size, int numa);
int hf3fs_iovcreate2(struct hf3fs_iov *iov,
                     const char *hf3fs_mount_point,
                     size_t size,
                     size_t block_size,
                     int numa,
                     const char *shm_path);
// -EOPNOTSUPP for an iov registered by file descriptor: it has no file to open
int hf3fs_iovopen(struct hf3fs_iov *iov,
                  const uint8_t id[16],
                  const char *hf3fs_mount_point,
                  size_t size,
                  size_t block_size,
                  int numa);
// unlink the shm owned by an iov created by hf3fs_iovcreate*(). never call this
// on a shared handle returned by hf3fs_iovshare(): a shared handle owns no shm;
// use hf3fs_iovunshare() instead.
void hf3fs_iovunlink(struct hf3fs_iov *iov);
// iov ptr itself will not be freed
void hf3fs_iovdestroy(struct hf3fs_iov *iov);

// the iovalloc is actually creating a shm and symlink into a virtual dir in hf3fs
// so the user may want to wrap an already registered shm (for any reason)
// iov ptr itself should be allocated by caller
// the wrapped iov cannot be destroyed by hf3fs_iovdestroy()
// the underlying base ptr should not be unmapped when the iov (or its corresponding ior) is still being used
int hf3fs_iovwrap(struct hf3fs_iov *iov,
                  void *base,
                  const uint8_t id[16],
                  const char *hf3fs_mount_point,
                  size_t size,
                  size_t block_size,
                  int numa);

// share an already-registered iov's buffer with another hf3fs mount.
// the target mount's FUSE daemon maps and registers the same shm file, so the
// same buffer can be used for usrbio I/O on both mounts (each mount keeps its
// own ior; the ring is not shared).
//
// the source iov must come from hf3fs_iovcreate*() or hf3fs_iovopen(): a wrapped
// iov has no known shm path and returns -EINVAL. ior->iov is rejected as well
// (-EINVAL): an io ring registration and a data iov have different semantics,
// and the ring is never shared. passing the same handle as both `iov` and `src`
// is rejected too, because building the shared handle would overwrite the source.
// an iov created by hf3fs_iovcreate2() with a custom shm_path is not supported
// as a share source yet (its owner shm path cannot be reconstructed reliably).
// an iov registered by file descriptor can only be shared with a mount that
// takes registrations by file descriptor too, -EOPNOTSUPP otherwise.
//
// `iov` is filled as a wrapped handle (hf3fs_iovwrap): it does not own the shm,
// so it must not be passed to hf3fs_iovdestroy(), and after
// hf3fs_iovunshare() it needs no destroy call at all - dropping the struct is
// enough. only the source iov owns the shm: keep src (and its buffer) alive
// while the shared handle is in use and call hf3fs_iovunshare() when the shared
// handle is no longer used.
//
// sharing with the iov's own mount returns -EINVAL. two mounts are the same
// daemon when the target path equals the source mount point or when both
// <mount>/3fs-virt/iovs directories report the same device id (the iovs dirs,
// not the mount point directories, identify the daemon: hf3fs_extract_mount_point()
// can return the local parent of a separately bind-mounted 3fs-virt). if either
// iovs dir cannot be stat'ed the check falls back to the path comparison.
// sharing the same iov to the same target mount again fails with -EEXIST, which
// comes from the registration symlink already existing (the mount already has
// the '.s' entry); a caller treating -EEXIST as success must not unshare the
// registration unless it knows it created it.
//
// upgrade order: daemon first, then library (roll back in reverse). an old
// daemon silently ignores the '.s' suffix: single-process sharing still works,
// cross-process sharing is unsafe.
//
// the share registration is a symlink under <target>/3fs-virt/iovs with a '.s'
// suffix; removing it never unlinks the owner's shm file. the daemon sweeps
// registrations by pid when the process exits, so call hf3fs_iovshare() from the
// long-lived process that owns src. forking is safe before the process has
// opened the target mount's iovs dir; a child forked after that inherits the
// handle and its own share registrations may not be swept under the child pid.
//
// both mounts must be hf3fs FUSE mounts. registration permission checks are the
// same as for hf3fs_iovcreate*() and happen in the daemon at registration time.
//
// returns 0 for success, -errno for error
int hf3fs_iovshare(struct hf3fs_iov *iov, const struct hf3fs_iov *src, const char *hf3fs_mount_point);

// remove an iov registration previously created by hf3fs_iovshare() from
// `hf3fs_mount_point`. only the '<uuid>[.b<size>].s' share registration is
// removed; the shared memory itself is left untouched, so the owner iov keeps
// working. either the shared handle returned by hf3fs_iovshare() or the source
// iov it was shared from (same uuid and block size) may be passed.
// on success only a shared handle is cleared (it owns no shm, so unshare is its
// only cleanup call and hf3fs_iovdestroy() must not be called on it); an owner
// handle passed as the source iov is left untouched and remains valid until
// hf3fs_iovdestroy(). -ENOENT if the mount has no such share registration: never
// shared there, already unshared, or an unrelated iov; in that case the handle
// is left untouched.
// returns 0 for success, -errno for error
int hf3fs_iovunshare(struct hf3fs_iov *iov, const char *hf3fs_mount_point);

// calculate required memory size with wanted entries
// the calculated size can be used to create the underlying iov
size_t hf3fs_ior_size(int entries);

// ior ptr itself should be allocated by caller, on either stack or heap
int hf3fs_iorcreate(struct hf3fs_ior *ior,
                    const char *hf3fs_mount_point,
                    int entries,
                    bool for_read,
                    int io_depth,
                    int numa);
// `priority` is ignored: rings are no longer prioritized against each other. the
// parameter stays in hf3fs_iorcreate2(), hf3fs_iorcreate3() and hf3fs_iorwrap() for
// source and binary compatibility
int hf3fs_iorcreate2(struct hf3fs_ior *ior,
                     const char *hf3fs_mount_point,
                     int entries,
                     bool for_read,
                     int io_depth,
                     int priority,
                     int numa);
int hf3fs_iorcreate3(struct hf3fs_ior *ior,
                     const char *hf3fs_mount_point,
                     int entries,
                     bool for_read,
                     int io_depth,
                     int priority,
                     int timeout,
                     int numa);

#define HF3FS_IOR_ALLOW_READ_UNCOMMITTED 1
#define HF3FS_IOR_FORBID_READ_HOLES 2
#define HF3FS_IOR_STRICT_BATCH 4
int hf3fs_iorcreate4(struct hf3fs_ior *ior,
                     const char *hf3fs_mount_point,
                     int entries,
                     bool for_read,
                     int io_depth,
                     int timeout,
                     int numa,
                     uint64_t flags);

int hf3fs_iorcreate5(struct hf3fs_ior *ior,
                     const char *hf3fs_mount_point,
                     int entries,
                     bool for_read,
                     int numa,
                     uint64_t flags);

// ior ptr itself will not be freed
void hf3fs_iordestroy(struct hf3fs_ior *ior);

// reg_fd registers only the fd itself, it does not dup it
// the caller must keep the fd open while using it, and must dereg it before closing it,
// otherwise a later fd with the same integer value will fail to register with an EINVAL
//
// this flag names that mode, which is the default now. libraries older than this default dup
// the fd unless the flag is set, so a caller that may load one of them should keep passing it
#define HF3FS_REG_FD_NO_DUPFD 1
// the legacy dup mode, for callers that depend on it: reg_fd also dup()s the fd, keeps the
// duplicate until hf3fs_dereg_fd() and returns it negated, as a second handle for
// hf3fs_prep_io(). the duplicate is owned by the library: it takes a slot in the fd table and
// keeps the file open after the caller closes fd. new code should not use it.
// HF3FS_REG_FD_NO_DUPFD wins when both are set, as it does in libraries without this flag
#define HF3FS_REG_FD_DUPFD 2

// 0 for success (-dupfd with HF3FS_REG_FD_DUPFD), errno for error
// fd has to be registered before used in hf3fs_prep_io()
// registered fds should not be closed, and even if it's closed, the old inode will still be used to prep io
// (a daemon with usrbio_enforce_access fails such io once the user no longer holds the file open)
// also, if a registered fd is closed, and a new fd with the same integer value is to be registered
// the registration will fail with an EINVAL
int hf3fs_reg_fd(int fd, uint64_t flags);
void hf3fs_dereg_fd(int fd);

// report max number of entries in the ioring
int hf3fs_io_entries(const struct hf3fs_ior *ior);

// >= 0 for io index, -errno for error
// -EAGAIN means temporary ring capacity exhaustion; this call prepared no IO.
// Submit any already prepared IOs, collect completions, and retry.
// Threads of one process may prepare and submit IOs in the same ioring concurrently, unless it
// was created with HF3FS_IOR_STRICT_BATCH: the IOs of a strict batch must be prepared and
// submitted by one thread, or the batches get mixed. hf3fs_wait_for_ios() may run in another
// thread in both modes.
// Libraries older than this comment do not serialize hf3fs_prep_io(); a caller that may load
// one of them still has to. Processes sharing one ioring always have to.
int hf3fs_prep_io(struct hf3fs_ior *ior,
                  const struct hf3fs_iov *iov,
                  bool read,
                  void *ptr,
                  int fd,
                  size_t off,
                  uint64_t len,
                  void *userdata);
// 0 for success, -errno for error
int hf3fs_submit_ios(const struct hf3fs_ior *ior);
// Return an IOR-owned poll/epoll completion fd, or -errno (requires a supporting FUSE daemon
// and a shared-ring UUID in ior->iov.id, normally established by hf3fs_iorcreate*()).
// Repeated calls return the same fd. Do not read, write or close it; iordestroy closes it.
// Call from the completion thread, without concurrent get_fd/wait/destroy on this IOR.
// POLLIN means CQEs are available; reap with wait_for_ios(..., min_results=0, ...).
int hf3fs_ior_get_fd(const struct hf3fs_ior *ior);

// >= 0 for result count, -errno for error, may return fewer than ready, call again to make sure
int hf3fs_wait_for_ios(const struct hf3fs_ior *ior,
                       struct hf3fs_cqe *cqes,
                       int cqec,
                       int min_results,
                       const struct timespec *abs_timeout);

int hf3fs_hardlink(const char *target, const char *link_name);
int hf3fs_punchhole(int fd, int n, const size_t *start, const size_t *end, size_t flags);
#ifdef __cplusplus
}
#endif
