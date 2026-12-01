#include "lib/native_client/NativeClientImpl.h"

#include <atomic>
#include <chrono>
#include <cstring>

#include <folly/Math.h>
#include <folly/ScopeGuard.h>

#include "lib/native_client/ChunkIo.h"

namespace hf3fs::native {

NativeClientImpl::NativeClientImpl(std::shared_ptr<IMetaOps> meta, std::shared_ptr<IStorageOps> storage)
    : meta_(std::move(meta)),
      storage_(std::move(storage)) {}

CoTryTask<NativeClient::FileHandle> NativeClientImpl::open(const meta::UserInfo &ui, const std::string &path, uint64_t size) {
  // Create-or-truncate semantics (the USRBIO path opens the file
  // O_RDWR | O_CREAT and ftruncates to `size`); the native path has
  // no kernel fd: "open" = resolve path to inode.
  meta::PathAt pathAt{hf3fs::Path(path)};
  auto statRes = co_await meta_->batchStatByPath(ui, {pathAt}, /*followLastSymlink=*/true);
  CO_RETURN_ON_ERROR(statRes);

  meta::Inode inode;
  bool existed = !statRes->empty() && (*statRes)[0].hasValue();
  if (existed) {
    inode = (*statRes)[0].value();
  } else {
    // File missing. Try to create; if a concurrent rank already created it,
    // the meta server returns EEXIST and we re-stat instead of failing.
    auto createRes = co_await meta_->create(ui,
                                            meta::InodeId::root(),
                                            hf3fs::Path(path),
                                            std::nullopt,
                                            meta::Permission(0644),
                                            /*flags=*/0,
                                            std::nullopt);
    if (!createRes) {
      if (createRes.error().code() == MetaCode::kExists) {
        auto restat = co_await meta_->batchStatByPath(ui, {pathAt}, /*followLastSymlink=*/true);
        CO_RETURN_ON_ERROR(restat);
        if (restat->empty() || !(*restat)[0].hasValue()) {
          co_return makeError(MetaCode::kNotFound, "create raced but file still missing");
        }
        inode = (*restat)[0].value();
        existed = true;
      } else {
        co_return makeError(createRes.error().code());
      }
    } else {
      inode = *createRes;
    }
  }

  // ensure the file has the requested total length (fresh file: 0 -> size)
  uint64_t curLen = existed ? inode.asFile().length : 0;
  if (curLen != size) {
    auto truncRes = co_await meta_->truncate(ui, inode.id, size);
    CO_RETURN_ON_ERROR(truncRes);
    inode = *truncRes;
  }

  FileHandle fh{inode, size};
  if (inode.isFile()) {
    // truncate-fencing state, mirroring the daemon's RcInode construction:
    // snapshot the (post-truncate) version and the dynamic stripe count.
    fh.truncateVer = inode.asFile().truncateVer;
    fh.dynStripe = inode.asFile().dynStripe;
  }
  co_return fh;
}

CoTryTask<ssize_t> NativeClientImpl::read(const meta::UserInfo &ui,
                                          FileHandle &fh,
                                          uint64_t off,
                                          uint8_t *buf,
                                          size_t len) {
  if (len == 0) {
    co_return 0;
  }
  if (off + len > fh.size) {
    co_return makeError(StatusCode::kInvalidArg, "read beyond file size");
  }
  co_return co_await storage_->read(ui, fh.inode, off, buf, len);
}

CoTryTask<ssize_t> NativeClientImpl::write(const meta::UserInfo &ui,
                                           FileHandle &fh,
                                           uint64_t off,
                                           const uint8_t *buf,
                                           size_t len) {
  if (len == 0) {
    co_return 0;
  }
  if (off + len > fh.size) {
    co_return makeError(StatusCode::kInvalidArg, "write beyond file size");
  }
  // truncate fencing, same sequence as the daemon's single write
  // (FuseOps.cc): begin (snapshot + stripe extension) -> storage write ->
  // finish; the guard keeps finishWrite on the error path too.
  auto begin = co_await beginWrite(ui, fh, off, len);
  CO_RETURN_ON_ERROR(begin);
  auto truncateVer = *begin;
  auto onError = folly::makeGuard([&]() { finishWrite(fh, truncateVer, off, -1); });

  auto res = co_await storage_->write(ui, fh.inode, off, buf, len);
  CO_RETURN_ON_ERROR(res);  // guard runs finishWrite(ret = -1)

  onError.dismiss();
  finishWrite(fh, truncateVer, off, *res);
  co_return res;
}

CoTryTask<void> NativeClientImpl::sync(const meta::UserInfo &ui, FileHandle &fh) {
  // Forward the truncate-versioned length hint accumulated by finishWrite
  // (daemon: FuseClients sync() passes guard->hintLength). The meta server
  // applies it only when its truncateVer still matches the file's, which is
  // what fences writes that straddled a concurrent truncate.
  auto res = co_await meta_->sync(ui, fh.inode, /*read=*/false, /*written=*/true, fh.hintLength);
  if (res.hasError()) {
    // daemon: clearHintLength() on sync failure — next sync must not trust
    // the local hint either
    fh.hintLength = std::nullopt;
    co_return makeError(std::move(res.error()));
  }
  if (res->isFile()) {
    // refresh the fencing snapshot from the server's view (daemon:
    // RcInode::update — truncateVer is monotonic, dynStripe refresh)
    fh.truncateVer = std::max(fh.truncateVer, res->asFile().truncateVer);
    fh.dynStripe = res->asFile().dynStripe;
  }
  // hint consumed by a successful sync — a fresh write extent starts from
  // zero (daemon: DynamicAttr::update resets the hint when written==synced)
  fh.hintLength = meta::VersionedLength{0, 0};
  co_return Void{};
}

CoTryTask<void> NativeClientImpl::close(const meta::UserInfo &, FileHandle &) {
  co_return Void{};
}

// ---- truncate fencing (mirrors RcInode::beginWrite / RcInode::finishWrite,
// FuseOps.cc — the daemon-side reference for both the single-write path and
// the IoRing batched path) ----

CoTryTask<uint64_t> NativeClientImpl::beginWrite(const meta::UserInfo &ui, FileHandle &fh, uint64_t off, uint64_t len) {
  // Extend the dynamic stripe when this write range needs more stripes than
  // currently allocated, then return the current truncate version as the
  // fencing snapshot. Files without dynamic striping (dynStripe == 0) take
  // the pure-local fast path — no RPC, exactly like the daemon.
  const auto &file = fh.inode.asFile();
  auto stripe = std::min((uint32_t)folly::divCeil(off + len, (uint64_t)file.layout.chunkSize),
                         file.layout.stripeSize);
  if (!fh.dynStripe || fh.dynStripe >= stripe) {
    // don't need update dynamic stripe
    co_return fh.truncateVer;
  }
  auto res = co_await meta_->extendStripe(ui, fh.inode.id, stripe);
  CO_RETURN_ON_ERROR(res);
  if (res->isFile()) {
    // refresh the local view from the response (daemon: RcInode::update —
    // truncateVer is monotonic; dynStripe is whatever the server now has)
    fh.truncateVer = std::max(fh.truncateVer, res->asFile().truncateVer);
    fh.dynStripe = res->asFile().dynStripe;
  }
  if (fh.dynStripe && fh.dynStripe < stripe) {
    co_return makeError(MetaCode::kFoundBug, "dynamic stripe still too small after extend");
  }
  co_return fh.truncateVer;
}

void NativeClientImpl::finishWrite(FileHandle &fh, uint64_t truncateVer, uint64_t off, ssize_t ret) {
  // A successful write merges its extent into the length hint, stamped with
  // the truncate version captured at beginWrite. A failed write clears the
  // hint (mergeHint with nullopt) so the next sync asks the meta server for
  // the authoritative length instead of trusting a possibly-stale view.
  std::optional<meta::VersionedLength> newHint = std::nullopt;
  if (ret >= 0) {
    newHint = meta::VersionedLength{ret ? off + ret : 0, truncateVer};
  }
  fh.hintLength = meta::VersionedLength::mergeHint(fh.hintLength, newHint);
}

// ---------- production adapters ----------

MetaOpsAdapter::MetaOpsAdapter(std::shared_ptr<meta::client::MetaClient> impl)
    : impl_(std::move(impl)) {}

CoTryTask<std::vector<Result<meta::Inode>>> MetaOpsAdapter::batchStatByPath(const meta::UserInfo &ui,
                                                                            std::vector<meta::PathAt> paths,
                                                                            bool follow) {
  co_return co_await impl_->batchStatByPath(ui, std::move(paths), follow);
}

CoTryTask<meta::Inode> MetaOpsAdapter::create(const meta::UserInfo &ui,
                                              meta::InodeId parent,
                                              const hf3fs::Path &path,
                                              std::optional<meta::client::SessionId> sess,
                                              meta::Permission perm,
                                              int flags,
                                              std::optional<meta::Layout> layout) {
  co_return co_await impl_->create(ui, parent, path, sess, perm, flags, layout);
}

CoTryTask<meta::Inode> MetaOpsAdapter::truncate(const meta::UserInfo &ui, meta::InodeId id, uint64_t len) {
  co_return co_await impl_->truncate(ui, id, len);
}

CoTryTask<meta::Inode> MetaOpsAdapter::extendStripe(const meta::UserInfo &ui, meta::InodeId id, uint32_t stripe) {
  co_return co_await impl_->extendStripe(ui, id, stripe);
}

CoTryTask<meta::Inode> MetaOpsAdapter::sync(const meta::UserInfo &ui,
                                            meta::Inode inode,
                                            bool read,
                                            bool written,
                                            std::optional<meta::VersionedLength> hint) {
  // MetaClient::sync takes InodeId, not Inode.
  co_return co_await impl_->sync(ui, inode.id, read, written, hint);
}

StorageOpsAdapter::StorageOpsAdapter(std::shared_ptr<storage::client::StorageClient> impl,
                                       size_t stagingBytes,
                                       uint32_t ioTimeoutMs,
                                       uint32_t breakerCooldownMs)
    : impl_(std::move(impl)),
      staging_(std::make_shared<StagingPool>(*impl_, stagingBytes)),
      ioTimeoutMs_(ioTimeoutMs ? ioTimeoutMs : 5000),
      breakerCooldownMs_(breakerCooldownMs ? breakerCooldownMs : 30000) {}

// ---- dead-target fail-fast ----------------------------------------------
// USRBIO parity: its batch_read/write wait with client_timeout (default 5s)
// and return short results on expiry, so the caller sees a miss and
// recomputes. The native path instead relied on StorageClientImpl's retry
// loop, whose default config retries for 60s per call and can hold a batch
// pending far longer against a dead target (observed: one request
// out of eight hit the 600s hard timeout, another stalled 150.7s).
// Two changes restore the contract:
//   1. A per-call retry bound (ioTimeoutMs) via ReadOptions/WriteOptions —
//      the same mechanism admin_cli's FileWrapper and MetaServer use.
//   2. A circuit breaker: after a failed call, subsequent calls fail fast
//      for breakerCooldownMs (a multi-chunk read would otherwise pay the
//      bound once PER chunk), then one probe goes through again —
//      self-healing without a restart when the target returns.
// Failures surface as exceptions in the pybind binding; callers
// treat them as misses and recompute — graceful degradation
// instead of stalling on a dead target.
storage::client::ReadOptions StorageOpsAdapter::readOptions() const {
  storage::client::ReadOptions opts;
  auto &retry = opts.retry();
  retry.set_init_wait_time(Duration(std::chrono::milliseconds(std::max<uint32_t>(ioTimeoutMs_ / 25, 50))));
  retry.set_max_wait_time(Duration(std::chrono::milliseconds(std::max<uint32_t>(ioTimeoutMs_ / 5, 100))));
  retry.set_max_retry_time(Duration(std::chrono::milliseconds(ioTimeoutMs_)));
  return opts;
}

storage::client::WriteOptions StorageOpsAdapter::writeOptions() const {
  storage::client::WriteOptions opts;
  auto &retry = opts.retry();
  retry.set_init_wait_time(Duration(std::chrono::milliseconds(std::max<uint32_t>(ioTimeoutMs_ / 25, 50))));
  retry.set_max_wait_time(Duration(std::chrono::milliseconds(std::max<uint32_t>(ioTimeoutMs_ / 5, 100))));
  retry.set_max_retry_time(Duration(std::chrono::milliseconds(ioTimeoutMs_)));
  return opts;
}

bool StorageOpsAdapter::breakerOpen() const {
  auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now().time_since_epoch()).count();
  return now < breakerUntilMs_.load(std::memory_order_relaxed);
}

