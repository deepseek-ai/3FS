#pragma once

#include <atomic>
#include <fmt/core.h>
#include <folly/Function.h>
#include <folly/Synchronized.h>
#include <folly/TimeoutQueue.h>
#include <folly/concurrency/AtomicSharedPtr.h>
#include <folly/container/F14Set.h>
#include <folly/executors/CPUThreadPoolExecutor.h>
#include <folly/experimental/coro/Invoke.h>
#include <folly/experimental/coro/Sleep.h>
#include <folly/logging/xlog.h>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "MetaClient.h"
#include "StatCoalescer.h"
#include "client/meta/ServerSelectionStrategy.h"
#include "client/meta/StatVersionCache.h"
#include "client/mgmtd/ICommonMgmtdClient.h"
#include "client/storage/StorageClient.h"
#include "common/net/Client.h"
#include "common/serde/MessagePacket.h"
#include "common/utils/BackgroundRunner.h"
#include "common/utils/ConfigBase.h"
#include "common/utils/CoroutinesPool.h"
#include "common/utils/Duration.h"
#include "common/utils/ExponentialBackoffRetry.h"
#include "common/utils/Semaphore.h"
#include "common/utils/Shards.h"
#include "stubs/MetaService/IMetaServiceStub.h"
#include "stubs/MetaService/MetaServiceStub.h"
#include "stubs/MetaService/MockMetaServiceStub.h"
#include "stubs/common/StubFactory.h"

namespace hf3fs::meta::client {

using ICommonMgmtdClient = hf3fs::client::ICommonMgmtdClient;
using RoutingInfo = hf3fs::client::RoutingInfo;

class MetaClientImpl final : public MetaClient {
 public:
  using StubFactory = stubs::SerdeStubFactory<MetaServiceStub, true>;
  using Stub = StubFactory::Stub;
  using ReadonlyChecker = std::function<bool(const UserInfo &)>;

  class RetryConfig : public ConfigBase<RetryConfig> {
    CONFIG_HOT_UPDATED_ITEM(rpc_timeout, 2_s);
    CONFIG_HOT_UPDATED_ITEM(retry_send, 1u, ConfigCheckers::checkPositive);
    CONFIG_HOT_UPDATED_ITEM(retry_fast, 1_s);
    CONFIG_HOT_UPDATED_ITEM(retry_init_wait, 500_ms);
    CONFIG_HOT_UPDATED_ITEM(retry_max_wait, 5_s);
    CONFIG_HOT_UPDATED_ITEM(retry_total_time, 1_min);
    CONFIG_HOT_UPDATED_ITEM(max_failures_before_failover, 1u, ConfigCheckers::checkPositive);
  };

  // Missing fields inherit the current retry_default value when a request starts.
  // Optional values distinguish omission from an explicit zero or default-valued override.
  class RetryOverrides : public ConfigBase<RetryOverrides> {
    CONFIG_HOT_UPDATED_ITEM(rpc_timeout, std::optional<Duration>());
    CONFIG_HOT_UPDATED_ITEM(retry_send, std::optional<uint32_t>(), [](auto v) { return !v || *v > 0; });
    CONFIG_HOT_UPDATED_ITEM(retry_fast, std::optional<Duration>());
    CONFIG_HOT_UPDATED_ITEM(retry_init_wait, std::optional<Duration>());
    CONFIG_HOT_UPDATED_ITEM(retry_max_wait, std::optional<Duration>());
    CONFIG_HOT_UPDATED_ITEM(retry_total_time, std::optional<Duration>());
    CONFIG_HOT_UPDATED_ITEM(max_failures_before_failover, std::optional<uint32_t>(), [](auto v) {
      return !v || *v > 0;
    });

