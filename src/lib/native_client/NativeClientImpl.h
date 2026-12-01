#pragma once

#include "lib/native_client/NativeClient.h"

#include "client/meta/MetaClient.h"
#include "lib/native_client/StagingPool.h"
#include "client/storage/StorageClient.h"
#include "fbs/meta/Common.h"
#include "fbs/meta/Schema.h"

namespace hf3fs::native {

/**
 * Narrow dependency interfaces so unit tests can inject fakes.
 *
 * Chain resolution (inode+offset -> ChainId via flat::RoutingInfo) is pushed
 * behind IStorageOps::read/write: RoutingInfo is runtime data owned by the
 * mgmtd client and impractical to fabricate in a unit test. The pure chunk
 * math lives in ChunkIo (free functions) and is tested separately against
 * fabricated RoutingInfo.
 */
class IMetaOps {
 public:
  virtual ~IMetaOps() = default;
  virtual CoTryTask<std::vector<Result<meta::Inode>>> batchStatByPath(const meta::UserInfo &,
                                                                      std::vector<meta::PathAt>,
                                                                      bool followLastSymlink) = 0;
  virtual CoTryTask<meta::Inode> create(const meta::UserInfo &,
                                        meta::InodeId parent,
                                        const hf3fs::Path &path,
                                        std::optional<meta::client::SessionId>,
                                        meta::Permission,
                                        int flags,
                                        std::optional<meta::Layout>) = 0;
  virtual CoTryTask<meta::Inode> truncate(const meta::UserInfo &, meta::InodeId, uint64_t length) = 0;
  virtual CoTryTask<meta::Inode> extendStripe(const meta::UserInfo &, meta::InodeId, uint32_t stripe) = 0;
  virtual CoTryTask<meta::Inode> sync(const meta::UserInfo &,
                                      meta::Inode inode,
                                      bool read,
                                      bool written,
                                      std::optional<meta::VersionedLength> hint) = 0;
};

class IStorageOps {
 public:
  virtual ~IStorageOps() = default;

  /** Read/write [off, off+len) of `inode`. Chain resolution happens inside
   *  the implementation. read() zero-fills holes and counts them as read. */
  virtual CoTryTask<ssize_t> read(const meta::UserInfo &,
                                  const meta::Inode &inode,
                                  uint64_t off,
                                  uint8_t *buf,
                                  size_t len) = 0;
  virtual CoTryTask<ssize_t> write(const meta::UserInfo &,
                                   const meta::Inode &inode,
                                   uint64_t off,
                                   const uint8_t *buf,
                                   size_t len) = 0;

  /**
   * Batched read/write: many (offset, buf, len) against one inode, issued
   * as ONE StorageClient::batchRead/batchWrite (single RDMA round trip
   * pattern — mirrors USRBIO's prepare-loop + single submit + wait).
   *
   * Buffers are caller-owned and arbitrary (e.g. torch tensors); the
   * implementation stages through pre-registered memory as needed.
   * Returns per-IO byte counts, or an error if the whole batch failed.
   */
  virtual CoTryTask<std::vector<ssize_t>> batch_read(const meta::UserInfo &,
                                                     const meta::Inode &inode,
                                                     std::span<NativeClient::BatchIO> ios) = 0;
  virtual CoTryTask<std::vector<ssize_t>> batch_write(const meta::UserInfo &,
                                                      const meta::Inode &inode,
                                                      std::span<NativeClient::ConstBatchIO> ios) = 0;
};

/** Production adapters (thin forwarders to the real clients). */
class MetaOpsAdapter : public IMetaOps {
 public:
  explicit MetaOpsAdapter(std::shared_ptr<meta::client::MetaClient> impl);
  CoTryTask<std::vector<Result<meta::Inode>>> batchStatByPath(const meta::UserInfo &,
                                                              std::vector<meta::PathAt>,
                                                              bool) override;
  CoTryTask<meta::Inode> create(const meta::UserInfo &,
                                meta::InodeId,
                                const hf3fs::Path &,
                                std::optional<meta::client::SessionId>,
                                meta::Permission,
                                int,
                                std::optional<meta::Layout>) override;
  CoTryTask<meta::Inode> truncate(const meta::UserInfo &, meta::InodeId, uint64_t) override;
  CoTryTask<meta::Inode> extendStripe(const meta::UserInfo &, meta::InodeId, uint32_t) override;
  CoTryTask<meta::Inode> sync(const meta::UserInfo &,
                              meta::Inode,
                              bool,
                              bool,
                              std::optional<meta::VersionedLength>) override;