void StorageOpsAdapter::tripBreaker() {
  auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now().time_since_epoch()).count();
  breakerUntilMs_.store(now + breakerCooldownMs_, std::memory_order_relaxed);
  XLOGF(ERR, "native client: storage call failed — circuit breaker OPEN for {} ms (reads/writes fail fast, then probe again)",
        breakerCooldownMs_);
}

Result<Void> StorageOpsAdapter::initStaging() {
  if (staging_->capacity() == 0) return Void{};
  return staging_->init();
}

CoTryTask<ssize_t> StorageOpsAdapter::read(const meta::UserInfo &ui,
                                           const meta::Inode &inode,
                                           uint64_t off,
                                           uint8_t *buf,
                                           size_t len) {
  auto routingInfo = impl_->getMgmtdClient().getRoutingInfo();
  if (!routingInfo || !routingInfo->raw()) {
    co_return makeError(MgmtdClientCode::kRoutingInfoNotReady, "routing info not ready");
  }
  const auto &routing = *routingInfo->raw();

  if (breakerOpen()) {
    co_return makeError(StorageClientCode::kNotAvailable, "storage circuit breaker open (recent availability failure)");
  }

  // Register the caller's buffer for RDMA I/O. StorageClient requires every
  // IO's data pointer to fall inside a registered IOBuffer (RDMA-registered
  // memory). registerIOBuffer is synchronous (returns Result<IOBuffer>).
  auto ioBufRes = impl_->registerIOBuffer(buf, len);
  if (!ioBufRes) {
    co_return makeError(ioBufRes.error().code());
  }
  auto ioBuf = std::move(*ioBufRes);

  std::vector<storage::client::ReadIO> ios;
  uint64_t cursor = 0;
  auto consume = [&](storage::ChainId chain, storage::ChunkId chunk, uint32_t, uint32_t chunkOff, uint32_t chunkLen) -> Result<Void> {
    ios.push_back(impl_->createReadIO(chain, chunk, chunkOff, chunkLen, buf + cursor, &ioBuf));
    cursor += chunkLen;
    return Void{};
  };
  CO_RETURN_ON_ERROR(chunkIo(inode, routing, off, len, /*track=*/0, consume));

  {
    auto res = co_await impl_->batchRead(ios, ui, readOptions());
    if (UNLIKELY(!res)) {
      tripBreaker();
      co_return makeError(std::move(res.error()));
    }
  }

  ssize_t total = 0;
  for (auto &io : ios) {
    if (!io.result.lengthInfo) {
      // batchRead returns Void{} even when individual ops failed
      // (errors live in io.result) — trip the breaker HERE too,
      // otherwise each re-issue from the caller pays the full
      // io_timeout again (measured: ~26 re-issues x 5s = 130s
      // stall against a dead target).
      tripBreaker();
      co_return makeError(io.result.lengthInfo.error().code());
    }
    auto got = (uint32_t)*io.result.lengthInfo;
    if (got < io.length) {
      // hole: zero-fill the short region, count as read (allowHoles semantics)
      std::memset(io.data + got, 0, io.length - got);
      total += io.length;
    } else {
      total += got;
    }
  }
  co_return total;
}

