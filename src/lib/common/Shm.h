#pragma once

#include <atomic>
#include <folly/concurrency/AtomicSharedPtr.h>
#include <forward_list>
#include <optional>
#include <shared_mutex>
#include <vector>

#include "client/storage/StorageClient.h"
#include "common/utils/Path.h"
#include "fbs/meta/Schema.h"

namespace hf3fs::lib {

struct IorAttrs {
  Duration timeout{Duration::zero()};
  uint64_t flags = 0;
};

struct ShmBuf {
  ShmBuf(const Path &p, size_t sz, size_t bsz, int numa, meta::Uid u, int pid, int ppid, bool useShmOpen = true);
  ShmBuf(const Path &p, off_t o, size_t sz, size_t bsz, Uuid u, bool useShmOpen = true);
  // adopts `buf`, a shared mapping of `sz` bytes made by the caller, and `fd`,
  // its memory file kept open until destruction (-1 for none); has no shm file
  ShmBuf(uint8_t *buf, size_t sz, size_t bsz, Uuid u, int fd = -1);
  ~ShmBuf();

  CoTask<void> registerForIO(folly::Executor::KeepAlive<> exec,
                             storage::client::StorageClient &sc,
                             std::function<void()> &&recordMetrics);
  CoTask<std::shared_ptr<storage::client::IOBuffer>> memh(size_t off);

  bool checkId(const Uuid &uid) const { return id == uid; }

  CoTask<void> deregisterForIO();
  void unmapBuf();
  bool maybeUnlinkShm() {
    if (owner_) {
      if (useShmOpen) {
        shm_unlink(path.c_str());
      } else {
        unlink(path.c_str());
      }
    }

    return owner_;
  }

  Path path;
  uint8_t *bufStart{nullptr};
  size_t size{0};
  size_t blockSize{0};

  // for client lib
  off_t off;

  // for global shm to do acl
  meta::Uid user{0};
  // for global shm to be freed after owning process is gone
  int pid{0};
  int ppid{0};
  // start time of the owning process, to tell apart reused pids; 0 if unknown
  uint64_t pidStartTime{0};
  Uuid id;

  // for fuse
  std::string key;
  // daemon-side: this registration came from hf3fs_iovshare() (the key has the
  // '.s' share suffix), so removing it must not unlink the owner's shm file
  bool isShared = false;
  std::atomic<int> iorIndex{-1};
  bool isIoRing = false;
  bool forRead = true;
  int ioDepth = 0;
  std::optional<IorAttrs> iora;
  bool useShmOpen = false;
  // client side: the memfd of a buffer registered by fd, kept for further
  // registrations (hf3fs_iovshare()); -1 otherwise
  int memfd = -1;
  // daemon side: registered by fd, so there is no shm file to unlink
  bool fdRegistered = false;

 private:
  void mapBuf(bool useShmOpen);

 private:
  bool owner_;
  int numaNode_;
  //  int fd_;

  // RDMA registration shared by FUSE and the client library
  std::vector<folly::atomic_shared_ptr<storage::client::IOBuffer>> memhs_;
  std::vector<folly::coro::Baton> memhBatons_;
  folly::coro::Baton memhBaton_;
  std::atomic<bool> regging_;
};

class ShmBufForIO {
 public:
  ShmBufForIO(std::shared_ptr<ShmBuf> buf, off_t off)
      : buf_(std::move(buf)),
        off_(off) {}
  uint8_t *ptr() const {
    XLOGF(DBG, "buf start {} off {} ptr {}", (void *)buf_->bufStart, off_, (void *)(buf_->bufStart + off_));
    return buf_->bufStart + off_;
  }
  CoTryTask<storage::client::IOBuffer *> memh(size_t len) const {
    XLOGF(DBG, "shm buf for io off {} buf ptr {}", off_, (void *)buf_.get());
    XLOGF(DBG, "shm block size {}", buf_->blockSize);
    if (len && off_ / buf_->blockSize != (off_ + len - 1) / buf_->blockSize) {
      co_return makeError(StatusCode::kInvalidArg);
    }
    co_return (co_await buf_->memh(off_)).get();
  }
  meta::Uid user() const { return buf_->user; }

 private:
  std::shared_ptr<ShmBuf> buf_;
  off_t off_;
};

}  // namespace hf3fs::lib