 private:
  std::shared_ptr<meta::client::MetaClient> impl_;
};

class StorageOpsAdapter : public IStorageOps {
 public:
  /** stagingBytes: capacity of the pre-registered staging pool (USRBIO's
   *  shm size = entries * bytes_per_page). Batches whose total length fits
   *  stage through it; larger batches fall back to per-entry registration.
   *  ioTimeoutMs / breakerCooldownMs: per-call storage
   *  retry bound (USRBIO client_timeout parity) and the fail-fast circuit
   *  breaker cooldown after an availability-class failure. */
  explicit StorageOpsAdapter(std::shared_ptr<storage::client::StorageClient> impl,
                             size_t stagingBytes = 0,
                             uint32_t ioTimeoutMs = 5000,
                             uint32_t breakerCooldownMs = 30000);
  Result<Void> initStaging();

  CoTryTask<ssize_t> read(const meta::UserInfo &, const meta::Inode &, uint64_t, uint8_t *, size_t) override;
  CoTryTask<ssize_t> write(const meta::UserInfo &, const meta::Inode &, uint64_t, const uint8_t *, size_t) override;
  CoTryTask<std::vector<ssize_t>> batch_read(const meta::UserInfo &,
                                             const meta::Inode &,
                                             std::span<NativeClient::BatchIO>) override;
  CoTryTask<std::vector<ssize_t>> batch_write(const meta::UserInfo &,
                                              const meta::Inode &,
                                              std::span<NativeClient::ConstBatchIO>) override;

 private:
  std::shared_ptr<storage::client::StorageClient> impl_;
  std::shared_ptr<StagingPool> staging_;

  // ---- dead-target fail-fast ----
  uint32_t ioTimeoutMs_ = 5000;
  uint32_t breakerCooldownMs_ = 30000;
  /** Steady-clock ms until which reads/writes fail fast (0 = closed). */
  std::atomic<int64_t> breakerUntilMs_{0};

  storage::client::ReadOptions readOptions() const;
  storage::client::WriteOptions writeOptions() const;
  bool breakerOpen() const;
  void tripBreaker();
};

class NativeClientImpl : public NativeClient {
 public:
  NativeClientImpl(std::shared_ptr<IMetaOps> meta, std::shared_ptr<IStorageOps> storage);

  CoTryTask<FileHandle> open(const meta::UserInfo &ui, const std::string &path, uint64_t size) override;
  CoTryTask<ssize_t> read(const meta::UserInfo &ui, FileHandle &fh, uint64_t off, uint8_t *buf, size_t len) override;
  CoTryTask<ssize_t> write(const meta::UserInfo &ui, FileHandle &fh, uint64_t off, const uint8_t *buf, size_t len) override;
  /** Batched variants — one storage round trip for the whole page set. */
  CoTryTask<std::vector<ssize_t>> batch_read(const meta::UserInfo &ui, FileHandle &fh, std::span<NativeClient::BatchIO> ios) override;
  CoTryTask<std::vector<ssize_t>> batch_write(const meta::UserInfo &ui, FileHandle &fh, std::span<NativeClient::ConstBatchIO> ios) override;
  CoTryTask<void> sync(const meta::UserInfo &ui, FileHandle &fh) override;
  CoTryTask<void> close(const meta::UserInfo &ui, FileHandle &fh) override;

 private:
  std::shared_ptr<IMetaOps> meta_;
  std::shared_ptr<IStorageOps> storage_;

  // ---- truncate fencing (FUSE path parity: IoRing.cc / FuseOps.cc) ----
  // beginWrite: extend the dynamic stripe when the write range needs more
  // stripes than currently allocated (MetaClient::extendStripe — the same
  // RPC the daemon's RcInode::beginWrite issues), then return the current
  // truncate version as the fencing snapshot. finishWrite: merge the write
  // extent into the length hint stamped with that snapshot; a negative ret
  // clears the hint. sync() forwards the hint and the meta server only
  // applies it when no truncate happened in between, so a write straddling
  // a concurrent truncate cannot resurrect the pre-truncate length.
  CoTryTask<uint64_t> beginWrite(const meta::UserInfo &ui, FileHandle &fh, uint64_t off, uint64_t len);
  void finishWrite(FileHandle &fh, uint64_t truncateVer, uint64_t off, ssize_t ret);
};

}  // namespace hf3fs::native