   public:
    RetryConfig resolve(const RetryConfig &defaults) const {
      auto overrides = clone();
      auto result = defaults.clone();
      if (auto v = overrides.rpc_timeout()) result.set_rpc_timeout(*v);
      if (auto v = overrides.retry_send()) result.set_retry_send(*v);
      if (auto v = overrides.retry_fast()) result.set_retry_fast(*v);
      if (auto v = overrides.retry_init_wait()) result.set_retry_init_wait(*v);
      if (auto v = overrides.retry_max_wait()) result.set_retry_max_wait(*v);
      if (auto v = overrides.retry_total_time()) result.set_retry_total_time(*v);
      if (auto v = overrides.max_failures_before_failover()) result.set_max_failures_before_failover(*v);
      return result;
    }
  };

  class CloserConfig : public ConfigBase<CloserConfig> {
    CONFIG_HOT_UPDATED_ITEM(task_scan, 50_ms);
    CONFIG_HOT_UPDATED_ITEM(prune_session_batch_interval, 10_s);
    CONFIG_HOT_UPDATED_ITEM(prune_session_batch_count, 128);
    // Minimum wait after a prune batch is sealed, including batches that fill immediately.
    CONFIG_HOT_UPDATED_ITEM(prune_session_delay, 10_s, [](Duration v) { return v > 0_s; });
    CONFIG_HOT_UPDATED_ITEM(retry_first_wait, 100_ms);
    CONFIG_HOT_UPDATED_ITEM(retry_max_wait, 10_s);
    CONFIG_OBJ(coroutine_pool, CoroutinesPoolBase::Config, [](CoroutinesPoolBase::Config &c) {
      c.set_coroutines_num(8);
      c.set_queue_size(128);
    });
  };

  struct Config : public ConfigBase<Config> {
    CONFIG_OBJ(net_client, net::Client::Config, [](auto &c) {
      c.io_worker().set_read_write_rdma_in_event_thread(true);
      c.io_worker().set_num_event_loop(1);
      c.processor().set_unpack_msg_in_current_thread(true);
      c.set_default_report_metrics(true);
    });
    CONFIG_HOT_UPDATED_ITEM(selection_mode, ServerSelectionMode::RandomFollow);
    // Log expected RPC errors at INFO instead of DBG.
    CONFIG_HOT_UPDATED_ITEM(log_expected_errors, false);
    // Best-effort inode routing; the server remains authoritative and may forward.
    CONFIG_HOT_UPDATED_ITEM(inode_routing, true);
    // Also route stat and list, keeping each server-cache entry on its owner;
    // turn off if one hot directory overloads its owner with lookups.
    CONFIG_HOT_UPDATED_ITEM(inode_routing_reads, true);
    // Keep the writer credential of a writable open and echo it on every sync,
    // truncate and close, not only the O_TRUNC completion. Two conditions make this a switch:
    // older Meta nodes reject a credential outside a zero truncation, so enable it only
    // after all of them are upgraded; and Meta then trusts any truncate target of the
    // holder, so the caller must serialize its truncates with its writes to the inode.
    // Turning it on applies to later opens; turning it off stops the echo immediately.
    CONFIG_HOT_UPDATED_ITEM(enable_exclusive_token, false);
    CONFIG_HOT_UPDATED_ITEM(network_type, net::Address::Type::RDMA);
    CONFIG_HOT_UPDATED_ITEM(check_server_interval, 5_s);
    CONFIG_HOT_UPDATED_ITEM(max_concurrent_requests, 128u, ConfigCheckers::checkPositive);
    CONFIG_HOT_UPDATED_ITEM(remove_chunks_batch_size, uint32_t(32), ConfigCheckers::checkPositive);
    // Reserved for the currently disabled chunk-removal limit; not enforced.
    CONFIG_HOT_UPDATED_ITEM(remove_chunks_max_iters, uint32_t(1024), ConfigCheckers::checkPositive);

