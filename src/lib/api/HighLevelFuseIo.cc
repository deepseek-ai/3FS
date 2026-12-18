#include "HighLevelFuseIo.h"

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <folly/MPMCQueue.h>
#include <folly/logging/xlog.h>
#include <future>
#include <iostream>
#include <memory>
#include <thread>

#include "common/logging/LogInit.h"
#include "common/utils/RobinHood.h"
#include "lib/api/hf3fs_fuse_io.h"

// this lib may be built against an older platform-distributed hf3fs_fuse_io.h that predates the
// flag; define it locally so the .so always registers without dup'ing the fd. libs whose reg_fd
// predates the flag simply ignore it and dup as before, which is still handled by dereg_fd.
#ifndef HF3FS_REG_FD_NO_DUPFD
#define HF3FS_REG_FD_NO_DUPFD 1
#endif

// same story for the strict batch flag: with it, sqes are only published to the fuse daemon at
// submit time and each submitted batch is processed as one job. environments that predate the
// flag ignore it and fall back to the old per-sqe pickup behavior.
#ifndef HF3FS_IOR_STRICT_BATCH
#define HF3FS_IOR_STRICT_BATCH 4
#endif

namespace {
bool tryInitHf3fs() {
  static auto inited = [] {
    auto v = getenv("HF3FS_HL_FUSE_IO_LIB_LOG");
    hf3fs::logging::tryInitOrDie(v && *v ? v : "WARN");
    return true;
  }();
  return inited;
}

// pread/pwrite may transfer fewer bytes than requested (signal interruption,
// kernel per-call limits) without it being an error. Loop until the request is
// complete, EOF is hit (read), or a real error occurs. Returns bytes
// transferred, or -errno if nothing was transferred, matching the sign
// convention of the usrbio cqe results.
int64_t preadFull(int fd, void *buf, uint64_t nbytes, size_t offset) {
  uint64_t done = 0;
  while (done < nbytes) {
    ssize_t r = ::pread(fd, static_cast<char *>(buf) + done, nbytes - done, offset + done);
    if (r < 0) {
      if (errno == EINTR) {
        continue;
      }
      return done > 0 ? static_cast<int64_t>(done) : -errno;
    }
    if (r == 0) {  // EOF
      break;
    }
    done += r;
  }
  return static_cast<int64_t>(done);
}

int64_t pwriteFull(int fd, const void *buf, uint64_t nbytes, size_t offset) {
  uint64_t done = 0;
  while (done < nbytes) {
    ssize_t r = ::pwrite(fd, static_cast<const char *>(buf) + done, nbytes - done, offset + done);
    if (r < 0) {
      if (errno == EINTR) {
        continue;
      }
      return done > 0 ? static_cast<int64_t>(done) : -errno;
    }
    if (r == 0) {  // should not happen for nbytes > 0; avoid spinning forever
      break;
    }
    done += r;
  }
  return static_cast<int64_t>(done);
}
}  // namespace

namespace hf3fs::high_level_fuse_io {

enum class TaskType {
  READ,
  WRITE,
  STOP,
};

struct Task {
  TaskType type;
  std::vector<Iocb> iocbs;
  std::promise<std::vector<int64_t>> prom;
};

class ThreadPool {
 public:
  ThreadPool(Config config)
      : tasks_(config.queue_capacity) {
    tryInitHf3fs();
    std::vector<std::future<int>> init_futs;
    init_futs.reserve(config.num_threads);
    for (int i = 0; i < config.num_threads; i++) {
      std::promise<int> init_prom;
      init_futs.push_back(init_prom.get_future());
      workers_.emplace_back(
          [this, config, i, prom = std::move(init_prom)]() mutable { worker_loop(i, config, std::move(prom)); });
    }
    for (auto &fut : init_futs) {
      auto err = fut.get();
      if (err < 0 && init_error_ == 0) {
        init_error_ = err;
      }
    }
  }

  // first error encountered while creating per-worker iov/ior resources, 0 if all succeeded
  int init_error() const { return init_error_; }

