#pragma once

#ifdef __cplusplus
extern "C" {
#endif

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#include <time.h>

struct timespec;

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
  int priority;
  int timeout;
  uint64_t flags;
};

struct hf3fs_cqe {
  int32_t index;
  int32_t reserved;
  int64_t result;
  const void *userdata;
};

// 1 for yes, 0 for no
bool hf3fs_is_hf3fs(int fd);

// returns length of the mount point + 1 if it is a valid path on an hf3fs instance
// return -1 if it is not a valid path on an hf3fs instance
// if the returned size is larger than the size in args,
// the passed-in hf3fs_mount_point buffer is not long enough
int hf3fs_extract_mount_point(char *hf3fs_mount_point, int size, const char *path);

// 0 for success, -errno for error
// iov ptr itself should be allocated by caller, it could be on either stack or heap
// the pointer hf3fs_mount_point will be copied into the corresponding field in hf3fs_iov
// it should not be too long
// numa: NUMA node hint for host memory allocation
//   >= 0: allocate on specified NUMA node
//   < 0: no NUMA binding (e.g., -1)
// For CUDA device memory (GDR), use hf3fs_iov_register() instead.
int hf3fs_iovcreate(struct hf3fs_iov *iov, const char *hf3fs_mount_point, size_t size, size_t block_size, int numa);
int hf3fs_iovopen(struct hf3fs_iov *iov,
                  const uint8_t id[16],
                  const char *hf3fs_mount_point,
                  size_t size,
                  size_t block_size,
                  int numa);
// Unlinks host shared memory backing the IOV (no-op for registered CUDA device IOVs).
void hf3fs_iovunlink(struct hf3fs_iov *iov);
// iov ptr itself will not be freed.
// For CUDA device IOVs registered via hf3fs_iov_register(), transparently calls hf3fs_iov_unregister().
void hf3fs_iovdestroy(struct hf3fs_iov *iov);

// the iovalloc is actually creating a shm and symlink into a virtual dir in hf3fs
// so the user may want to wrap an already registered shm (for any reason)
// iov ptr itself should be allocated by caller
// the wrapped iov cannot be destroyed by hf3fs_iovdestroy()
// the underlying base ptr should not be unmapped when the iov (or its corresponding ior) is still being used
// For CUDA device memory (GDR), use hf3fs_iov_register() instead.
int hf3fs_iovwrap(struct hf3fs_iov *iov,
                  void *base,
                  const uint8_t id[16],
                  const char *hf3fs_mount_point,
                  size_t size,
                  size_t block_size,
                  int numa);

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
int hf3fs_iorcreate4(struct hf3fs_ior *ior,
                     const char *hf3fs_mount_point,
                     int entries,
                     bool for_read,
                     int io_depth,
                     int timeout,
                     int numa,
                     uint64_t flags);

// ior ptr itself will not be freed
void hf3fs_iordestroy(struct hf3fs_ior *ior);

// <= 0 for io-preppable file handle, errno for error
// fd has to be registered before used in hf3fs_prep_io()
// registered fds should not be closed, and even if it's closed, the old inode will still be used to prep io
// also, if a registered fd is closed, and a new fd with the same integer value is to be registered
// the registration will fail with an EINVAL
int hf3fs_reg_fd(int fd, uint64_t flags);
void hf3fs_dereg_fd(int fd);

// report max number of entries in the ioring
int hf3fs_io_entries(const struct hf3fs_ior *ior);

// >= 0 for io index, -errno for error
// this functioon is *NOT* thread safe!!!!!
// do not prepare io in the same ioring from different threads
// or the batches may be mixed and things may get ugly for *YOU*
// with such assumption, we don't waste time for the thread-safety
int hf3fs_prep_io(const struct hf3fs_ior *ior,
                  const struct hf3fs_iov *iov,
                  bool read,
                  void *ptr,
                  int fd,
                  size_t off,
                  uint64_t len,
                  const void *userdata);
// 0 for success, -errno for error
int hf3fs_submit_ios(const struct hf3fs_ior *ior);
// >= 0 for result count, -errno for error, may return fewer than ready, call again to make sure
int hf3fs_wait_for_ios(const struct hf3fs_ior *ior,
                       struct hf3fs_cqe *cqes,
                       int cqec,
                       int min_results,
                       const struct timespec *abs_timeout);

int hf3fs_hardlink(const char *target, const char *link_name);
int hf3fs_punchhole(int fd, int n, const size_t *start, const size_t *end, size_t flags);

// -----------------------------------------------------------------------------
// GPU Direct RDMA (GDR) via Linux DMA-BUF
//
// Synchronization contract:
// - Reads: 3FS guarantees GPU HBM visibility by the time hf3fs_wait_for_ios()
//   returns the CQE (no user GPU synchronization is needed before consuming
//   read data on any CUDA stream).
// - Writes: the caller MUST synchronize its producer CUDA stream
//   (e.g., cudaStreamSynchronize() or cudaEventSynchronize()) before calling
//   hf3fs_prep_io() / hf3fs_submit_ios().
// -----------------------------------------------------------------------------

enum hf3fs_mem_type {
  HF3FS_MEM_HOST = 0,
  HF3FS_MEM_CUDA = 1,
};

#define HF3FS_IOV_REG_ALLOW_RELAXED_ORDERING (1ULL << 0)

struct hf3fs_iov_reg_opts {
  uint32_t struct_size;
  uint32_t mem_type;
  uint64_t flags;
  const char *mount_point;
  void *ptr;
  size_t size;
};

struct hf3fs_gdr_caps {
  uint32_t struct_size;
  bool supported;
  uint32_t alignment;
  uint32_t affine_nic_count;
  uint64_t max_reg_bytes;
};

// Probes end-to-end DMA-BUF GDR capability for cuda_device_id on hf3fs_mount_point
// without creating a CUDA context.
// Caller must set out_caps->struct_size = sizeof(*out_caps).
// Returns 0 on success (check out_caps->supported), or -errno on error.
int hf3fs_gdr_probe(const char *hf3fs_mount_point, int cuda_device_id, struct hf3fs_gdr_caps *out_caps);

// Registers externally owned CUDA device memory (supports cudaMalloc, CUDA VMM /
// PyTorch expandable_segments, and sub-allocations) via Linux dma-buf FD over UDS.
// Caller must set opts->struct_size = sizeof(*opts) and opts->mem_type = HF3FS_MEM_CUDA.
// Managed memory (Unified Memory) is rejected with -EINVAL.
// Never falls back to host memory; auto-generates iov->id on success.
// Returns 0 on success, or -errno on error.
int hf3fs_iov_register(struct hf3fs_iov *iov, const struct hf3fs_iov_reg_opts *opts);

// Unregisters a CUDA device IOV from FUSE, waits synchronously for all in-flight
// I/Os to drain and ibv_dereg_mr() to complete before returning 0, after which
// the caller may safely cudaFree() the underlying allocation.
// hf3fs_iovdestroy() also transparently unregisters registered device IOVs.
// Returns 0 on success, or -errno on error.
int hf3fs_iov_unregister(struct hf3fs_iov *iov);

// Returns HF3FS_MEM_CUDA for a registered CUDA device IOV, or HF3FS_MEM_HOST otherwise.
enum hf3fs_mem_type hf3fs_iov_mem_type(const struct hf3fs_iov *iov);

#ifdef __cplusplus
}
#endif