    // Seal batches before issuing their RPC. Two concurrent reads save no RPC;
    // the second waits through the first read (including retries) before starting.
    CONFIG_HOT_UPDATED_ITEM(coalesce_stat, true);
    // Bytes of inode and single-name lookup copies kept for conditional
    // stat/batchStat: each request still reaches Meta, which answers "not
    // modified" without reading FDB when the copy is current. 0 disables.
    // Size and shard count (rounded up to a power of two) are read once when
    // the client is created: declared hot only so that a hot update changing
    // them is not rejected with the other items.
    CONFIG_HOT_UPDATED_ITEM(stat_version_cache_size, 64_MB);
    CONFIG_HOT_UPDATED_ITEM(stat_version_cache_shards, 16u, ConfigCheckers::checkPositive);
    // Off: as with a 0 size, no copy is sent, used or added; a background
    // task frees the copies held, in small batches.
    CONFIG_HOT_UPDATED_ITEM(stat_version_cache_enable, true);
    // Whether stat (getattr, single-name lookup) and batchStat replies add new
    // copies; batchStat is off by default so that bulk scans do not evict the
    // working set. Either way, a reply still replaces or drops the copy its
    // request sent. Create, open, sync, close and setattr replies always add
    // copies while enabled.
    CONFIG_HOT_UPDATED_ITEM(stat_version_cache_fill_stat, true);
    CONFIG_HOT_UPDATED_ITEM(stat_version_cache_fill_batch_stat, false);
    // Eviction of the copies (see ValueCache::EvictionConfig): LRU by
    // default, S3FIFO opt-in.
    CONFIG_OBJ(stat_version_cache_eviction, ValueCache::EvictionConfig);
    CONFIG_HOT_UPDATED_ITEM(dynamic_stripe, false);

    CONFIG_OBJ(retry_default, RetryConfig);
    CONFIG_OBJ(retry_sync, RetryOverrides);
    CONFIG_OBJ(retry_read_sessions, RetryOverrides, [](auto &c) {
      c.set_rpc_timeout(2_s);
      c.set_retry_total_time(10_s);
    });
    // Deprecated compatibility option for the retired meta truncate RPC; not used by client-side truncate.
    CONFIG_OBJ(retry_truncate, RetryConfig, [](auto &c) {
      c.set_rpc_timeout(15_s);
      c.set_retry_init_wait(2_s);
      c.set_retry_max_wait(5_s);
      c.set_retry_total_time(1_min);
      c.set_max_failures_before_failover(1);
    });
    CONFIG_HOT_UPDATED_ITEM(max_atime_batch_size, 512u, ConfigCheckers::checkPositive);
    CONFIG_HOT_UPDATED_ITEM(read_session_report_batch_size, 32768u, [](uint32_t size) {
      return size > 0 && size <= (1u << 20);
    });

    struct AtimeCollector : public ConfigBase<AtimeCollector> {
      CONFIG_HOT_UPDATED_ITEM(enable, false);
      CONFIG_HOT_UPDATED_ITEM(check_interval, 100_ms);
      CONFIG_HOT_UPDATED_ITEM(flush_min_count, 512u);
      CONFIG_HOT_UPDATED_ITEM(flush_max_delay, 30_s);
      CONFIG_HOT_UPDATED_ITEM(dedup_interval, 15_min);
      CONFIG_HOT_UPDATED_ITEM(max_buffer_entries, 100000ll, ConfigCheckers::checkPositive);
      CONFIG_HOT_UPDATED_ITEM(max_dedup_entries, (10ll << 20));
    };
    CONFIG_OBJ(atime_collector, AtimeCollector);

    CONFIG_OBJ(background_closer, CloserConfig);

    CONFIG_DEPRECATED(close_skip_update_length_on_failure);
  };

  // Creates and starts a client with its own transport and background executors.
  // The config must outlive the client. Stop callers before stop()/destruction;
  // mgmtd and storage must remain usable until metadata shutdown completes.
  // Owned clients are single-use: create a new instance after stop().
  // stop() and destruction must run outside the client's own executor threads.
  static Result<std::shared_ptr<MetaClientImpl>> create(ClientId clientId,
                                                        const Config &config,
                                                        std::shared_ptr<ICommonMgmtdClient> mgmtd,
                                                        std::shared_ptr<storage::client::StorageClient> storage,
                                                        bool dynStripe,
                                                        ReadonlyChecker readonlyChecker = nullptr);