  ~ThreadPool() {
    for (size_t i = 0; i < workers_.size(); ++i) {
      Task t;
      t.type = TaskType::STOP;
      tasks_.blockingWrite(std::move(t));
    }

    for (auto &t : workers_) {
      if (t.joinable()) {
        t.join();
      }
    }
  }

  ThreadPool(const ThreadPool &) = delete;
  ThreadPool &operator=(const ThreadPool &) = delete;

  std::future<std::vector<int64_t>> submit(TaskType type, const std::vector<Iocb> &iocbs) {
    Task t;
    t.type = type;
    t.iocbs = iocbs;
    auto fut = t.prom.get_future();
    tasks_.blockingWrite(std::move(t));
    return fut;
  }

 private:
  std::vector<std::thread> workers_;
  folly::MPMCQueue<Task> tasks_;
  int init_error_ = 0;

  void worker_loop(int idx, Config config, std::promise<int> init_prom) {
    int init_err = 0;
    bool iov_ok = false, ior_read_ok = false, ior_write_ok = false;

    hf3fs_iov iov;
    int res = hf3fs_iovcreate(&iov, config.hf3fs_mount_point.c_str(), config.iov_size, 0, config.numa);
    if (res < 0) {
      XLOGF(ERR, "Thread {} iovcreate failed with {}", idx, res);
      init_err = res;
    } else {
      iov_ok = true;
    }

    hf3fs_ior ior_read;
    if (init_err == 0) {
      res = hf3fs_iorcreate4(&ior_read,
                             config.hf3fs_mount_point.c_str(),
                             config.ior_entries,
                             true,
                             0,
                             0,
                             config.numa,
                             HF3FS_IOR_STRICT_BATCH);
      if (res < 0) {
        XLOGF(ERR, "Thread {} read iorcreate failed with {}", idx, res);
        init_err = res;
      } else {
        ior_read_ok = true;
      }
    }

    hf3fs_ior ior_write;
    if (init_err == 0) {
      res = hf3fs_iorcreate4(&ior_write,
                             config.hf3fs_mount_point.c_str(),
                             config.ior_entries,
                             false,
                             0,
                             0,
                             config.numa,
                             HF3FS_IOR_STRICT_BATCH);
      if (res < 0) {
        XLOGF(ERR, "Thread {} write iorcreate failed with {}", idx, res);
        init_err = res;
      } else {
        ior_write_ok = true;
      }
    }

    init_prom.set_value(init_err);

    if (init_err != 0) {
      // resources are unusable; fail every task instead of touching uninitialized iov/ior.
      // keep consuming so a racing submit before the pool is torn down cannot hang.
      while (true) {
        Task task;
        tasks_.blockingRead(task);
        if (task.type == TaskType::STOP) {
          break;
        }
        std::vector<int64_t> results(task.iocbs.size(), init_err);
        task.prom.set_value(std::move(results));
      }
      if (ior_read_ok) {
        hf3fs_iordestroy(&ior_read);
      }
      if (ior_write_ok) {
        hf3fs_iordestroy(&ior_write);
      }
      if (iov_ok) {
        hf3fs_iovdestroy(&iov);
      }
      return;
    }

    // batch holds the iocb indices prepped into the ring for the current sub-batch,
    // so that a submit/wait failure can be reported on every affected iocb instead
    // of leaving their results at the zero-initialized value (indistinguishable
    // from a successful 0-byte IO for the caller)
    auto fill_res = [&idx](const std::vector<size_t> &batch,
                           const hf3fs_ior &ior,
                           const hf3fs_iov &iov,
                           Task &task,
                           std::vector<int64_t> &results,
                           const std::vector<int64_t> &offsets) {
      int io_entries = static_cast<int>(batch.size());
      std::vector<hf3fs_cqe> cqes(io_entries);
      auto res = hf3fs_submit_ios(&ior);
      if (res < 0) {
        XLOGF(ERR, "Thread {} hf3fs_submit_ios error with {}", idx, res);
        for (auto i : batch) {
          results[i] = res;
        }
        return;
      }
      res = hf3fs_wait_for_ios(&ior, cqes.data(), io_entries, io_entries, nullptr);
      if (res < 0) {
        XLOGF(ERR, "Thread {} hf3fs_wait_for_ios error with {}", idx, res);
        for (auto i : batch) {
          results[i] = res;
        }
      } else {
        if (res != io_entries) {
          // should not happen with min_results == io_entries and no timeout; report EIO on the
          // iocbs whose cqes are missing instead of aborting the process this lib is linked into
          XLOGF(ERR, "Thread {} hf3fs_wait_for_ios cqe num not match: got {}, expected {}", idx, res, io_entries);
          for (auto i : batch) {
            results[i] = -EIO;
          }
          cqes.resize(res);
        }
        for (auto &cqe : cqes) {
          auto iocb_idx = reinterpret_cast<size_t>(cqe.userdata);
          results[iocb_idx] = cqe.result;
          if (task.type == TaskType::READ && cqe.result > 0) {
            // only copy the bytes actually read: a short read (e.g. at EOF) returns
            // result < nbytes, and copying nbytes would write garbage from the shm
            // iov past the valid data into the user buffer
            auto copy_len = std::min(static_cast<uint64_t>(cqe.result), task.iocbs[iocb_idx].nbytes);
            memcpy(task.iocbs[iocb_idx].buf, iov.base + offsets[iocb_idx], copy_len);
          }
        }
      }
    };

    while (true) {
      Task task;
      tasks_.blockingRead(task);

      if (task.type == TaskType::STOP) {
        break;
      } else if (task.type == TaskType::READ) {
        std::vector<size_t> batch;
        int64_t io_size = 0;
        std::vector<int64_t> iov_offsets(task.iocbs.size());
        std::vector<int64_t> results(task.iocbs.size());
        for (size_t i = 0; i < task.iocbs.size(); i++) {
          auto &iocb = task.iocbs[i];
          if (iocb.nbytes == 0) {  // hf3fs_prep_io rejects zero-length ios with EINVAL
            results[i] = 0;
            continue;
          }
          if (iocb.nbytes > config.iov_size) {
            auto pres = preadFull(iocb.fd, iocb.buf, iocb.nbytes, iocb.offset);
            results[i] = pres;
            XLOGF_IF(ERR,
                     pres < 0,
                     "Thread {} pread error with {}, fd {}, buf {}, nbytes {}, offset {}",
                     idx,
                     pres,
                     iocb.fd,
                     iocb.buf,
                     iocb.nbytes,
                     iocb.offset);
            continue;
          }
          if (static_cast<int>(batch.size()) == config.ior_entries || io_size + iocb.nbytes > config.iov_size) {
            fill_res(batch, ior_read, iov, task, results, iov_offsets);
            batch.clear();
            io_size = 0;
          }
          iov_offsets[i] = io_size;
          res = hf3fs_prep_io(&ior_read,
                              &iov,
                              true,
                              iov.base + io_size,
                              iocb.fd,
                              iocb.offset,
                              iocb.nbytes,
                              reinterpret_cast<void *>(i));
          if (res < 0) {
            results[i] = res;
            XLOGF(ERR,
                  "Thread {} hf3fs_prep_io error with {}, fd {}, buf {}, nbytes {}, offset {}",
                  idx,
                  res,
                  iocb.fd,
                  iocb.buf,
                  iocb.nbytes,
                  iocb.offset);
          } else {
            batch.push_back(i);
            io_size += iocb.nbytes;
          }
        }
        if (!batch.empty()) {
          fill_res(batch, ior_read, iov, task, results, iov_offsets);
        }
        task.prom.set_value(std::move(results));
      } else if (task.type == TaskType::WRITE) {
        std::vector<size_t> batch;
        int64_t io_size = 0;
        std::vector<int64_t> results(task.iocbs.size());
        for (size_t i = 0; i < task.iocbs.size(); i++) {
          auto &iocb = task.iocbs[i];
          if (iocb.nbytes == 0) {  // hf3fs_prep_io rejects zero-length ios with EINVAL
            results[i] = 0;
            continue;
          }
          if (iocb.nbytes > config.iov_size) {
            auto pres = pwriteFull(iocb.fd, iocb.buf, iocb.nbytes, iocb.offset);
            results[i] = pres;
            XLOGF_IF(ERR,
                     pres < 0,
                     "Thread {} pwrite error with {}, fd {}, buf {}, nbytes {}, offset {}",
                     idx,
                     pres,
                     iocb.fd,
                     iocb.buf,
                     iocb.nbytes,
                     iocb.offset);
            continue;
          }
          if (static_cast<int>(batch.size()) == config.ior_entries || io_size + iocb.nbytes > config.iov_size) {
            fill_res(batch, ior_write, iov, task, results, {});
            batch.clear();
            io_size = 0;
          }
          memcpy(iov.base + io_size, iocb.buf, iocb.nbytes);
          res = hf3fs_prep_io(&ior_write,
                              &iov,
                              false,
                              iov.base + io_size,
                              iocb.fd,
                              iocb.offset,
                              iocb.nbytes,
                              reinterpret_cast<void *>(i));
          if (res < 0) {
            results[i] = res;
            XLOGF(ERR,
                  "Thread {} hf3fs_prep_io error with {}, fd {}, buf {}, nbytes {}, offset {}",
                  idx,
                  res,
                  iocb.fd,
                  iocb.buf,
                  iocb.nbytes,
                  iocb.offset);
          } else {
            batch.push_back(i);
            io_size += iocb.nbytes;
          }
        }
        if (!batch.empty()) {
          fill_res(batch, ior_write, iov, task, results, {});
        }
        task.prom.set_value(std::move(results));
      } else {
        continue;
      }
    }

    hf3fs_iordestroy(&ior_read);
    hf3fs_iordestroy(&ior_write);
    hf3fs_iovdestroy(&iov);
  }
};

class Client::Impl {
 public:
  int init(Config config) {
    if (config.num_threads <= 0 || config.queue_capacity <= 0 || config.ior_entries <= 0 || config.iov_size == 0) {
      return -EINVAL;
    }
    pool_ = std::make_unique<ThreadPool>(config);
    auto err = pool_->init_error();
    if (err < 0) {
      pool_.reset();
      return err;
    }
    return 0;
  }

