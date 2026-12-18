#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

// Batched synchronous read/write on files under a 3FS fuse mount, backed by a
// thread pool of usrbio (iov/ior) workers. Ship with libhf3fs_api_shared.so;
// link with -lhf3fs_api_shared, no other 3FS libraries are needed.
//
// Constructing the pool initializes the process-wide hf3fs logging once
// (level from env HF3FS_HL_FUSE_IO_LIB_LOG, default WARN).
namespace hf3fs::high_level_fuse_io {

struct Config {
  std::string hf3fs_mount_point;
  int num_threads = 16;  // worker threads, each owns a private iov + read/write ior pair
  int queue_capacity = 2048;
  size_t iov_size = 32 << 20;  // per-worker shm buffer; iocbs larger than this fall back to pread/pwrite
  int ior_entries = 1024;      // io ring depth, caps the batch size submitted at once
  int numa = -1;
};

struct Iocb {
  size_t offset = 0;
  uint64_t nbytes = 0;
  void *buf = nullptr;  // must stay valid until the read/write call returns
  int fd = -1;          // must be under the mount point and registered via reg_fd
};

class Client {
 public:
  Client();
  ~Client();

  Client(const Client &) = delete;
  Client &operator=(const Client &) = delete;

  Client(Client &&) noexcept;
  Client &operator=(Client &&) noexcept;

  // Returns 0 on success, -errno on failure. Must succeed before any other call.
  int init(Config config);

  // Blocks until the whole batch completes; one result per iocb, bytes
  // transferred (>= 0) or a negative error code. Each call is handled by a
  // single worker (intra-batch parallelism comes from the io ring); issue
  // concurrent calls from multiple threads to use more workers. Thread-safe.
  std::vector<int64_t> read(const std::vector<Iocb> &iocbs);
  std::vector<int64_t> write(const std::vector<Iocb> &iocbs);

  // Register a 3FS fd before using it in iocbs. Returns 0 or a negative error code.
  int reg_fd(int fd);
  void dereg_fd(int fd);

 private:
  class Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace hf3fs::high_level_fuse_io