  // Injected transport path for mocks and callers managing shared networking.
  MetaClientImpl(ClientId clientId,
                 const Config &config,
                 std::unique_ptr<StubFactory> factory,
                 std::shared_ptr<ICommonMgmtdClient> mgmtd,
                 std::shared_ptr<storage::client::StorageClient> storage,
                 bool dynStripe,
                 ReadonlyChecker readonlyChecker = nullptr);

  ~MetaClientImpl() override;

  // Starts background tasks for injected transports only; owned clients reject this call.
  void start(CPUExecutorGroup &exec) final;
  void stop() final;

  CoTryTask<UserInfo> authenticate(const UserInfo &userInfo) final;

  CoTryTask<Inode> stat(const UserInfo &userInfo,
                        InodeId inodeId,
                        const std::optional<Path> &path,
                        bool followLastSymlink) final;

  CoTryTask<std::vector<std::optional<Inode>>> batchStat(const UserInfo &userInfo, std::vector<InodeId> inodeIds) final;

  CoTryTask<std::vector<Result<Inode>>> batchStatByPath(const UserInfo &userInfo,
                                                        std::vector<PathAt> paths,
                                                        bool followLastSymlink) final;

  CoTryTask<JsonRsp> jsonRequest(const UserInfo &user,
                                 std::string payload,
                                 bool readonly,
                                 uint64_t maxResponseSize,
                                 std::optional<InodeId> inode = std::nullopt) final;

  CoTryTask<StatFsRsp> statFs(const UserInfo &userInfo) final;

  CoTryTask<Path> getRealPath(const UserInfo &userInfo,
                              InodeId parent,
                              const std::optional<Path> &path,
                              bool absolute) final;

  CoTryTask<Inode> open(const UserInfo &userInfo,
                        InodeId inodeId,
                        const std::optional<Path> &path,
                        std::optional<SessionId> sessionId,
                        int flags,
                        bool *dataMayHaveChanged = nullptr) final;

  CoTryTask<OpenResult> openV2(const UserInfo &userInfo, InodeId inodeId, int flags, bool sessionless = false) final;
  CoTryTask<OpenResult> createV2(const UserInfo &userInfo,
                                 InodeId parent,
                                 const Path &path,
                                 Permission perm,
                                 int flags,
                                 std::optional<UtcTime> clientTime = std::nullopt,
                                 bool sessionless = false) final;
  CoTryTask<Inode> truncate(const UserInfo &userInfo,
                            const Inode &inode,
                            uint64_t length,
                            std::optional<Uuid> exclusiveWriteToken = std::nullopt,
                            bool *dataMayHaveChanged = nullptr,
                            std::optional<UtcTime> mtime = std::nullopt) final;
  CoTryTask<Inode> closeV2(const UserInfo &userInfo,
                           std::unique_ptr<WriteLease> lease,
                           bool updateLength,
                           std::optional<UtcTime> atime,
                           std::optional<UtcTime> mtime,
                           std::optional<VersionedLength> hint = std::nullopt,
                           bool timeNeutral = false) final;

  CoTryTask<Inode> close(const UserInfo &userInfo,
                         InodeId inodeId,
                         std::optional<SessionId> sessionId,
                         bool read,
                         bool written) final;
  CoTryTask<Inode> close(const UserInfo &userInfo,
                         InodeId inodeId,
                         std::optional<SessionId> sessionId,
                         bool updateLength,
                         const std::optional<UtcTime> atime,
                         const std::optional<UtcTime> mtime,
                         std::optional<VersionedLength> hint = std::nullopt,
                         bool timeNeutral = false) final;