  std::vector<int64_t> read(const std::vector<Iocb> &iocbs) {
    if (!pool_) {  // init not called or failed
      return std::vector<int64_t>(iocbs.size(), -EINVAL);
    }
    auto fut = pool_->submit(TaskType::READ, iocbs);
    auto results = fut.get();
    return results;
  }

  std::vector<int64_t> write(const std::vector<Iocb> &iocbs) {
    if (!pool_) {  // init not called or failed
      return std::vector<int64_t>(iocbs.size(), -EINVAL);
    }
    auto fut = pool_->submit(TaskType::WRITE, iocbs);
    auto results = fut.get();
    return results;
  }

  int reg_fd(int fd) {
    auto ret = hf3fs_reg_fd(fd, HF3FS_REG_FD_NO_DUPFD);
    if (ret > 0) {
      return -ret;
    }
    return 0;
  }

  void dereg_fd(int fd) { hf3fs_dereg_fd(fd); }

 private:
  std::unique_ptr<ThreadPool> pool_;
};

Client::Client()
    : impl_(std::make_unique<Impl>()) {}

Client::~Client() = default;

Client::Client(Client &&) noexcept = default;

Client &Client::operator=(Client &&) noexcept = default;

int Client::init(Config config) { return impl_->init(config); }

std::vector<int64_t> Client::read(const std::vector<Iocb> &iocbs) { return impl_->read(iocbs); }

std::vector<int64_t> Client::write(const std::vector<Iocb> &iocbs) { return impl_->write(iocbs); }

int Client::reg_fd(int fd) { return impl_->reg_fd(fd); }

void Client::dereg_fd(int fd) { return impl_->dereg_fd(fd); }

}  // namespace hf3fs::high_level_fuse_io