CoTryTask<ssize_t> StorageOpsAdapter::write(const meta::UserInfo &ui,
                                            const meta::Inode &inode,
                                            uint64_t off,
                                            const uint8_t *buf,
                                            size_t len) {
  auto routingInfo = impl_->getMgmtdClient().getRoutingInfo();
  if (!routingInfo || !routingInfo->raw()) {
    co_return makeError(MgmtdClientCode::kRoutingInfoNotReady, "routing info not ready");
  }
  const auto &routing = *routingInfo->raw();

  if (breakerOpen()) {
    co_return makeError(StorageClientCode::kNotAvailable, "storage circuit breaker open (recent availability failure)");
  }

  auto ioBufRes = impl_->registerIOBuffer(const_cast<uint8_t *>(buf), len);
  if (!ioBufRes) {
    co_return makeError(ioBufRes.error().code());
  }
  auto ioBuf = std::move(*ioBufRes);

  std::vector<storage::client::WriteIO> ios;
  uint64_t cursor = 0;
  auto consume = [&](storage::ChainId chain, storage::ChunkId chunk, uint32_t chunkSize, uint32_t chunkOff, uint32_t chunkLen) -> Result<Void> {
    ios.push_back(impl_->createWriteIO(chain, chunk, chunkOff, chunkLen, chunkSize, const_cast<uint8_t *>(buf) + cursor, &ioBuf));
    cursor += chunkLen;
    return Void{};
  };
  CO_RETURN_ON_ERROR(chunkIo(inode, routing, off, len, /*track=*/0, consume));

  {
    auto res = co_await impl_->batchWrite(ios, ui, writeOptions());
    if (UNLIKELY(!res)) {
      tripBreaker();
      co_return makeError(std::move(res.error()));
    }
  }

  ssize_t total = 0;
  for (auto &io : ios) {
    if (!io.result.lengthInfo) {
      tripBreaker();  // per-op write failure — fail fast on re-issue
      co_return makeError(io.result.lengthInfo.error().code());
    }
    total += *io.result.lengthInfo;
  }
  co_return total;
}