  CoTryTask<Inode> setPermission(const UserInfo &userInfo,
                                 InodeId parent,
                                 const std::optional<Path> &path,
                                 bool followLastSymlink,
                                 std::optional<Uid> uid,
                                 std::optional<Gid> gid,
                                 std::optional<Permission> perm,
                                 std::optional<IFlags> iflags = std::nullopt) final;

  CoTryTask<Inode> setIFlags(const UserInfo &userInfo, InodeId inode, IFlags iflags) final;

  CoTryTask<Inode> utimes(const UserInfo &userInfo,
                          InodeId inodeId,
                          const std::optional<Path> &path,
                          bool followLastSymlink,
                          std::optional<UtcTime> atime,
                          std::optional<UtcTime> mtime,
                          std::optional<UtcTime> clientTime = std::nullopt) final;

  CoTryTask<Inode> create(const UserInfo &userInfo,
                          InodeId parent,
                          const Path &path,
                          std::optional<SessionId> sessionId,
                          Permission perm,
                          int flags,
                          std::optional<Layout> layout = std::nullopt,
                          std::optional<InodeId> *possiblyModifiedInode = nullptr) final;

  CoTryTask<Inode> mkdirs(const UserInfo &userInfo,
                          InodeId parent,
                          const Path &path,
                          Permission perm,
                          bool recursive,
                          std::optional<Layout> layout = std::nullopt,
                          bool blobDir = false) final;

  CoTryTask<Inode> symlink(const UserInfo &userInfo, InodeId parent, const Path &path, const Path &target) final;

  CoTryTask<Inode> mknod(const UserInfo &userInfo,
                         InodeId parent,
                         const Path &path,
                         Permission perm,
                         Special::Kind kind) final;

  // remove without check inode type
  CoTryTask<void> remove(const UserInfo &userInfo,
                         InodeId parent,
                         const std::optional<Path> &path,
                         bool recursive) final;

  // only remove directory
  CoTryTask<void> rmdir(const UserInfo &userInfo,
                        InodeId parent,
                        const std::optional<Path> &path,
                        bool recursive) final;

  // unlink file
  CoTryTask<void> unlink(const UserInfo &userInfo, InodeId parent, const Path &path) final;

  CoTryTask<Inode> rename(const UserInfo &userInfo,
                          InodeId srcParent,
                          const Path &src,
                          InodeId dstParent,
                          const Path &dst,
                          bool moveToTrash = false,
                          uint8_t flags = 0) final;

  CoTryTask<ListRsp> list(const UserInfo &userInfo,
                          InodeId inodeId,
                          const std::optional<Path> &path,
                          std::string_view prev,
                          int32_t limit,
                          bool needStatus) final;

  CoTryTask<Inode> setLayout(const UserInfo &userInfo,
                             InodeId inodeId,
                             const std::optional<Path> &path,
                             Layout layout) final;

  CoTryTask<Inode> truncate(const UserInfo &userInfo,
                            InodeId inodeId,
                            uint64_t length,
                            bool *dataMayHaveChanged = nullptr,
                            std::optional<UtcTime> mtime = std::nullopt,
                            std::optional<Uuid> exclusiveWriteToken = std::nullopt) final;

  CoTryTask<Inode> sync(const UserInfo &userInfo,
                        InodeId inode,
                        bool read,
                        bool written,
                        std::optional<VersionedLength> hint) final;
  CoTryTask<Inode> sync(const UserInfo &userInfo,
                        InodeId inode,
                        bool updateLength,
                        const std::optional<UtcTime> atime,
                        const std::optional<UtcTime> mtime,
                        std::optional<VersionedLength> hint,
                        bool timeNeutral = false) final;

  CoTryTask<SyncRsp> sync(const UserInfo &userInfo,
                          InodeId inode,
                          SyncFlags flags,
                          std::optional<UtcTime> atime = std::nullopt,
                          std::optional<UtcTime> mtime = std::nullopt,
                          std::optional<VersionedLength> hint = std::nullopt) final;

  CoTryTask<Inode> hardLink(const UserInfo &userInfo,
                            InodeId oldParent,
                            const std::optional<Path> &oldPath,
                            InodeId newParent,
                            const Path &newPath,
                            bool followLastSymlink) final;

