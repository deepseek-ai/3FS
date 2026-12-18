#include "meta/components/FileHelper.h"

#include <algorithm>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <fmt/core.h>
#include <folly/Likely.h>
#include <folly/Math.h>
#include <folly/experimental/coro/Collect.h>
#include <folly/futures/Future.h>
#include <folly/logging/xlog.h>
#include <linux/fs.h>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "client/blobdir/BlobDirectory.h"
#include "client/storage/StorageClient.h"
#include "client/storage/StorageClientImpl.h"
#include "client/storage/blob/StorageClientBlobImpl.h"
#include "common/app/NodeId.h"
#include "common/monitor/Recorder.h"
#include "common/utils/Coroutine.h"
#include "common/utils/Duration.h"
#include "common/utils/RequestInfo.h"
#include "common/utils/Result.h"
#include "common/utils/SemaphoreGuard.h"
#include "common/utils/UtcTime.h"
#include "fbs/meta/FileOperation.h"
#include "fbs/meta/Schema.h"

#define GET_RAW_ROUTING_INFO()                                  \
  auto routingInfo = mgmtdClient_->getRoutingInfo();            \
  if (!routingInfo || !routingInfo->raw()) {                    \
    XLOGF(ERR, "RoutingInfo not ready");                        \
    co_return makeError(MgmtdClientCode::kRoutingInfoNotReady); \
  }                                                             \
  auto rawRoutingInfo = routingInfo->raw()

namespace hf3fs::meta::server {

namespace {

flat::UserInfo metaStorageUserInfo(const flat::UserInfo &userInfo) {
  auto storageUserInfo = userInfo;
  storageUserInfo.uid = storage::kMetaUid;
  return storageUserInfo;
}

// Only server-side FileHelper queries install this deadline; shared FileOperation
// and client-side storage calls retain their existing cancellation policy.
class RequestInfo final : public hf3fs::RequestInfo {
 public:
  explicit RequestInfo(SteadyTime deadline)
      : deadline_(deadline),
        parent_(folly::RequestContext::saveContext()) {}

  static auto set(Duration timeout) {
    using Guard = std::optional<folly::ShallowCopyRequestContextScopeGuard>;
    if (timeout == 0_s) return Guard{};
    return Guard(std::in_place, token(), std::make_unique<RequestInfo>(SteadyClock::now() + timeout));
  }

  std::string describe() const override { return "Meta FileHelper query"; }
  bool canceled() const override {
    if (SteadyClock::now() >= deadline_) return true;
    auto parentInfo = parent_ ? dynamic_cast<hf3fs::RequestInfo *>(parent_->getContextData(token())) : nullptr;
    return parentInfo && parentInfo->canceled();
  }

