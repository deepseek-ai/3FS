// Staging buffer pool for batched I/O — mirrors USRBIO's shm+iovec structure.
//
// USRBIO equivalent:
//   shm_r/shm_w (entries × bs, created once) + make_iovec (registered once)
//   read:  RDMA into shm  -> read_shm() memcpy to caller tensors
//   write: write_shm() memcpy from caller -> RDMA out of shm
//
// Native equivalent (the only structural difference: no FUSE daemon, so the
// buffer is private to this process instead of shared memory):
//   one large registered IOBuffer per direction, allocated and RDMA-registered
//   ONCE at open(); every batch stages through it — per-entry registerIOBuffer
//   (MR pinning) is eliminated entirely.
//
// Sizing: entries × bytes_per_page, same formula as the USRBIO shm
// pool.
#pragma once

#include <cstring>
#include <optional>
#include <vector>

#include "client/storage/StorageClient.h"
#include "common/utils/Result.h"

namespace hf3fs::native {

class StagingPool {
 public:
  StagingPool(storage::client::StorageClient &client, size_t totalBytes)
      : client_(client), total_(totalBytes) {}

  Result<Void> init() {
    buf_ = std::vector<uint8_t>(total_, 0);
    auto res = client_.registerIOBuffer(buf_.data(), total_);
    if (!res) {
      return makeError(res.error().code(), "staging registerIOBuffer failed");
    }
    iobuf_.emplace(std::move(*res));
    return Void{};
  }

  uint8_t *data() { return buf_.data(); }
  storage::client::IOBuffer &iobuf() { return *iobuf_; }
  size_t capacity() const { return total_; }

  /** Try to reserve `len` bytes of staging. Returns offset within the pool,
   *  or npos if the batch would overflow — callers then split the batch. */
  static constexpr size_t npos = static_cast<size_t>(-1);
  size_t reserve(size_t len) {
    if (used_ + len > total_) return npos;
    size_t off = used_;
    used_ += len;
    return off;
  }
  void reset() { used_ = 0; }

 private:
  storage::client::StorageClient &client_;
  size_t total_;
  size_t used_ = 0;
  std::vector<uint8_t> buf_;
  std::optional<storage::client::IOBuffer> iobuf_;  // MoveOnly: hold by optional
};

}  // namespace hf3fs::native