  CoTryTask<void> lockDirectory(const UserInfo &userInfo, InodeId inode, LockDirectoryReq::LockAction action) final;

  CoTryTask<Inode> extendStripe(const UserInfo &userInfo, InodeId inodeId, uint32_t stripe) final;

  CoTryTask<uint64_t> queryLength(const UserInfo &userInfo, const Inode &inode) final;

  CoTryTask<void> startMigration(const UserInfo &userInfo, InodeId inode, Layout layout) final;

  CoTryTask<void> completeMigration(const UserInfo &userInfo, InodeId inode) final;

  CoTryTask<void> removeSecondLayout(const UserInfo &userInfo, InodeId inode) final;

  CoTryTask<void> setPhysicalSize(const UserInfo &userInfo, InodeId inode, std::optional<uint64_t> physicalSize) final;

  CoTryTask<Void> testRpc() final;

  CoTryTask<Void> batchUpdateAtime(const UserInfo &userInfo, std::vector<InodeId> inodes) final;
  CoTryTask<void> reportReadSessions(std::vector<InodeId> inodes, UtcTime observedAt) final;
  CoTryTask<void> reportReadSessions(std::vector<InodeId> inodes, ReadSessionSampler sampler) final;

  bool reportAtime(InodeId id) final;

 private:
  void startBackgroundTasks(CPUExecutorGroup &exec);

  CoTryTask<Inode> createImpl(const UserInfo &userInfo,
                              InodeId parent,
                              const Path &path,
                              std::optional<SessionId> sessionId,
                              Permission perm,
                              int flags,
                              std::optional<Layout> layout,
                              std::optional<InodeId> *possiblyModifiedInode,
                              OpenResult *deferredOpen = nullptr,
                              bool *sessionNeedsPrune = nullptr,
                              std::optional<UtcTime> clientTime = std::nullopt);
  CoTask<void> flushAtime();
  CoTask<void> finalFlushAtime();

  static constexpr size_t kAtimeShards = 31;
  struct AtimeDedupBucket {
    std::atomic<int64_t> bucketId{-1};
    Shards<folly::F14FastSet<InodeId>, kAtimeShards> shards;
    std::atomic<size_t> count{0};

    void clear() {
      shards.iterate([](auto &set) { set.clear(); });
      count.store(0, std::memory_order_relaxed);
      bucketId.store(-1, std::memory_order_release);
    }
    bool contains(InodeId id) {
      return shards.withLock([&](folly::F14FastSet<InodeId> &set) { return set.count(id) > 0; }, id);
    }
    bool insert(InodeId id, size_t maxEntries) {
      if (count.load(std::memory_order_relaxed) >= maxEntries) return false;
      bool inserted = false;
      shards.withLock(
          [&](folly::F14FastSet<InodeId> &set) {
            auto [_, ins] = set.insert(id);
            if (ins) {
              count.fetch_add(1, std::memory_order_relaxed);
              inserted = true;
            }
          },
          id);
      return inserted;
    }
  };
  int64_t atimeGetBucketId() const;
  AtimeDedupBucket &atimeGetCurrentBucket(int64_t curBucketId);
  bool atimeIsDedupRecent(InodeId id);
  void atimeMarkDeduped(const std::vector<InodeId> &ids);

  Shards<folly::F14FastSet<InodeId>, kAtimeShards> atimeBuffer_;
  std::atomic<int64_t> atimeLastFlushTimeUs_{0};
  std::array<AtimeDedupBucket, 2> atimeDedupBuckets_{};
  std::mutex atimeDedupRotateMtx_;

