#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <folly/Function.h>
#include <folly/Likely.h>
#include <folly/logging/xlog.h>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "client/mgmtd/ICommonMgmtdClient.h"
#include "client/storage/StorageClient.h"
#include "common/app/NodeId.h"
#include "common/kv/IKVEngine.h"
#include "common/kv/ITransaction.h"
#include "common/kv/WithTransaction.h"
#include "common/monitor/Recorder.h"
#include "common/utils/BackgroundRunner.h"
#include "common/utils/CPUExecutorGroup.h"
#include "common/utils/ConfigBase.h"
#include "common/utils/Coroutine.h"
#include "common/utils/Duration.h"
#include "common/utils/PriorityCoroutinePool.h"
#include "common/utils/Result.h"
#include "common/utils/UtcTime.h"
#include "core/user/UserStoreEx.h"
#include "fbs/core/user/User.h"
#include "fbs/meta/Common.h"
#include "fbs/meta/Schema.h"
#include "fdb/FDBRetryStrategy.h"
#include "fmt/core.h"
#include "meta/base/Config.h"
#include "meta/components/GcDirectoryPermits.h"
#include "meta/components/GcWorkerQueue.h"
#include "meta/components/InodeIdAllocator.h"
#include "meta/components/ReadSessionManager.h"
#include "meta/event/Event.h"
#include "meta/store/DirEntry.h"

namespace hf3fs::blobdir {
class BlobDirectory;
}  // namespace hf3fs::blobdir

namespace hf3fs::meta::server {

class FileHelper;
class GcLegacyQueues;
class GcQueues;
using ICommonMgmtdClient = hf3fs::client::ICommonMgmtdClient;

// Capture once per transaction attempt so file admission and checks use a consistent view.
struct GcSessionView {
  bool check = false;
  bool memory = false;
  SessionManager::SnapshotPtr snapshot{};

  bool usesMemory() const { return check && memory; }
  bool ready() const { return !usesMemory() || snapshot != nullptr; }
};

// GC facade owned by the meta server: delay policy, worker pools, storage removal, permission and
// orphan handling, and the transaction helpers the queues run on. Queue persistence, scheduling
// and file/blob execution live in GcQueues; GcDirectoryTask owns ordinary-directory traversal.
// Pre-v2 `GC-Node-*` directories are migrated by GcLegacyQueues.
class GcManager {
 public:
  GcManager(const Config &config,
            flat::NodeId nodeId,
            analytics::StructuredTraceLog<MetaEventTrace> &metaEventTraceLog,
            std::shared_ptr<kv::IKVEngine> kvEngine,
            std::shared_ptr<ICommonMgmtdClient> mgmtd,
            std::shared_ptr<InodeIdAllocator> idAlloc,
            std::shared_ptr<FileHelper> fileHelper,
            std::shared_ptr<SessionManager> sessionManager,
            std::shared_ptr<core::UserStoreEx> userStore,
            std::vector<std::shared_ptr<storage::client::StorageClient>> storageClients);
  ~GcManager();

  CoTryTask<void> init();

  void start();
  void stopAndJoin();

  // The fixed orphan path cannot be moved, deleted or unprotected through filesystem operations.
  bool isProtectedDirectory(InodeId id) const { return !id.isTreeRoot() && (id == trashDir_ || id == orphanDir_); }

  // now: the caller's clock sample for the ctime of a remaining link, so a transaction samples once.
  CoTryTask<void> removeEntry(IReadWriteTransaction &txn,
                              const DirEntry &entry,
                              Inode &inode,
                              GcInfo gcInfo,
                              std::optional<UtcTime> now = std::nullopt);

  // Required before starting GC with read protection. A result has one optional entry per inode;
  // nullopt means the owner did not answer and that file stays pending. An error means no inode
  // was answered.
  using ReadSessionCheckFunc = std::function<CoTryTask<ReadSessionManager::CheckResult>(std::vector<InodeId>)>;
  void setReadSessionCheck(ReadSessionCheckFunc check) { readSessionCheck_ = std::move(check); }

