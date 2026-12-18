#include <cassert>
#include <folly/container/Enumerate.h>
#include <folly/lang/Bits.h>
#include <folly/logging/xlog.h>
#include <optional>
#include <vector>

#include "client/storage/StorageClient.h"
#include "client/storage/StorageClientTxn.h"
#include "client/storage/blob/Blob.h"
#include "client/storage/blob/Helper.h"
#include "client/storage/blob/StorageClientBlobImpl.h"
#include "common/utils/Coroutine.h"
#include "common/utils/Result.h"
#include "common/utils/Status.h"
#include "common/utils/StatusCode.h"
#include "common/utils/UtcTime.h"
#include "common/utils/Uuid.h"
#include "fbs/storage/Common.h"
#include "fmt/core.h"

namespace hf3fs::storage::client::blob {
GCIO StorageClientBlobImpl::createGCIO(ChainId chainId, ChunkId blobId, GcInfo gcInfo, void *userCtx) {
  return GCIO(nextRequestId(), chainId, std::move(blobId), std::move(gcInfo), userCtx);
}

CoTryTask<void> StorageClientBlobImpl::gcImpl(ExecutionContextWrapper &context, const GCIO &gc) {
  if (!isBlobId(gc.chunkId)) {
    co_return makeError(StorageClientCode::kInvalidArg);
  }
  if (gc.gcInfo.gcEtag.empty()) {
    co_return makeError(StorageClientCode::kInvalidArg);
  }

  auto gcInfo = gc.gcInfo;
  if (gc.retry) {
    // reload gcInfo
    auto crResult = co_await readCR(context, gc.chainId(), gc.chunkId, 0, 0, net::RDMABuf{}, READ_GC);
    CO_RETURN_ON_ERROR(crResult);
    if (!crResult->gcInfo) {
      co_return Void{};
    }
    gcInfo = *crResult->gcInfo;
  }
  gc.retry = true;

  auto blobId = gc.chunkId;
  if (!gcInfo.started) {
    CO_RETURN_ON_ERROR(co_await startGC(context, gc.chainId(), gc.chunkId, gcInfo));
  }
  CO_RETURN_ON_ERROR(co_await removeECFragments(context, gc.chainId(), gc.chunkId, gcInfo));
  CO_RETURN_ON_ERROR(co_await removeGC(context, gc.chainId(), blobId, gcInfo));

  co_return Void{};
}

CoTryTask<void> StorageClientBlobImpl::batchGC(std::span<GCIO> gcIOs,
                                               const flat::UserInfo &userInfo,
                                               const txn::TransactionOptions &options,
                                               std::vector<GCIO *> *failedIOs) {
  co_await startTransactions(MethodType::batchGC,
                             gcIOs,
                             &StorageClientBlobImpl::gcImpl,
                             userInfo,
                             options,
                             noop,
                             failedIOs);
  co_return Void{};
}

}  // namespace hf3fs::storage::client::blob