// ---------- batched paths (USRBIO batch_read/write equivalent) ----------

CoTryTask<std::vector<ssize_t>> NativeClientImpl::batch_read(const meta::UserInfo &ui,
                                                              FileHandle &fh,
                                                              std::span<NativeClient::BatchIO> ios) {
  std::vector<ssize_t> results(ios.size(), 0);
  for (auto &io : ios) {
    if (io.len > 0 && io.offset + io.len > fh.size) {
      co_return makeError(StatusCode::kInvalidArg, "batch_read beyond file size");
    }
  }
  co_return co_await storage_->batch_read(ui, fh.inode, ios);
}

CoTryTask<std::vector<ssize_t>> NativeClientImpl::batch_write(const meta::UserInfo &ui,
                                                              FileHandle &fh,
                                                              std::span<NativeClient::ConstBatchIO> ios) {
  uint64_t maxEnd = 0;
  for (auto &io : ios) {
    if (io.len > 0 && io.offset + io.len > fh.size) {
      co_return makeError(StatusCode::kInvalidArg, "batch_write beyond file size");
    }
    maxEnd = std::max(maxEnd, io.offset + io.len);
  }
  // truncate fencing for the whole batch (the FUSE ring fences every entry
  // before its single submit; a batch here is one file, so one beginWrite
  // over the furthest extent covers all entries with one snapshot — and one
  // extendStripe RPC at most). A beginWrite failure aborts the batch: the
  // stripe state is unknown, no entry can proceed safely.
  auto begin = co_await beginWrite(ui, fh, /*off=*/0, maxEnd);
  CO_RETURN_ON_ERROR(begin);
  auto truncateVer = *begin;
  auto onError = folly::makeGuard([&]() { finishWrite(fh, truncateVer, 0, -1); });

  auto res = co_await storage_->batch_write(ui, fh.inode, ios);
  CO_RETURN_ON_ERROR(res);  // guard runs finishWrite(ret = -1) — hint cleared

  onError.dismiss();
  for (size_t i = 0; i < ios.size(); ++i) {
    finishWrite(fh, truncateVer, ios[i].offset, (*res)[i]);
  }
  co_return res;
}