 private:
  const SteadyTime deadline_;
  const std::shared_ptr<folly::RequestContext> parent_;
};

}  // namespace

FileHelper::FileHelper(const Config &config,
                       std::shared_ptr<hf3fs::client::ICommonMgmtdClient> mgmtdClient,
                       std::shared_ptr<storage::client::StorageClient> storageClient)
    : config_(config),
      queryLengthSemaphore_(config.query_length_concurrency(), kMaxMetaConcurrency),
      queryTailSemaphore_(config.query_tail_concurrency(), kMaxMetaConcurrency),
      mgmtdClient_(std::move(mgmtdClient)),
      storageClient_(std::move(storageClient)),
      blobDir_(createBlobDirectory(storageClient_)),
      configGuard_(config_.addCallbackGuard([this] {
        auto target = config_.query_length_concurrency();
        if (target != queryLengthSemaphore_.getUsableTokens()) {
          queryLengthSemaphore_.changeUsableTokens(target);
        }
        target = config_.query_tail_concurrency();
        if (target != queryTailSemaphore_.getUsableTokens()) {
          queryTailSemaphore_.changeUsableTokens(target);
        }
      })) {}

std::shared_ptr<blobdir::BlobDirectory> FileHelper::createBlobDirectory(
    std::shared_ptr<storage::client::StorageClient> client) {
  // The same wiring test BlobDirectory's constructor applies: the index namespace needs
  // a raw CR client (StorageClientImpl), either the wired client itself or the blob
  // backend's underlying one. The constructor aborts on anything else, so gate it here.
  auto *blobImpl = dynamic_cast<storage::client::blob::StorageClientBlobImpl *>(client.get());
  auto *rawClient = blobImpl != nullptr ? &blobImpl->getRawClient() : client.get();
  if (dynamic_cast<storage::client::StorageClientImpl *>(rawClient) == nullptr) {
    XLOGF(WARN, "storage client is not a CR or blob client, blob directory operations are unavailable");
    return nullptr;
  }
  return std::make_shared<blobdir::BlobDirectory>(std::move(client));
}

CoTryTask<bool> FileHelper::containsAnyBlob(const UserInfo &userInfo, const Inode &inode) {
  if (UNLIKELY(blobDir_ == nullptr)) {
    // fail the rmdir (the directory is preserved) instead of guessing emptiness
    co_return makeError(StatusCode::kInvalidConfig, "meta storage client cannot serve blob directories");
  }
  // a newer directory format may keep blobs outside the ranges this probe scans: fail the
  // rmdir rather than report a non-empty directory as empty
  CO_RETURN_ON_ERROR(blobdir::BlobDirectory::checkDirFormat(inode));
  auto requestGuard = RequestInfo::set(config_.operation_timeout());
  // Inherit the same storage-client RPC timeout/retry settings as queryLength
  // (sync). Do not use GC's longer retry_remove_chunks override for this probe.
  auto storageUserInfo = metaStorageUserInfo(userInfo);
  co_return co_await blobDir_->containsAnyBlob(storageUserInfo, inode.id, inode.asDirectory().layout);
}

namespace {

FileOperation::Recorder recorder("meta_server");
monitor::CountRecorder queryLengthQueueTimeouts("meta_server.query_length_queue_timeout");
monitor::OperationRecorder tailLengthResolve("meta_server.lazy_eof.resolve", std::nullopt, true);

template <typename T>
constexpr folly::ordering compare(const T &a, const T &b) {
  return a < b ? folly::ordering::lt : a > b ? folly::ordering::gt : folly::ordering::eq;
}

auto findMinMax(auto &&map) {
  auto min = map.begin();
  auto max = map.begin();
  for (auto iter = std::next(map.begin()); iter != map.end(); iter++) {
    if (min->second > iter->second) {
      min = iter;
    }
    if (max->second < iter->second) {
      max = iter;
    }
  }
  return std::make_pair(min, max);
}

}  // namespace

void FileHelper::start(CPUExecutorGroup &exec) {
  bgRunner_ = std::make_unique<BackgroundRunner>(&exec.pickNext());
  bgRunner_->start(
      "statFs",
      [&]() -> CoTask<void> {
        auto cached = *cachedFsStatus_.rlock();
        if (cached.status_.has_value() && RelativeTime::now() - cached.update_ < config_.statfs_update_interval() &&
            RelativeTime::now() - cached.update_ < config_.statfs_cache_time()) {
          // don't need update statFs
          co_return;
        }
        co_await updateStatFs();
      },
      []() { return 200_ms; });
}

void FileHelper::stopAndJoin() {
  if (bgRunner_) {
    folly::coro::blockingWait(bgRunner_->stopAll());
    bgRunner_.reset();
  }
}

CoTryTask<uint64_t> FileHelper::queryLength(const UserInfo &userInfo, const Inode &inode, bool *hasHole) {
  SemaphoreGuard permit(queryLengthSemaphore_);
  if (!co_await permit.coTryWaitFor(config_.query_length_queue_timeout())) {
    queryLengthQueueTimeouts.addSample(1);
    co_return makeError(MetaCode::kOperationTimeout, "timed out waiting for meta query length concurrency permit");
  }
  auto requestGuard = RequestInfo::set(config_.operation_timeout());
  GET_RAW_ROUTING_INFO();
  auto storageUserInfo = metaStorageUserInfo(userInfo);
  FileOperation fop(*storageClient_, *rawRoutingInfo, storageUserInfo, inode, recorder);
  auto queryResult = co_await fop.queryChunks(hasHole != nullptr, config_.dynamic_stripe());
  CO_RETURN_ON_ERROR(queryResult);

#define QUERY_DETAIL                                                                                            \
  "file {}, length {}, chunk num {}, total chunk length {}, total chunk num {}", inode.id, queryResult->length, \
      chunkNum, queryResult->totalChunkLen, queryResult->totalNumChunks

  if (hasHole != nullptr) {
    auto chunkNum = folly::divCeil(queryResult->length, inode.asFile().layout.chunkSize.u64());
    *hasHole = queryResult->length != queryResult->totalChunkLen || chunkNum != queryResult->totalNumChunks;
    if (*hasHole) {
      XLOGF(ERR, "FileHelper found hole in " QUERY_DETAIL);
    } else {
      XLOGF(DBG, "FileHelper check hole for " QUERY_DETAIL);
    }
  }
  XLOGF(DBG, "FileHelper query length for {}, {}.", inode.id, queryResult->length);
#undef QUERY_DETAIL

  co_return queryResult->length;
}

CoTryTask<std::optional<uint64_t>> FileHelper::queryTailLength(const UserInfo &userInfo,
                                                               const Inode &inode,
                                                               uint64_t anchor,
                                                               std::optional<Duration> timeout) {
  auto record = tailLengthResolve.record();
  if (!inode.isFile()) {
    record.reportWithCode(MetaCode::kNotFile);
    co_return makeError(MetaCode::kNotFile);
  }
  SemaphoreGuard permit(queryTailSemaphore_);
  if (!co_await permit.coTryWaitFor(config_.query_length_queue_timeout())) {
    queryLengthQueueTimeouts.addSample(1);
    record.reportWithCode(MetaCode::kOperationTimeout);
    co_return makeError(MetaCode::kOperationTimeout, "timed out waiting for meta query tail concurrency permit");
  }
  auto requestGuard = RequestInfo::set(timeout.value_or(config_.operation_timeout()));
  auto routing = mgmtdClient_->getRoutingInfo();
  if (!routing || !routing->raw()) {
    record.reportWithCode(MgmtdClientCode::kRoutingInfoNotReady);
    co_return makeError(MgmtdClientCode::kRoutingInfoNotReady);
  }
  auto rawRoutingInfo = routing->raw();
  auto probe = inode;
  probe.asFile().length = anchor;
  auto storageUserInfo = metaStorageUserInfo(userInfo);
  FileOperation fop(*storageClient_, *rawRoutingInfo, storageUserInfo, probe, recorder);
  auto tail = co_await fop.queryTailChunkLength();
  record.reportWithCode(tail ? StatusCode::kOK : tail.error().code());
  CO_RETURN_ON_ERROR(tail);
  if (!tail->has_value() || **tail == 0) co_return std::nullopt;
  // queryTailChunkLength validated the layout/chunk size before returning a tail.
  const auto &layout = probe.asFile().layout;
  const auto length = layout.tailChunk(anchor) * layout.chunkSize.u64() + **tail;
  if (length < anchor) co_return std::nullopt;
  co_return std::optional<uint64_t>(length);
}

CoTryTask<size_t> FileHelper::remove(storage::client::StorageClient &storageClient,
                                     const GcFile &file,
                                     RetryOptions retry,
                                     uint32_t removeChunksBatchSize) {
  GET_RAW_ROUTING_INFO();
  auto storageUserInfo = UserInfo(storage::kMetaUid, Gid(0));
  size_t total = 0;
  for (const auto *layout : {&file.layout, file.secondaryLayout ? &*file.secondaryLayout : nullptr}) {
    if (!layout) break;
    while (true) {
      auto result =
          co_await FileOperation::removeChunks(storageClient,
                                               *rawRoutingInfo,
                                               storageUserInfo,
                                               file.id,
                                               *layout,
                                               layout == &file.layout && config_.dynamic_stripe() ? file.dynStripe : 0,
                                               0,
                                               removeChunksBatchSize,
                                               retry,
                                               recorder);
      CO_RETURN_ON_ERROR(result);
      auto [removed, more] = *result;
      total += removed;
      if (!more) break;
      XLOGF(DBG, "File {} has more chunks to remove after removed {} chunks", file.id, removed);
    }
  }

  co_return total;
}

CoTryTask<FsStatus> FileHelper::statFs(const UserInfo &userInfo, std::chrono::milliseconds cacheDuration) {
  auto cached = *cachedFsStatus_.rlock();
  if (!cached.status_.has_value() || RelativeTime::now() - cached.update_ > config_.statfs_cache_time()) {
    if (UNLIKELY(!bgRunner_)) {
      XLOGF(DFATAL, "FileHelper not started");
      co_return makeError(MetaCode::kFoundBug, "FileHelper not started!");
    }
    co_return makeError(StorageClientCode::kResourceBusy, "cached statfs outdate, try again");
  }
  co_return *cached.status_;
}

namespace {
using BackupTargetRange = std::optional<std::pair<uint64_t, uint64_t>>;

bool isBackupDisk(const storage::SpaceInfo &disk, const BackupTargetRange &range) {
  return range && !disk.targetIds.empty() && std::all_of(disk.targetIds.begin(), disk.targetIds.end(), [&](auto id) {
           return id >= range->first && id < range->second;
         });
}

}  // namespace

FileHelper::GcSpaceStatus FileHelper::gcSpaceStatus() {
  auto routing = mgmtdClient_->getRoutingInfo();
  if (!routing || !routing->raw()) return {};
  const auto ttl = config_.gc().space_sample_ttl();
  const auto maxAge = ttl > 0_s ? ttl : config_.statfs_cache_time();
  const auto backupRange = config_.balanced_chain_allocator().backupTargetIdRange();
  auto samples = spaceSamples_.wlock();
  const auto now = RelativeTime::now();
  const auto &nodes = routing->raw()->nodes;
  std::erase_if(*samples, [&](const auto &entry) {
    const auto node = nodes.find(entry.first);
    return node == nodes.end() || node->second.type != flat::NodeType::STORAGE ||
           node->second.status == flat::NodeStatus::DISABLED;
  });

  GcSpaceStatus space;
  space.complete = true;
  for (const auto &[id, node] : nodes) {
    if (node.type != flat::NodeType::STORAGE || node.status == flat::NodeStatus::DISABLED) continue;
    const bool active = node.status == flat::NodeStatus::HEARTBEAT_CONNECTED;
    const auto it = samples->find(id);
    if (it == samples->end() || now - it->second.update > maxAge || (ttl == 0_s && (!active || !it->second.fresh))) {
      if (active) space.complete = false;
      continue;
    }
    const auto &sample = it->second;
    space.historyNodes += !active || !sample.fresh;
    for (const auto &disk : sample.disks) {
      if (isBackupDisk(disk, backupRange)) continue;
      space.minFreeRatio = std::min(space.minFreeRatio.value_or(1), static_cast<double>(disk.free) / disk.capacity);
      // Compute used bytes directly to preserve inclusive step boundaries.
      space.maxUsedRatio =
          std::max(space.maxUsedRatio.value_or(0), static_cast<double>(disk.capacity - disk.free) / disk.capacity);
    }
  }
  space.complete = space.complete && space.minFreeRatio.has_value();
  return space;
}

CoTryTask<void> FileHelper::updateStatFs() {
  static constexpr double kTiB = 1ULL << 40;
  const auto backupRange = config_.balanced_chain_allocator().clone().backupTargetIdRange();

  using TimedReply = std::pair<RelativeTime, Result<storage::SpaceInfoRsp>>;
  auto query = [this](storage::NodeId id) -> CoTask<TimedReply> {
    auto result = co_await storageClient_->querySpaceInfo(id);
    co_return TimedReply{RelativeTime::now(), std::move(result)};
  };
  std::vector<CoTask<TimedReply>> reqs;
  auto routing = mgmtdClient_->getRoutingInfo();
  if (!routing || !routing->raw()) co_return makeError(MgmtdClientCode::kRoutingInfoNotReady);
  auto nodes = routing->getNodeBy(flat::selectNodeByType(flat::NodeType::STORAGE) && flat::selectActiveNode());
  for (const auto &node : nodes) {
    reqs.push_back(query(storage::NodeId(node.app.nodeId)));
  }

  uint64_t cap = 0;
  uint64_t free = 0;
  auto results = co_await folly::coro::collectAllRange(std::move(reqs));
  std::map<flat::NodeId, size_t> nodesFree;
  std::map<std::pair<flat::NodeId, std::string>, size_t> pathFree;
  for (size_t i = 0; i < nodes.size(); i++) {
    const auto &node = nodes.at(i);
    auto &result = results.at(i).second;
    if (result.hasError()) {
      XLOGF(ERR, "FileHelper statFs: failed to querySpaceInfo of {}, error {}", node, result.error());
      continue;
    }

    auto &disks = result->spaceInfos;
    std::erase_if(disks, [&](const auto &disk) {
      const bool invalid = disk.capacity == 0;
      XLOGF_IF(DFATAL,
               invalid,
               "FileHelper statFs: invalid disk space, node {}, path {}, capacity {}, free {}",
               node.app.nodeId,
               disk.path,
               disk.capacity,
               disk.free);
      return invalid;
    });
    for (auto &space : disks) {
      // Storage samples filesystem free and reusable/preallocated bytes separately.
      // Normalize their sum before either statfs or GC consumes it, including backup disks.
      XLOGF_IF(WARN,
               space.free > space.capacity,
               "FileHelper statFs: clamp logical free space, node {}, path {}, capacity {}, free {}",
               node.app.nodeId,
               space.path,
               space.capacity,
               space.free);
      space.free = std::min(space.free, space.capacity);
      // SpaceInfo describes an entire disk. Mixed disks and disks without target
      // IDs cannot be classified as dedicated backup disks from this response.
      if (isBackupDisk(space, backupRange)) {
        XLOGF(DBG, "FileHelper statFs: skip backup disk, node {}, path {}", node.app.nodeId, space.path);
        continue;
      }
      XLOGF(DBG,
            "FileHelper statFs: node {}, path {}, cap {:.1f}TiB, free {:.1f}TiB",
            node.app.nodeId,
            space.path,
            space.capacity / kTiB,
            space.free / kTiB);
      cap += space.capacity;
      free += space.free;
      nodesFree[node.app.nodeId] += space.free;
      pathFree[std::make_pair(node.app.nodeId, space.path)] = space.free;
    }
  }

  {
    auto samples = spaceSamples_.wlock();
    for (auto &[id, sample] : *samples) sample.fresh = false;
    for (size_t i = 0; i < nodes.size(); ++i) {
      auto &[sampleTime, result] = results[i];
      if (result && !result->spaceInfos.empty()) {
        samples->insert_or_assign(nodes[i].app.nodeId, SpaceSample{sampleTime, std::move(result->spaceInfos), true});
      }
    }
  }
  // log space info (only current successful replies; GC history never inflates statfs totals).
  if (!pathFree.empty()) {
    auto status = cachedFsStatus_.rlock()->status_;
    if (status) {
      XLOGF(INFO,
            "FileHelper statFs: cap {:.1f}TiB, free {:.1f}TiB, prev free {:.1f}TiB, free diff {:.1f}TiB",
            cap / kTiB,
            free / kTiB,
            status->free / kTiB,
            ((int64_t)free - (int64_t)status->free) / kTiB);
    } else {
      XLOGF(INFO, "FileHelper statFs: cap {:.1f}TiB, free {:.1f}TiB", cap / kTiB, free / kTiB);
    }

    auto threshold = config_.statfs_space_imblance_threshold();
    auto [minNode, maxNode] = findMinMax(nodesFree);
    auto avgNodeCap = cap / nodesFree.size();
    auto nodeDiff = (double)(maxNode->second - minNode->second) / avgNodeCap * 100.0;
    auto nodeMsg = fmt::format("{} {:.1f}TiB free, {} {:.1f}TiB free, avgNodeCap {:.1f}TiB, diff {:.3f}%",
                               minNode->first,
                               minNode->second / kTiB,
                               maxNode->first,
                               maxNode->second / kTiB,
                               avgNodeCap / kTiB,
                               nodeDiff);
    if (nodeDiff > threshold) {
      XLOGF(WARN, "FileHelper statFs: node space utilization imblance, {}", nodeMsg);
    } else {
      XLOGF(INFO, "FileHelper statFs: {}", nodeMsg);
    }

    auto [minPath, maxPath] = findMinMax(pathFree);
    auto avgPathCap = cap / pathFree.size();
    auto pathDiff = (double)(maxPath->second - minPath->second) / avgPathCap * 100.0;
    auto pathMsg = fmt::format("{}:{} {:.1f}TiB free, {}:{} {:.1f}TiB free, avgPathCap {:.1f}TiB, diff {:.3f}%",
                               minPath->first.first,
                               minPath->first.second,
                               minPath->second / kTiB,
                               maxPath->first.first,
                               maxPath->first.second,
                               maxPath->second / kTiB,
                               avgPathCap / kTiB,
                               pathDiff);
    if (pathDiff > threshold) {
      XLOGF(WARN, "FileHelper statFs: disk space utilization imblance, {}", pathMsg);
    } else {
      XLOGF(INFO, "FileHelper statFs: {}", pathMsg);
    }
  }

  auto guard = cachedFsStatus_.wlock();
  guard->update_ = RelativeTime::now();
  guard->status_ = FsStatus(cap, cap - free, free);

  co_return Void{};
}
}  // namespace hf3fs::meta::server
