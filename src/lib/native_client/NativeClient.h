#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "common/utils/Coroutine.h"
#include "common/utils/Result.h"
#include "fbs/meta/Schema.h"

namespace hf3fs::native {

/**
 * Native 3FS client — direct meta/storage RPC without FUSE mount.
 *
 * Replaces the FUSE-based path for workloads that only need file read/write:
 *   current:  app -> os.open() -> kernel VFS -> FUSE daemon -> meta/storage RPC
 *   native:   app -> NativeClient -> meta/storage RPC (no mount, no privileged)
 *
 * The heavy lifting (offset->chunk mapping, batching, RDMA) is delegated to
 * the injected MetaClient/StorageClient — this class coordinates them.
 *
 * Interface-based design: all dependencies are injected behind interfaces
 * so unit tests can run without a live 3FS cluster.
 *
 * Thread-safety: a NativeClient instance is NOT thread-safe. Create one
 * NativeClient per thread (or per worker process/rank) that issues IO.
 */
class NativeClient {
 public:
  virtual ~NativeClient() = default;

  /** A resolved file handle — inode + layout, no kernel fd. */
  struct FileHandle {
    meta::Inode inode;
    uint64_t size;  // declared total file length in bytes

    // ---- truncate-fencing state (mirrors the FUSE daemon's per-inode
    // DynamicAttr, see IoRing.cc beginWrite/finishWrite and FuseOps.cc
    // hf3fs_write). beginWrite snapshots truncateVer before the storage
    // write; finishWrite stamps the merged write extent into hintLength
    // with that snapshot; sync forwards hintLength and the meta server
    // only applies a hint whose truncateVer still matches the file's —
    // so a write that straddles a concurrent truncate cannot resurrect
    // the pre-truncate file length. ----
    /** largest truncate version known for this file (open/extendStripe/sync). */
    uint64_t truncateVer = 0;
    /** current dynamic stripe count (0 = dynamic striping not enabled). */
    uint32_t dynStripe = 0;
    /** write-length hint; nullopt after a failed write or failed sync
     *  (conservative, same mergeHint semantics as the daemon). */
    std::optional<meta::VersionedLength> hintLength = meta::VersionedLength{0, 0};
  };

  /** One (offset, buffer, length) in a batch. Mirrors USRBIO's per-entry
   *  prepare(offset) + tensor — batched into a single storage round trip. */
  struct BatchIO {
    uint64_t offset;
    uint8_t *buf;  // caller-owned; read destination / write source
    size_t len;
  };
  struct ConstBatchIO {
    uint64_t offset;
    const uint8_t *buf;
    size_t len;
  };

  /** Open (or create) a file at `path`, ensuring its length is exactly `size`
   *  bytes (the USRBIO path opens O_RDWR|O_CREAT and ftruncates to the
   *  target size).
   *
   *  Multi-rank note: concurrent open() of the same path from several ranks
   *  is safe only if the meta server deduplicates create() (EEXIST -> stat).
   *  Callers that cannot tolerate a create race should elect one rank to
   *  create and the rest to stat-retry (see NativeClientImpl::open).
   */
  virtual CoTryTask<FileHandle> open(const meta::UserInfo &ui, const std::string &path, uint64_t size) = 0;

  /** Read `len` bytes at `off` into `buf`. `buf` must remain valid for the
   *  duration of the call. Returns bytes read; short reads (holes) are
   *  zero-filled and counted as read. */
  virtual CoTryTask<ssize_t> read(const meta::UserInfo &ui,
                                  FileHandle &fh,
                                  uint64_t off,
                                  uint8_t *buf,
                                  size_t len) = 0;

  /** Write `len` bytes from `buf` at `off`. Returns bytes written. */
  virtual CoTryTask<ssize_t> write(const meta::UserInfo &ui,
                                   FileHandle &fh,
                                   uint64_t off,
                                   const uint8_t *buf,
                                   size_t len) = 0;

  /**
   * Batched read/write — the hot path for KV cache paging.
   *
   * Issues all (offset, buf, len) entries as ONE StorageClient batch
   * (single RDMA round trip), mirroring USRBIO's
   * batch_read: prepare-loop -> single submit -> wait.
   * `buf`s must remain valid for the duration of the call.
   * Returns per-entry byte counts. Entries beyond the file size error out.
   */
  virtual CoTryTask<std::vector<ssize_t>> batch_read(const meta::UserInfo &ui,
                                                     FileHandle &fh,
                                                     std::span<BatchIO> ios) = 0;
  virtual CoTryTask<std::vector<ssize_t>> batch_write(const meta::UserInfo &ui,
                                                      FileHandle &fh,
                                                      std::span<ConstBatchIO> ios) = 0;

  /** Persist the file length after writes (meta sync). */
  virtual CoTryTask<void> sync(const meta::UserInfo &ui, FileHandle &fh) = 0;

  /** Close the handle (no-op in the native path — no fd/session held). */
  virtual CoTryTask<void> close(const meta::UserInfo &ui, FileHandle &fh) = 0;
};

}  // namespace hf3fs::native