CoTryTask<std::vector<ssize_t>> StorageOpsAdapter::batch_read(const meta::UserInfo &ui,
                                                               const meta::Inode &inode,
                                                               std::span<NativeClient::BatchIO> ios) {
  auto routingInfo = impl_->getMgmtdClient().getRoutingInfo();
  if (!routingInfo || !routingInfo->raw()) {
    co_return makeError(MgmtdClientCode::kRoutingInfoNotReady, "routing info not ready");
  }
  const auto &routing = *routingInfo->raw();

  if (breakerOpen()) {
    co_return makeError(StorageClientCode::kNotAvailable, "storage circuit breaker open (recent availability failure)");
  }

  // ---- STAGING PATH (USRBIO shm equivalent) ----
  // RDMA reads land in a PRE-REGISTERED staging pool (registered once at
  // construction), then we memcpy to caller buffers. Eliminates the
  // per-entry registerIOBuffer (MR pinning) that scaled with entry count
  // (microbench: 32-entry batch at 58% of single-read bandwidth).
  size_t totalLen = 0;
  for (auto &io : ios) totalLen += io.len;

  std::vector<storage::client::ReadIO> readIOs;
  std::vector<ssize_t> results(ios.size(), 0);
  if (totalLen <= staging_->capacity()) {
    staging_->reset();
    // per-entry staging offsets
    struct Entry { uint8_t *stage; size_t len; };
    std::vector<Entry> entries(ios.size());
    for (size_t e = 0; e < ios.size(); ++e) {
      size_t off = staging_->reserve(ios[e].len);
      // reserve cannot fail: totalLen checked above
      entries[e] = {staging_->data() + off, ios[e].len};
    }
    std::vector<size_t> begins(ios.size());
    for (size_t e = 0; e < ios.size(); ++e) {
      begins[e] = readIOs.size();
      if (ios[e].len == 0) continue;
      uint64_t cursor = 0;
      auto consume = [&](storage::ChainId chain, storage::ChunkId chunk, uint32_t, uint32_t chunkOff, uint32_t chunkLen) -> Result<Void> {
        readIOs.push_back(impl_->createReadIO(chain, chunk, chunkOff, chunkLen, entries[e].stage + cursor, &staging_->iobuf()));
        cursor += chunkLen;
        return Void{};
      };
      CO_RETURN_ON_ERROR(chunkIo(inode, routing, ios[e].offset, ios[e].len, /*track=*/0, consume));
    }

    {
      auto res = co_await impl_->batchRead(readIOs, ui, readOptions());
      if (UNLIKELY(!res)) {
        tripBreaker();
        co_return makeError(std::move(res.error()));
      }
    }

    // Per-op results must be checked on the staging
    // path too — batchRead returns Void{} even when ops failed, and the
    // failed chunks' staging slots hold STALE bytes (previous reset), so
    // memcpy-ing them unconditionally would silently surface garbage as a
    // successful read.
    for (size_t e = 0; e < ios.size(); ++e) {
      if (ios[e].len == 0) continue;
      size_t end = (e + 1 < ios.size()) ? begins[e + 1] : readIOs.size();
      for (size_t i = begins[e]; i < end; ++i) {
        if (UNLIKELY(!readIOs[i].result.lengthInfo)) {
          tripBreaker();
          co_return makeError(readIOs[i].result.lengthInfo.error().code());
        }
      }
      std::memcpy(ios[e].buf, entries[e].stage, ios[e].len);
      results[e] = (ssize_t)ios[e].len;
    }
    co_return results;
  }

  // ---- FALLBACK: batch larger than staging — per-entry registration ----
  std::vector<storage::client::IOBuffer> bufs;
  std::vector<uint64_t> begins(ios.size());
  bufs.reserve(ios.size());
  readIOs.clear();
  for (size_t e = 0; e < ios.size(); ++e) {
    auto &io = ios[e];
    begins[e] = readIOs.size();
    if (io.len == 0) continue;
    auto ioBufRes = impl_->registerIOBuffer(io.buf, io.len);
    if (!ioBufRes) co_return makeError(ioBufRes.error().code());
    bufs.push_back(std::move(*ioBufRes));
    auto *ioBuf = &bufs.back();
    uint64_t cursor = 0;
    auto consume = [&](storage::ChainId chain, storage::ChunkId chunk, uint32_t, uint32_t chunkOff, uint32_t chunkLen) -> Result<Void> {
      readIOs.push_back(impl_->createReadIO(chain, chunk, chunkOff, chunkLen, io.buf + cursor, ioBuf));
      cursor += chunkLen;
      return Void{};
    };
    CO_RETURN_ON_ERROR(chunkIo(inode, routing, io.offset, io.len, /*track=*/0, consume));
  }
  {
    auto res = co_await impl_->batchRead(readIOs, ui, readOptions());
    if (UNLIKELY(!res)) {
      tripBreaker();
      co_return makeError(std::move(res.error()));
    }
  }
  for (size_t e = 0; e < ios.size(); ++e) {
    if (ios[e].len == 0) continue;
    size_t end = (e + 1 < ios.size()) ? begins[e + 1] : readIOs.size();
    ssize_t total = 0;
    for (size_t i = begins[e]; i < end; ++i) {
      if (!readIOs[i].result.lengthInfo) co_return makeError(readIOs[i].result.lengthInfo.error().code());
      auto got = (uint32_t)*readIOs[i].result.lengthInfo;
      if (got < readIOs[i].length) {
        std::memset(readIOs[i].data + got, 0, readIOs[i].length - got);
        total += readIOs[i].length;
      } else total += got;
    }
    results[e] = total;
  }
  co_return results;
}