  CoTryTask<Inode> openCreate(auto func,
                              auto req,
                              bool *dataMayHaveChanged = nullptr,
                              std::optional<InodeId> *possiblyModifiedInode = nullptr,
                              bool ownsSession = true,
                              OpenResult *deferredOpen = nullptr,
                              bool *sessionNeedsPrune = nullptr,
                              bool resolveEof = true);
  std::unique_ptr<WriteLease> sessionlessLease(InodeId inode);
  static Result<Void> checkExplicitToken(const std::optional<Uuid> &token, uint64_t length);
  std::shared_ptr<SharedWriteLeaseState> sharedLeaseState(InodeId inode);
  void releaseSharedLeaseState(const std::shared_ptr<SharedWriteLeaseState> &state);
  CoTask<std::optional<SessionId>> releaseSharedLeaseReference(const std::shared_ptr<SharedWriteLeaseState> &state);

  std::mutex sharedLeasesMutex_;
  std::map<InodeId, std::shared_ptr<SharedWriteLeaseState>> sharedLeases_;

  // The sole-writer credential granted to this client's write session per inode,
  // learned from the inode returned by writable open/create. Meta revokes it on another writable
  // open or session close; it validates every echo, so a revoked one only fails.
  struct ExclusiveWriteState {
    SessionId session;
    Uuid token;
  };
  void rememberWriteOpen(const Inode &inode, SessionId session);
  // Echo the credential on a sync, truncate or close of `inode` that has none.
  void attachExclusiveWrite(InodeId inode, std::optional<Uuid> &token);
  // Closing or pruning a session revokes its credential on Meta.
  void forgetExclusiveWrite(SessionId session);
  std::mutex exclusiveWritesMutex_;
  std::map<InodeId, ExclusiveWriteState> exclusiveWrites_;

  // Resolve persistent lazy-EOF anchors only in returned client snapshots; never write them back.
  // Callers test lazyEofPending() first, so ordinary inodes cost no coroutine or storage read.
  static bool lazyEofPending(const Inode &inode) { return inode.hasLazyEof() && inode.asFile().length != 0; }
  CoTryTask<void> resolveLazyEof(const UserInfo &user, Inode &inode);
  // Probe several lazy inodes with bounded concurrency. Results align with `inodes`.
  CoTask<std::vector<Result<Void>>> resolveLazyEof(const UserInfo &user, const std::vector<Inode *> &inodes);

  CoTryTask<void> removeImpl(RemoveReq &req);

  struct CloseTask {
    std::variant<CloseReq, PruneSessionReq> req;
    Duration backoff;

    std::string describe() const {
      return fmt::format("{{{}, backoff {}}}",
                         std::visit([](const auto &req) -> std::string { return fmt::format("{}", req); }, req),
                         backoff);
    }
  };

  class PrunSessionBatch {
    SteadyTime lastTime;
    std::vector<SessionId> sessions;

   public:
    std::vector<SessionId> take(size_t batchSize, Duration batchDur) {
      if (sessions.size() < batchSize && (sessions.empty() || SteadyClock::now() - lastTime < batchDur)) {
        return {};
      }
      return std::exchange(sessions, {});
    }

    std::vector<SessionId> push(SessionId session, size_t batchSize) {
      if (sessions.empty()) {
        lastTime = SteadyClock::now();
        sessions.reserve(batchSize);
      }
      sessions.push_back(session);

      if (sessions.size() >= batchSize) {
        return std::exchange(sessions, {});
      }
      return {};
    }
  };

  // callerRecommits: the caller keeps its dirty state and commits length and times with a later sync,
  // so a close handed to the background closer only ends the session.
  CoTryTask<Inode> closeImpl(const UserInfo &userInfo,
                             InodeId inodeId,
                             std::optional<SessionId> sessionId,
                             bool updateLength,
                             std::optional<UtcTime> atime,
                             std::optional<UtcTime> mtime,
                             std::optional<VersionedLength> hint,
                             bool timeNeutral,
                             bool callerRecommits,
                             bool sessionlessWrite = false);
  CoTryTask<Inode> tryClose(CloseReq req, bool &needRetry);
  CoTryTask<void> tryPrune(const PruneSessionReq &req, bool &needRetry);
  CoTryTask<void> updateLayout(Layout &layout);