 private:
  friend class GcQueues;
  friend class GcDirectoryTask;
  friend class GcLegacyQueues;
  friend class TestGcQueues;
  friend class TestGcDirectoryBatch;
  friend class TestGcLegacyQueues;
  template <typename T>
  friend class TestGcManager;
  friend class TestFileHelperStatFs;

  // Metric lanes, orthogonal to the queues. Files are classified by length.
  enum class GcLane {
    DIRECTORY = 0,
    FILE_MEDIUM,
    FILE_LARGE,
    FILE_SMALL,
    BLOB_DIRECTORY,
    FILE_XLARGE,
  };

  // "instance" tag value used to break GC metrics down by lane
  static const char *instanceOf(GcLane lane) {
    switch (lane) {
      case GcLane::DIRECTORY:
        return "directory";
      case GcLane::FILE_MEDIUM:
        return "file_medium";
      case GcLane::FILE_LARGE:
        return "file_large";
      case GcLane::FILE_XLARGE:
        return "file_xlarge";
      case GcLane::FILE_SMALL:
        return "file_small";
      case GcLane::BLOB_DIRECTORY:
        return "blob_directory";
    }
    XLOGF(FATAL, "invalid GC lane {}", (int)lane);
  }

  // Metric lane and worker priority of a file batch. The file queue is a priority queue, so the
  // batch's priority byte drives both; priorities are ranges so tiers can be inserted later.
  struct FileLane {
    uint8_t priority;
    GcLane lane;
  };
  // Each priority starts its lane. The first lane also covers all lower priorities.
  static constexpr auto kFileLanes = std::to_array<FileLane>({{GcFilePriority::kXLarge, GcLane::FILE_XLARGE},
                                                              {GcFilePriority::kLarge, GcLane::FILE_LARGE},
                                                              {GcFilePriority::kMedium, GcLane::FILE_MEDIUM},
                                                              {GcFilePriority::kSmall, GcLane::FILE_SMALL}});
  static GcLane fileLaneOf(uint8_t priority);
  static GcWorkerPriority::Lane workerPriorityOf(uint8_t priority);

  static GcLane fileLane(uint64_t length, const GcConfig &config) {
    if (length < config.small_file_size()) return GcLane::FILE_SMALL;
    if (length < config.large_file_size()) return GcLane::FILE_MEDIUM;
    if (length < config.xlarge_file_size()) return GcLane::FILE_LARGE;
    return GcLane::FILE_XLARGE;
  }

  // One unit of work for the worker pools; `lane` selects the result metrics, `name` is for logs.
  struct GcJob {
    GcLane lane;
    std::string name;
    folly::Function<CoTryTask<void>()> job;
  };

  void refreshGcDelays();
  GcSessionView sessionView() const;

  static monitor::ValueRecorder gcFileDelayMs_;
  static monitor::ValueRecorder gcDirectoryDelayMs_;
  struct GcDelayState {
    Duration delay;
    bool fallback;
    bool usingHistory;
    bool operator==(const GcDelayState &) const = default;
  };
  // Last published base delays, for transition logging. Only initialization and the single
  // background refresher update policy state.
  std::optional<GcDelayState> fileDelayState_, directoryDelayState_;
  // Published entry delays: files include the read-protection floor, directories the
  // cluster-wide memory-session safety floor in both checking modes.
  // Directory dispatch requires a fresh snapshot; admitted tasks retain it while running.
  std::atomic<int64_t> gcFileDelayNs_{0};
  std::atomic<int64_t> gcDirectoryDelayNs_{0};
  std::atomic<int64_t> gcBlobDelayNs_{0};

