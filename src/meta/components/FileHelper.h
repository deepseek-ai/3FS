#pragma once

#include <chrono>
#include <fmt/core.h>
#include <folly/SharedMutex.h>
#include <folly/Synchronized.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/Mutex.h>
#include <folly/experimental/coro/SharedMutex.h>
#include <map>
#include <memory>
#include <optional>
#include <utility>

#include "client/mgmtd/ICommonMgmtdClient.h"
#include "client/storage/StorageClient.h"
#include "common/utils/BackgroundRunner.h"
#include "common/utils/CPUExecutorGroup.h"
#include "common/utils/Coroutine.h"
#include "common/utils/Duration.h"
#include "common/utils/Semaphore.h"
#include "common/utils/UtcTime.h"
#include "fbs/meta/Common.h"
#include "fbs/meta/Service.h"
#include "meta/base/Config.h"
#include "meta/store/Inode.h"

namespace hf3fs::blobdir {
class BlobDirectory;
}  // namespace hf3fs::blobdir

namespace hf3fs::meta::server {

using FsStatus = StatFsRsp;

class FileHelper {
 public:
  using RetryOptions = storage::client::RetryOptions;

  FileHelper(const Config &config,
             std::shared_ptr<hf3fs::client::ICommonMgmtdClient> mgmtdClient,
             std::shared_ptr<storage::client::StorageClient> storageClient);

  ~FileHelper() { stopAndJoin(); }

  // Construct the blob-directory facade over `client` when it can serve blob directory
  // operations — a CR-protocol client (StorageClientImpl) or the blob backend, mirroring
  // BlobDirectory's constructor contract. Returns nullptr for anything else (e.g. the
  // in-memory client in unit tests), where constructing BlobDirectory would abort the
  // process; callers keep the null and fail blob operations with a clean error instead.
  static std::shared_ptr<blobdir::BlobDirectory> createBlobDirectory(
      std::shared_ptr<storage::client::StorageClient> client);

  void start(CPUExecutorGroup &exec);
  void stopAndJoin();

  CoTryTask<uint64_t> queryLength(const UserInfo &userInfo, const Inode &inode, bool *hasHole = nullptr);

  // EOF of a file whose data ends in the chunk containing offset anchor-1, from a
  // single point read of that chunk. A missing, empty or short (< anchor) tail
  // returns nullopt: that chunk holds nothing at or above the anchor. `timeout`
  // bounds the read below the default operation timeout.
  CoTryTask<std::optional<uint64_t>> queryTailLength(const UserInfo &userInfo,
                                                     const Inode &inode,
                                                     uint64_t anchor,
                                                     std::optional<Duration> timeout = std::nullopt);

  // The caller validates unlink/immutable state before handing off the deleted inode's layout.
  CoTryTask<size_t> remove(storage::client::StorageClient &storageClient,
                           const GcFile &file,
                           RetryOptions retry,
                           uint32_t removeChunksBatchSize);

  // Storage-side emptiness check for non-recursive blob-directory removal.
  CoTryTask<bool> containsAnyBlob(const UserInfo &userInfo, const Inode &inode);

  CoTryTask<FsStatus> statFs(const UserInfo &userInfo, std::chrono::milliseconds cacheDuration);

  std::optional<FsStatus> cachedFsStatus() const { return cachedFsStatus_.rlock()->status_; }

  struct GcSpaceStatus {
    std::optional<double> minFreeRatio;
    std::optional<double> maxUsedRatio;
    bool complete = false;
    size_t historyNodes = 0;
  };
  GcSpaceStatus gcSpaceStatus();

 private:
  friend class TestFileHelperStatFs;

  CoTryTask<void> updateStatFs();

  const Config &config_;
  Semaphore queryLengthSemaphore_;
  Semaphore queryTailSemaphore_;
  std::shared_ptr<hf3fs::client::ICommonMgmtdClient> mgmtdClient_;
  std::shared_ptr<storage::client::StorageClient> storageClient_;
  // Constructed once at startup over storageClient_ and reused by every rmdir emptiness
  // probe; null when the client cannot serve blob directories (createBlobDirectory).
  std::shared_ptr<blobdir::BlobDirectory> blobDir_;

  struct CachedFsStatus {
    RelativeTime update_;
    std::optional<FsStatus> status_;
  };

  struct SpaceSample {
    RelativeTime update;
    std::vector<storage::SpaceInfo> disks;  // Invalid disks are removed before caching.
    bool fresh = false;  // Updated in the latest statfs round; needed when history reuse is disabled.
  };
  folly::Synchronized<std::map<flat::NodeId, SpaceSample>> spaceSamples_;

  std::unique_ptr<BackgroundRunner> bgRunner_;
  folly::Synchronized<CachedFsStatus> cachedFsStatus_;
  // Unregister the callback before destroying the semaphore.
  std::unique_ptr<ConfigCallbackGuard> configGuard_;
};

}  // namespace hf3fs::meta::server
