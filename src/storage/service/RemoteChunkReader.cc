#include "RemoteChunkReader.h"

#include <cassert>
#include <cstring>
#include <fmt/format.h>
#include <folly/Likely.h>
#include <folly/experimental/coro/Collect.h>
#include <folly/io/async/Request.h>
#include <folly/logging/xlog.h>
#include <unordered_map>
#include <utility>
#include <vector>

#include "client/storage/StorageClient.h"
#include "client/storage/TargetSelection.h"
#include "common/utils/Coroutine.h"
#include "common/utils/ExponentialBackoffRetry.h"
#include "common/utils/RequestInfo.h"
#include "common/utils/Result.h"
#include "common/utils/Status.h"
#include "fbs/storage/Common.h"
#include "fmt/core.h"
#include "storage/service/Components.h"

#define LOG_AND_RETURN_ERROR(code, ...)    \
  do {                                     \
    auto msg = fmt::format(__VA_ARGS__);   \
    XLOG(ERR, msg);                        \
    co_return hf3fs::makeError(code, msg); \
  } while (0)

namespace hf3fs::storage {
namespace {
// let storage client stop retry if server is exiting.
class RequestInfo : public hf3fs::RequestInfo, folly::NonCopyableNonMovable {
 public:
  RequestInfo(RemoteChunkReader &remoteReader)
      : remoteReader_(remoteReader) {}

  static auto set(RemoteChunkReader &remoteReader) {
    return folly::ShallowCopyRequestContextScopeGuard(hf3fs::RequestInfo::token(),
                                                      std::make_unique<RequestInfo>(remoteReader));
  }

  std::string describe() const override { return "RemoteChunkRead"; }
  bool canceled() const override { return remoteReader_.isStopped(); }

 private:
  RemoteChunkReader &remoteReader_;
};
}  // namespace

CoTryTask<ChecksumInfo> RemoteChunkReader::read(const net::RDMABuf &buf,
                                                std::span<const SourceChunk> chunks,
                                                ServiceRequestContext &requestCtx) {
  auto guard = RequestInfo::set(*this);
  if (stopped_) {
    XLOGF(WARN, "Refuse read remote chunks request because server is stopping!");
    co_return makeError(RPCCode::kRequestRefused, "server is stopping");
  }

  if (UNLIKELY(buf.empty())) {
    LOG_AND_RETURN_ERROR(StorageClientCode::kInvalidArg, "empty buffer");
  }
  std::vector<client::IOBuffer> buffers;
  buffers.reserve(chunks.size());
  size_t offset = 0;
  for (const auto &chunk : chunks) {
    buffers.emplace_back(buf.subrange(offset, chunk.length));
    offset += chunk.length;
  }
  if (UNLIKELY(offset != buf.size())) {
    LOG_AND_RETURN_ERROR(StorageClientCode::kInvalidArg, "source chunks length {}, buf size {}", offset, buf.size());
  }

  std::vector<client::ReadIO> reads;
  reads.reserve(chunks.size());
  for (size_t i = 0; i < chunks.size(); i++) {
    auto &chunk = chunks[i];
    auto &subbuf = buffers[i];
    auto readIO = components_.remoteClient
                      ->createReadIO(chunk.chainId, chunk.chunkId, chunk.offset, chunk.length, subbuf.data(), &subbuf);
    // A copy holds its destination chunk lock during this read. Propagate source
    // throttling so the copy client can back off after the destination releases its lock.
    readIO.failFastIfBandwidthThrottled = true;
    reads.push_back(std::move(readIO));
  }

  auto options = client::ReadOptions();
  options.debug().set_inject_random_server_error(requestCtx.debugFlags.injectServerError());
  options.debug().set_inject_random_client_error(requestCtx.debugFlags.injectClientError());
  options.debug().set_max_num_of_injection_points(requestCtx.debugFlags.numOfInjectPtsBeforeFail);
  options.set_enableChecksum(true);
  auto res = co_await components_.remoteClient->batchRead(reads, requestCtx.userInfo, options);
  if (!res) {
    if (res.error().code() == StorageClientCode::kBandwidthThrottled) {
      CO_RETURN_ERROR(res);
    }
    LOG_AND_RETURN_ERROR(StorageClientCode::kServerError,
                         "read remote chunks failed, chunks [{}], result {}",
                         fmt::join(chunks.begin(), chunks.end(), ", "),
                         res.error());
  }

  auto checksum = ChecksumInfo{};
  auto checksumType = components_.config.remote_storage_client().chunk_checksum_type();
  for (size_t i = 0; i < chunks.size(); i++) {
    const auto &read = reads[i];
    const auto &chunk = chunks[i];
    if (read.statusCode() != StatusCode::kOK && read.statusCode() != StorageClientCode::kChunkNotFound) {
      if (read.statusCode() == StorageClientCode::kBandwidthThrottled) {
        co_return makeError(read.result.lengthInfo.error());
      }
      if (read.result.lengthInfo.error().code() == StorageClientCode::kRequestCanceled) {
        assert(stopped_);
        co_return makeError(RPCCode::kRequestRefused, "server is stopping");
      }
      LOG_AND_RETURN_ERROR(StorageClientCode::kServerError,
                           "read remote chunk failed, chunk {}, result {}",
                           chunk,
                           read.status());
    }

    auto readVer = read.status().isOK() ? read.result.commitVer : ChunkVer{0};
    if (readVer != chunk.chunkVer) {
      LOG_AND_RETURN_ERROR(StorageClientCode::kChunkVersionChanged,
                           "remote chunk {} version changed, {} != {}",
                           chunk,
                           readVer,
                           chunk.chunkVer);
    }
    auto rsize = read.result.lengthInfo.value_or(0);
    if (rsize > chunk.length) {
      XLOGF(DFATAL, "Read chunk get more data than expected, {}, {}", chunk, read.result);
      co_return makeError(StorageClientCode::kFoundBug);
    }
    if (rsize) {
      if (read.result.checksum.type == ChecksumType::NONE) {
        XLOGF(DFATAL, "Checksum not set");
        co_return makeError(StorageClientCode::kFoundBug);
      }
      auto result = checksum.combine(read.result.checksum, rsize);
      if (!result) {
        LOG_AND_RETURN_ERROR(StorageClientCode::kServerError, "Failed to combine checksum, error: {}", result.error());
      }
    }
    if (rsize < chunk.length) {
      auto ptr = buffers[i].data() + rsize;
      auto length = chunk.length - rsize;
      memset(ptr, 0, length);
      auto result = checksum.combine(ChecksumInfo::create(checksumType, ptr, length), length);
      if (!result) {
        LOG_AND_RETURN_ERROR(StorageClientCode::kServerError, "Failed to combine checksum, error: {}", result.error());
      }
    }
  }

  co_return checksum;
}

}  // namespace hf3fs::storage