CoTryTask<std::vector<ssize_t>> StorageOpsAdapter::batch_write(const meta::UserInfo &ui,
                                                                const meta::Inode &inode,
                                                                std::span<NativeClient::ConstBatchIO> ios) {
  auto routingInfo = impl_->getMgmtdClient().getRoutingInfo();
  if (!routingInfo || !routingInfo->raw()) {
    co_return makeError(MgmtdClientCode::kRoutingInfoNotReady, "routing info not ready");
  }
  const auto &routing = *routingInfo->raw();

  if (breakerOpen()) {
    co_return makeError(StorageClientCode::kNotAvailable, "storage circuit breaker open (recent availability failure)");
  }

  // ---- STAGING PATH (USRBIO write_shm equivalent) ----
  // memcpy caller data into the pre-registered staging pool, then a single
  // batchWrite reads RDMA out of it. Per-entry MR registration eliminated.
  size_t totalLen = 0;
  for (auto &io : ios) totalLen += io.len;

  std::vector<storage::client::WriteIO> writeIOs;
  std::vector<ssize_t> results(ios.size(), 0);
  if (totalLen <= staging_->capacity()) {
    staging_->reset();
    std::vector<size_t> wbegins(ios.size());
    for (size_t e = 0; e < ios.size(); ++e) {
      wbegins[e] = writeIOs.size();
      if (ios[e].len == 0) continue;
      size_t off = staging_->reserve(ios[e].len);
      uint8_t *stage = staging_->data() + off;
      std::memcpy(stage, ios[e].buf, ios[e].len);
      uint64_t cursor = 0;
      auto consume = [&](storage::ChainId chain, storage::ChunkId chunk, uint32_t chunkSize, uint32_t chunkOff, uint32_t chunkLen) -> Result<Void> {
        writeIOs.push_back(impl_->createWriteIO(chain, chunk, chunkOff, chunkLen, chunkSize, stage + cursor, &staging_->iobuf()));
        cursor += chunkLen;
        return Void{};
      };
      CO_RETURN_ON_ERROR(chunkIo(inode, routing, ios[e].offset, ios[e].len, /*track=*/0, consume));
    }
    {
      auto res = co_await impl_->batchWrite(writeIOs, ui, writeOptions());
      if (UNLIKELY(!res)) {
        tripBreaker();
        co_return makeError(std::move(res.error()));
      }
    }
    // Per-op write results checked on the staging path
    // (batchWrite also returns Void{} when individual ops failed).
    for (size_t e = 0; e < ios.size(); ++e) {
      if (ios[e].len == 0) continue;
      size_t end = (e + 1 < ios.size()) ? wbegins[e + 1] : writeIOs.size();
      for (size_t i = wbegins[e]; i < end; ++i) {
        if (UNLIKELY(!writeIOs[i].result.lengthInfo)) {
          tripBreaker();
          co_return makeError(writeIOs[i].result.lengthInfo.error().code());
        }
      }
      results[e] = (ssize_t)ios[e].len;
    }
    co_return results;
  }

  // ---- FALLBACK: per-entry registration ----
  std::vector<storage::client::IOBuffer> bufs;
  std::vector<uint64_t> begins(ios.size());
  writeIOs.clear();
  for (size_t e = 0; e < ios.size(); ++e) {
    auto &io = ios[e];
    begins[e] = writeIOs.size();
    if (io.len == 0) continue;
    auto ioBufRes = impl_->registerIOBuffer(const_cast<uint8_t *>(io.buf), io.len);
    if (!ioBufRes) co_return makeError(ioBufRes.error().code());
    bufs.push_back(std::move(*ioBufRes));
    auto *ioBuf = &bufs.back();
    uint64_t cursor = 0;
    auto consume = [&](storage::ChainId chain, storage::ChunkId chunk, uint32_t chunkSize, uint32_t chunkOff, uint32_t chunkLen) -> Result<Void> {
      writeIOs.push_back(impl_->createWriteIO(chain, chunk, chunkOff, chunkLen, chunkSize, const_cast<uint8_t *>(io.buf) + cursor, ioBuf));
      cursor += chunkLen;
      return Void{};
    };
    CO_RETURN_ON_ERROR(chunkIo(inode, routing, io.offset, io.len, /*track=*/0, consume));
  }
  {
    auto res = co_await impl_->batchWrite(writeIOs, ui, writeOptions());
    if (UNLIKELY(!res)) {
      tripBreaker();
      co_return makeError(std::move(res.error()));
    }
  }
  for (size_t e = 0; e < ios.size(); ++e) {
    if (ios[e].len == 0) continue;
    size_t end = (e + 1 < ios.size()) ? begins[e + 1] : writeIOs.size();
    ssize_t total = 0;
    for (size_t i = begins[e]; i < end; ++i) {
      if (!writeIOs[i].result.lengthInfo) co_return makeError(writeIOs[i].result.lengthInfo.error().code());
      total += (uint32_t)*writeIOs[i].result.lengthInfo;
    }
    results[e] = total;
  }
  co_return results;
}

}  // namespace hf3fs::native