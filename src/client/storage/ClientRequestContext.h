#pragma once

#include <atomic>
#include <fmt/core.h>
#include <folly/Conv.h>
#include <folly/Random.h>
#include <folly/concurrency/ConcurrentHashMap.h>
#include <string>

#include "client/storage/StorageClient.h"
#include "client/storage/StorageClientMetrics.h"
#include "common/monitor/ScopedMetricsWriter.h"
#include "common/utils/Duration.h"
#include "fbs/storage/Common.h"

namespace hf3fs::storage::client {

using TargetOnChain = std::tuple<TargetId, ChainId, ChainVer>;

class ClientRequestContext {
  static constexpr auto kMetricUserTag = monitor::TagKey::kUid;

 public:
  // The tag sets are deterministic functions of (methodType, uid). Building them from scratch on
  // every request context (5 tag sets, ~12 string pairs) showed up hot in profiles, so cache them
  // in a global map. Entries are never erased: the cardinality is bounded by
  // #method types x #distinct uids, same as the per-tag recorder maps in monitor::Recorder.
  struct RequestTagSets {
    monitor::TagSet request;
    monitor::TagSet user;
    monitor::TagSet rdmaTx;
    monitor::TagSet inlineTx;
    monitor::TagSet mixedTx;
  };

  static const RequestTagSets &getCachedTagSets(StorageClient::MethodType methodType, flat::Uid uid) {
    static folly::ConcurrentHashMap<uint64_t, std::unique_ptr<RequestTagSets>> cache;
    uint64_t key = (static_cast<uint64_t>(methodType) << 32) | uid.toUnderType();
    auto iter = cache.find(key);
    if (UNLIKELY(iter == cache.end())) {
      auto tagSets = std::make_unique<RequestTagSets>();
      tagSets->request = monitor::instanceTagSet(std::string{magic_enum::enum_name(methodType)});
      tagSets->user = tagSets->request.newTagSet(kMetricUserTag, fmt::to_string(uid));
      tagSets->rdmaTx = tagSets->user.newTagSet(monitor::TagKey::kTag, "rdmaTx");
      tagSets->inlineTx = tagSets->user.newTagSet(monitor::TagKey::kTag, "inlineTx");
      tagSets->mixedTx = tagSets->user.newTagSet(monitor::TagKey::kTag, "mixedTx");
      // insert() returns the existing entry if another thread won the race.
      iter = std::move(cache.insert(key, std::move(tagSets)).first);
    }
    // Values are heap-allocated and never erased, so the reference remains valid after the
    // iterator (hazard pointer) is released.
    return *iter->second;
  }

  ClientRequestContext(const StorageClient::MethodType &methodType,
                       const flat::UserInfo &userInfo,
                       const DebugOptions *debugOptions,
                       const StorageClient::Config &clientConfig,
                       size_t numOps = 1,
                       uint32_t retryCount = 0,
                       Duration requestTimeout = Duration::zero(),
                       ClientRequestContext *parentRequest = nullptr)
      : methodType(methodType),
        userInfo(userInfo),
        tagSets_(getCachedTagSets(methodType, userInfo.uid)),
        requestTagSet(tagSets_.request),
        userTagSet(tagSets_.user),
        rdmaTxTagSet(tagSets_.rdmaTx),
        inlineTxTagSet(tagSets_.inlineTx),
        mixedTxTagSet(tagSets_.mixedTx),
        debugOptions_(debugOptions),
        clientConfig(clientConfig),
        enableBatchReadRDMAPull(clientConfig.enable_batch_read_rdma_pull()),
        enableWriteRDMABufferCheck(clientConfig.enable_write_rdma_buffer_check()),
        userCallId(nextUserCallId()),
        retryCount(retryCount),
        debugFlags(debugOptions ? debugOptions->toDebugFlags() : DebugFlags{}),
        requestTimeout(requestTimeout),
        userCalls(concurrent_user_calls,
                  atomic_concurrent_user_calls[static_cast<size_t>(methodType)].value,
                  1,
                  userTagSet),
        pendingOps(num_pending_ops, atomic_num_pending_ops[static_cast<size_t>(methodType)].value, numOps, userTagSet),
        overallLatency(overall_latency, userTagSet),
        parentRequest(parentRequest) {}

  ~ClientRequestContext() {
    auto totalBytes = userCallBytes.load();
    if (totalBytes > 0) bytes_per_user_call.addSample(totalBytes, requestTagSet);
    auto bytesPerSec = computeBandwidth(totalBytes, getElapsedTime());
    if (bytesPerSec > 0.0) user_call_bw.addSample(bytesPerSec, requestTagSet);
  }

  Duration getElapsedTime() { return Duration(overallLatency.getElapsedTime()); }

  void logWaitingTime(const monitor::TagSet &tagSet) { waiting_time.addSample(getElapsedTime(), tagSet); }

  bool isTimeout() { return getElapsedTime() > requestTimeout; }

  void reinitDebugFlags() {
    if (debugOptions_) {
      debugFlags = debugOptions_->toDebugFlags();
    }
  }

  double computeBandwidth(size_t nbytes, const Duration &duration) {
    size_t microseconds = duration.asUs().count();
    if (nbytes == 0 || microseconds == 0) return 0.0;
    return (double)nbytes * 1000000 / (double)(microseconds);
  }

  static uint64_t nextUserCallId() {
    static std::atomic_uint64_t counter = {0};
    return counter.fetch_add(1, std::memory_order_relaxed);
  }

  std::string userCall() const {
    if (parentRequest) {
      return fmt::format("{}/{}", parentRequest->userCallId, userCallId);
    } else {
      return folly::to<std::string>(userCallId);
    }
  }

 public:
  const StorageClient::MethodType methodType;
  const flat::UserInfo userInfo;

 private:
  const RequestTagSets &tagSets_;  // must be declared before the tag set references below

 public:
  const monitor::TagSet &requestTagSet;
  const monitor::TagSet &userTagSet;
  const monitor::TagSet &rdmaTxTagSet;
  const monitor::TagSet &inlineTxTagSet;
  const monitor::TagSet &mixedTxTagSet;
  const DebugOptions *debugOptions_;
  const StorageClient::Config &clientConfig;
  const bool enableBatchReadRDMAPull;
  const bool enableWriteRDMABufferCheck;

  uint64_t userCallId;
  uint32_t retryCount;
  mutable DebugFlags debugFlags;
  Duration requestTimeout;
  std::atomic_size_t userCallBytes = 0;

  monitor::ScopedCounterWriter<monitor::DistributionRecorder> userCalls;
  monitor::ScopedCounterWriter<monitor::DistributionRecorder> pendingOps;
  monitor::ScopedLatencyWriter overallLatency;

  ClientRequestContext *parentRequest;
};

}  // namespace hf3fs::storage::client