  CoTryTask<void> initOrphanDirectories();
  CoTryTask<flat::UserAttr> getGcUser(flat::Uid uid);
  static bool directoryAclAllowsGc(const Acl &acl, const flat::UserAttr &user, bool checkRecursive);
  // Whether the entry was moved to the orphan directory.
  CoTryTask<bool> moveToOrphanIfNeeded(IReadWriteTransaction &txn,
                                       const DirEntry &entry,
                                       Inode &inode,
                                       const flat::UserAttr &user,
                                       const GcInfo &parentInfo);
  // remove all logical objects stored under a blob directory's chunk id prefix — both the index and
  // data namespaces, on every chain of the directory's layout — and return how many were removed
  // (0 means the sweep found nothing and the tombstone can be dropped). Runs through the
  // BlobDirectory protocol layer over one of the GC storage clients, so each object goes through
  // the backend's logical deletion state machine, never a physical prefix drop
  CoTryTask<size_t> scavengeBlobDirChunks(const Inode &inode);
  void logFileGc(const GcFile &file, size_t chunks, GcLane lane);
  void logDirectoryGc(const Inode &inode);

  CoTask<void> runGcJob(GcJob job);

  template <typename H>
  std::invoke_result_t<H, IReadWriteTransaction &> runReadWrite(H handler) {
    auto retry = kv::FDBRetryStrategy({1_s, 10, true});
    co_return co_await kv::WithTransaction(retry).run(kvEngine_->createReadWriteTransaction(), std::move(handler));
  }

  const Config &config_;
  std::atomic_bool stop_{false};
  std::unique_ptr<config::ConfigCallbackGuard> guard_;
  flat::NodeId nodeId_;
  // Set once after initialization commits, before serving requests or starting GC workers.
  InodeId trashDir_{};
  InodeId orphanDir_{};
  analytics::StructuredTraceLog<MetaEventTrace> &metaEventTraceLog_;
  std::shared_ptr<kv::IKVEngine> kvEngine_;
  std::shared_ptr<ICommonMgmtdClient> mgmtd_;
  std::shared_ptr<InodeIdAllocator> idAlloc_;
  std::shared_ptr<FileHelper> fileHelper_;
  std::shared_ptr<SessionManager> sessionManager_;
  ReadSessionCheckFunc readSessionCheck_;
  std::shared_ptr<core::UserStoreEx> userStore_;

  // Storage clients used for GC chunk removal. Round-robined per file so deletion load spreads across
  // them. Holds a single shared client by default (MetaServer::Config::num_gc_storage_clients == 0),
  // or the dedicated extra clients when configured.
  std::vector<std::shared_ptr<storage::client::StorageClient>> storageClients_;
  std::atomic<size_t> storageClientCounter_{0};

  std::shared_ptr<storage::client::StorageClient> pickStorageClient() {
    auto idx = storageClientCounter_.fetch_add(1, std::memory_order_relaxed) % storageClients_.size();
    return storageClients_[idx];
  }

  // Blob-directory facades over storageClients_, one each, constructed once at startup
  // (FileHelper::createBlobDirectory) and round-robined like the clients themselves.
  // Empty when the configured client type cannot serve blob directories — blob tombstone
  // sweeps then fail with an error and their GC entries stay queued.
  std::vector<std::shared_ptr<blobdir::BlobDirectory>> blobDirs_;
  std::atomic<size_t> blobDirCounter_{0};

  std::shared_ptr<blobdir::BlobDirectory> pickBlobDir() {
    if (UNLIKELY(blobDirs_.empty())) {
      return nullptr;
    }
    auto idx = blobDirCounter_.fetch_add(1, std::memory_order_relaxed) % blobDirs_.size();
    return blobDirs_[idx];
  }

  std::unique_ptr<CPUExecutorGroup> executor_;
  std::unique_ptr<BackgroundRunner> gcRunner_;
  std::unique_ptr<GcQueues> queues_;
  std::unique_ptr<GcLegacyQueues> legacy_;

  PriorityCoroutinePoolConfig gcFileWorkerConfig_;
  using FileWorkerPool = PriorityCoroutinePool<GcJob, GcWorkerQueue<GcJob>>;
  std::unique_ptr<FileWorkerPool> gcWorkers_;
  GcDirectoryPermits directoryPermits_;
  PriorityCoroutinePoolConfig gcDirWorkerConfig_;
  std::unique_ptr<PriorityCoroutinePool<GcJob>> gcDirWorkers_;
  std::mutex concurrencyMutex_;  // start() and the config callback both sync the pools.

  void syncConcurrency();
};

}  // namespace hf3fs::meta::server