  CoTask<void> pruneSession(SessionId session);
  void enqueueCloseTask(CloseTask task, std::optional<Duration> initialDelay = std::nullopt);
  CoTask<void> scanCloseTask();
  CoTask<void> runCloseTask(CloseTask task);

  folly::Synchronized<PrunSessionBatch, std::mutex> batchPrune_;
  std::unique_ptr<BackgroundRunner> bgRunner_;
  std::unique_ptr<CoroutinesPool<CloseTask>> bgCloser_;
  folly::Synchronized<std::multimap<SteadyTime, CloseTask>, std::mutex> bgCloseTasks_;

  CoTryTask<Inode> statUncoalesced(StatReq request);

  CoTryTask<Inode> truncateImpl(const UserInfo &userInfo,
                                const Inode &inode,
                                size_t targetLength,
                                bool *dataMayHaveChanged,
                                std::optional<Uuid> exclusiveWriteToken = std::nullopt,
                                std::optional<UtcTime> mtime = std::nullopt);

 private:
  struct ServerNode {
    ServerSelectionStrategy::NodeInfo node;
    StubFactory::Stub stub;
    size_t failure;

    ServerNode(ServerSelectionStrategy::NodeInfo node, StubFactory::Stub stub)
        : node(std::move(node)),
          stub(std::move(stub)),
          failure(0) {}
  };
  folly::Synchronized<std::set<flat::NodeId>> errNodes_;
  CoTryTask<Stub> getStub();
  CoTryTask<ServerNode> getServerNode(std::optional<InodeId> inode = std::nullopt,
                                      std::set<flat::NodeId> skipNodes = {});
  CoTask<void> checkServers();
  CoTask<void> releaseStatCopies();
  // Labeled create/open/sync/close/setattr replies are copies of the inode
  // and, for a single-name `path`, of its entry. An unlabeled reply says
  // nothing about the copy held, left for the next stat to judge.
  void keepLabeledCopies(const Inode &inode, uint64_t version, const PathAt *path = nullptr, uint64_t entryVersion = 0);

  template <typename Func, typename Req>
  auto retry(Func &&func, Req &&req)
      -> std::invoke_result_t<Func, Stub::IStub, Req &&, const net::UserRequestOptions &, serde::Timestamp *> {
    co_return co_await retry(func, req, config_.retry_default());
  }
  template <typename Func, typename Req>
  auto retry(Func &&func, Req &&req, RetryConfig retryConfig, std::function<void(const Status &)> onError = {})
      -> std::invoke_result_t<Func, Stub::IStub, Req &&, const net::UserRequestOptions &, serde::Timestamp *>;

  template <typename Func, typename Req>
  auto retryImpl(Func &func, Req &req, RetryConfig &retryConfig, std::function<void(const Status &)> &onError)
      -> std::invoke_result_t<Func, Stub::IStub, Req &&, const net::UserRequestOptions &, serde::Timestamp *>;

  template <typename Rsp>
  CoTryTask<Void> waitRoutingInfo(const Rsp &rsp, const RetryConfig &retryConfig);

 private:
  [[maybe_unused]] ClientId clientId_;
  const Config &config_;
  const bool dynStripe_;  // only fuse client support dynamic stripe.
  ReadonlyChecker readonlyChecker_;
  std::unique_ptr<net::Client> netClient_;  // only populated by create(); outlives the stub factory
  std::unique_ptr<StubFactory> factory_;
  std::shared_ptr<ICommonMgmtdClient> mgmtd_;
  std::shared_ptr<storage::client::StorageClient> storage_;

 private:
  folly::atomic_shared_ptr<ServerSelectionStrategy> serverSelection_;
  std::unique_ptr<ConfigCallbackGuard> onConfigUpdated_;
  Semaphore concurrentReqSemaphore_;
  StatCoalescer statCoalescer_;
  StatVersionCache statVersionCache_;
};
}  // namespace hf3fs::meta::client
