#include "PioV.h"

#include "IoResult.h"
#include "common/monitor/Recorder.h"
#include "common/utils/UtcTime.h"

namespace hf3fs::lib::agent {
namespace {
// time spent inside the storage client call, as opposed to fuse_io.piov.submit which also
// includes the coroutine/executor hops between IoRing::process and the storage client
monitor::LatencyRecorder storageExecLatency("fuse_io.piov.storage_exec");
const monitor::TagSet kReadTag{{monitor::TagKey::kIo, "read"}};
const monitor::TagSet kWriteTag{{monitor::TagKey::kIo, "write"}};
}  // namespace
PioV::PioV(storage::client::StorageClient &storageClient,
           int chunkSizeLim,
           std::vector<ssize_t> &res,
           std::vector<bool> *hasChunkNotFound)
    : storageClient_(storageClient),
      chunkSizeLim_(chunkSizeLim),
      res_(res),
      hasChunkNotFound_(hasChunkNotFound) {
  auto &mgmtdClient = storageClient_.getMgmtdClient();
  auto routingInfo = mgmtdClient.getRoutingInfo();
  XLOGF_IF(DFATAL, !routingInfo || !routingInfo->raw(), "RoutingInfo not found");
  routingInfo_ = routingInfo->raw();
}

hf3fs::Result<Void> PioV::addRead(size_t idx,
                                  const meta::Inode &inode,
                                  off_t off,
                                  size_t len,
                                  void *buf,
                                  storage::client::IOBuffer &memh) {
  if (!wios_.empty()) {
    return makeError(StatusCode::kInvalidArg, "adding read to write operations");
  } else if (!inode.isFile()) {
    res_[idx] = -static_cast<ssize_t>(MetaCode::kNotFile);
    return Void{};
  }

  if (rios_.empty()) {
    rios_.reserve(res_.size());
  }

  //  offs_[idx] = off;

  size_t bufOff = 0;
  RETURN_ON_ERROR(chunkIo(inode,
                          off,
                          len,
                          [this, &memh, &bufOff, idx, buf](storage::ChainId chain,
                                                           storage::ChunkId chunk,
                                                           uint32_t,
                                                           uint32_t chunkOff,
                                                           uint32_t chunkLen) {
                            XLOGF(DBG, "chunked read into buf {} buff off {}", buf, bufOff);
                            rios_.emplace_back(storageClient_.createReadIO(chain,
                                                                           chunk,
                                                                           chunkOff,
                                                                           chunkLen,
                                                                           (uint8_t *)buf + bufOff,
                                                                           &memh,
                                                                           reinterpret_cast<void *>(idx)));
                            bufOff += chunkLen;
                          }));

  return Void{};
}

CoTryTask<bool> PioV::checkWriteOff(size_t idx,
                                    meta::client::MetaClient *metaClient,
                                    const UserInfo *userInfo,
                                    const meta::Inode &inode,
                                    size_t off) {
  assert(rios_.empty());

  if (!inode.isFile()) {
    res_[idx] = -static_cast<ssize_t>(MetaCode::kNotFile);
    co_return false;
  }

  auto it = potentialLens_.find(inode.id);
  auto len = it == potentialLens_.end() ? inode.asFile().length : it->second;
  if (len < off && metaClient) {
    assert(userInfo);
    auto res = co_await metaClient->stat(*userInfo, inode.id, std::nullopt, true);
    CO_RETURN_ON_ERROR(res);
    auto &newInode = *res;
    if (!newInode.isFile()) {
      res_[idx] = MetaCode::kNotFile;
      co_return false;
    }
    len = newInode.asFile().length;
  }
  if (len >= off) {
    co_return false;
  }

  if (trops_.empty()) {
    trops_.reserve(res_.size());
  }
  CO_RETURN_ON_ERROR(chunkIo(
      inode,
      (off_t)len,
      (size_t)off - len,
      [this,
       idx](storage::ChainId chain, storage::ChunkId chunk, uint32_t chunkSize, uint32_t chunkOff, uint32_t chunkLen) {
        trops_.emplace_back(storageClient_.createTruncateOp(chain,
                                                            chunk,
                                                            chunkOff + chunkLen,
                                                            chunkSize,
                                                            reinterpret_cast<void *>(idx)));
      }));

  co_return true;
}

hf3fs::Result<Void> PioV::addWrite(size_t idx,
                                   const meta::Inode &inode,
                                   off_t off,
                                   size_t len,
                                   const void *buf,
                                   storage::client::IOBuffer &memh) {
  if (!rios_.empty()) {
    return makeError(StatusCode::kInvalidArg, "adding write to read operations");
  } else if (!inode.isFile()) {
    res_[idx] = -static_cast<ssize_t>(MetaCode::kNotFile);
    return Void{};
  }

  //  XLOGF(DBG, "adding writee");

  if (wios_.empty()) {
    wios_.reserve(res_.size());
  }

  //  offs_[idx] = off;

  size_t bufOff = 0;
  RETURN_ON_ERROR(chunkIo(inode,
                          off,
                          len,
                          [this, &inode, &memh, &bufOff, idx, buf, off](storage::ChainId chain,
                                                                        storage::ChunkId chunk,
                                                                        uint32_t chunkSize,
                                                                        uint32_t chunkOff,
                                                                        uint32_t chunkLen) {
                            wios_.emplace_back(storageClient_.createWriteIO(chain,
                                                                            chunk,
                                                                            chunkOff,
                                                                            chunkLen,
                                                                            chunkSize,
                                                                            (uint8_t *)buf + bufOff,
                                                                            &memh,
                                                                            reinterpret_cast<void *>(idx)));
                            bufOff += chunkLen;
                            potentialLens_[inode.id] = std::max(potentialLens_[inode.id], off + bufOff + chunkLen);
                          }));

  return Void{};
}

Result<Void> PioV::chunkIo(
    const meta::Inode &inode,
    off_t off,
    size_t len,
    std::function<void(storage::ChainId, storage::ChunkId, uint32_t, uint32_t, uint32_t)> &&consumeChunk) {
  //  XLOGF(DBG, "chunking io");

  const auto &f = inode.asFile();
  auto chunkSize = f.layout.chunkSize;
  auto chunkOff = off % chunkSize;

  auto rcs = chunkSizeLim_ ? std::min((size_t)chunkSizeLim_, chunkSize.u64()) : chunkSize.u64();

  for (size_t lastL = 0, l = std::min((size_t)(chunkSize - chunkOff), len);  // l is within a chunk
       l < len + chunkSize;                                                  // for the last chunk
       lastL = l, l += chunkSize) {
    l = std::min(l, len);  // l is always growing longer
    auto opOff = off + lastL;

    auto chain = f.getChainId(inode, opOff, *routingInfo_);
    RETURN_ON_ERROR(chain);
    auto fchunk = f.getChunkId(inode.id, opOff);
    RETURN_ON_ERROR(fchunk);
    auto chunk = storage::ChunkId(*fchunk);
    auto chunkLen = l - lastL;
    XLOGF(DBG,
          "off {} len {} chunk io chain id {} chunk id {} chunk off {} len {} file size {} l {} lastL {}",
          off,
          len,
          chain->toUnderType(),
          *fchunk,
          chunkOff,
          chunkLen,
          f.length,
          l,
          lastL);

    for (size_t co = 0; co < chunkLen; co += rcs) {
      consumeChunk(*chain, chunk, chunkSize, chunkOff + co, std::min(rcs, chunkLen - co));
    }

    chunkOff = 0;  // chunks other than first always starts from 0
  }
  return Void{};
}

CoTryTask<void> PioV::executeRead(const UserInfo &userInfo, const storage::client::ReadOptions &options) {
  assert(wios_.empty() && trops_.empty());

  if (rios_.empty()) {
    co_return Void{};
  }

  auto start = SteadyClock::now();
  auto res = co_await storageClient_.batchRead(rios_, userInfo, options);
  storageExecLatency.addSample(SteadyClock::now() - start, kReadTag);
  co_return res;
}

CoTryTask<void> PioV::executeWrite(const UserInfo &userInfo, const storage::client::WriteOptions &options) {
  assert(rios_.empty());

  if (wios_.empty()) {
    co_return Void{};
  }

  auto start = SteadyClock::now();
  if (!trops_.empty()) {
    std::vector<storage::client::TruncateChunkOp *> failed;
    std::set<size_t> badWios;
    auto r = co_await storageClient_.truncateChunks(trops_, userInfo, options, &failed);
    CO_RETURN_ON_ERROR(r);
    if (!failed.empty()) {
      for (auto op : failed) {
        res_[reinterpret_cast<size_t>(op->userCtx)] = -static_cast<ssize_t>(op->result.lengthInfo.error().code());
        for (size_t i = 0; i < wios_.size(); ++i) {
          if (wios_[i].userCtx == op->userCtx) {
            badWios.insert(i);
          }
        }
      }
      std::vector<storage::client::WriteIO> wios2;
      wios2.reserve(wios_.size() - badWios.size());
      for (size_t i = 0; i < wios_.size(); ++i) {
        if (badWios.find(i) == badWios.end()) {
          auto &wio = wios_[i];
          wios2.emplace_back(storageClient_.createWriteIO(wio.routingTarget.chainId,
                                                          wio.chunkId,
                                                          wio.offset,
                                                          wio.length,
                                                          wio.chunkSize,
                                                          wio.data,
                                                          wio.buffer,
                                                          wio.userCtx));
        }
      }
      std::swap(wios_, wios2);
    }
  }

  auto res = co_await storageClient_.batchWrite(wios_, userInfo, options);
  storageExecLatency.addSample(SteadyClock::now() - start, kWriteTag);
  co_return res;
}

void PioV::finishIo(bool allowHoles) {
  if (wios_.empty()) {
    detail::concatIoRes(true, res_, rios_, allowHoles, hasChunkNotFound_);
  } else {
    detail::concatIoRes(false, res_, wios_, false, hasChunkNotFound_);
  }
  // for (size_t i = 0; i < res_.size(); ++i) {
  //   offs_[i] += std::max(res_[i], (ssize_t)0);
  // }
}
}  // namespace hf3fs::lib::agent
