#pragma once

#include <atomic>
#include <cassert>
#include <fmt/core.h>
#include <folly/Executor.h>
#include <folly/Synchronized.h>
#include <folly/container/F14Set.h>
#include <folly/functional/Invoke.h>
#include <folly/logging/xlog.h>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "analytics/StructuredTraceLog.h"
#include "client/mgmtd/IMgmtdClientForServer.h"
#include "common/app/ClientId.h"
#include "common/app/NodeId.h"
#include "common/kv/IKVEngine.h"
#include "common/kv/ITransaction.h"
#include "common/kv/KeyPrefix.h"
#include "common/serde/Serde.h"
#include "common/utils/BackgroundRunner.h"
#include "common/utils/ConfigBase.h"
#include "common/utils/Coroutine.h"
#include "common/utils/CoroutinesPool.h"
#include "common/utils/Duration.h"
#include "common/utils/Result.h"
#include "common/utils/String.h"
#include "common/utils/UtcTime.h"
#include "common/utils/Uuid.h"
#include "fbs/meta/Common.h"
#include "fbs/meta/Schema.h"
#include "fbs/meta/Service.h"
#include "meta/event/Event.h"
#include "meta/store/FileSession.h"
#include "meta/store/Inode.h"
#include "meta/store/Utils.h"

namespace hf3fs::meta::server {

class SessionManager {
 public:
  class Config : public ConfigBase<Config> {
    CONFIG_HOT_UPDATED_ITEM(enable, true);
    CONFIG_HOT_UPDATED_ITEM(scan_interval, 30_s, [](Duration v) { return v > 0_s; });
    CONFIG_HOT_UPDATED_ITEM(scan_concurrent, 8u, [](uint32_t v) { return v > 0 && v <= FileSession::kShard; });
    CONFIG_HOT_UPDATED_ITEM(scan_batch, 4096u, [](uint32_t v) { return v > 0 && v <= 65536; });
    CONFIG_HOT_UPDATED_ITEM(cleanup_interval, 1_min, [](Duration v) { return v > 0_s; });
    CONFIG_HOT_UPDATED_ITEM(sync_on_prune_session, false);
    // Advance a file's mtime/ctime in the transaction removing its pruned write session.
    CONFIG_HOT_UPDATED_ITEM(update_time_on_prune, true);
    CONFIG_HOT_UPDATED_ITEM(session_timeout, 15_min);
    // Prune records (sessions a client asked to prune) are read and removed in transactions of at
    // most prune_batch records, and one cleanup round handles at most prune_max_per_round records.
    CONFIG_HOT_UPDATED_ITEM(prune_batch, 1024u, [](uint32_t v) { return v > 0 && v <= 16384; });
    CONFIG_HOT_UPDATED_ITEM(prune_max_per_round, 131072u, [](uint32_t v) { return v > 0; });
    // Accepted for configuration compatibility; scan_concurrent controls scanning.
    CONFIG_DEPRECATED(scan_workers);
    CONFIG_OBJ(close_workers, CoroutinesPoolBase::Config, [](auto &c) {
      c.set_coroutines_num(32);
      c.set_queue_size(1024);
    });
  };

  SessionManager(const Config &cfg,
                 flat::NodeId nodeId,
                 std::shared_ptr<kv::IKVEngine> kvEngine,
                 std::shared_ptr<hf3fs::client::ICommonMgmtdClient> mgmtd,
                 analytics::StructuredTraceLog<MetaEventTrace> &metaEventTraceLog)
      : config_(cfg),
        nodeId_(nodeId),
        kvEngine_(kvEngine),
        mgmtd_(mgmtd),
        metaEventTraceLog_(metaEventTraceLog) {}
  ~SessionManager() { stopAndJoin(); }

  void start(CPUExecutorGroup &exec);
  void stopAndJoin();

  using CloseFunc = std::function<CoTryTask<void>(const meta::CloseReq &)>;
  void setCloseFunc(CloseFunc close) { close_ = close; }
  // Granularity of meta's own timestamps, Config::time_granularity of the meta server.
  void setTimeGranularity(std::function<Duration()> granularity) { timeGranularity_ = std::move(granularity); }

  // A complete scan, assembled across independent read transactions. It is not an FDB snapshot.
  // Every Meta scans the whole key space, so these counts must not be summed across Meta nodes.
  struct Snapshot {
    UtcTime startedAt;
    SteadyTime steadyStartedAt;
    uint64_t generation = 0;
    folly::F14FastSet<InodeId> writingInodes;
    size_t sessionCount = 0;
    std::map<Uuid, UtcTime> clientTimestamps;
  };
  using SnapshotPtr = std::shared_ptr<const Snapshot>;
  SnapshotPtr snapshot() const { return snapshot_.copy(); }

 private:
  friend class TestGcQueues;
  friend class TestSessionSnapshot;
  // try to close and sync
  class CloseTask {
   public:
    CloseTask(FileSession session)
        : session_(std::move(session)) {}
    CoTryTask<void> run(SessionManager &manager);

   private:
    FileSession session_;
  };

  CoTryTask<void> updateActiveClients(const Snapshot &snapshot);
  CoTryTask<void> cleanDeadSessions(UtcTime utcTs, SteadyTime steadyTs);
  CoTryTask<void> pruneSession(const FileSession &session);

  CoTask<void> scanTask();
  CoTask<void> cleanupTask();
  CoTryTask<void> refreshSnapshot();
  CoTryTask<void> scanShard(size_t shard, size_t batch, folly::Synchronized<Snapshot *> &next);
  CoTryTask<std::map<Uuid, FileSession>> loadPrune();
  CoTryTask<void> removePrune(const std::map<Uuid, FileSession> &prune);

  CoTryTask<FileSession::ScanResult> loadSessions(size_t shard, std::optional<FileSession> prev, size_t batch);

  struct ClientStatus {
    SteadyTime found;
    UtcTime lastExtend;

    bool isDeadAt(UtcTime utcTs, SteadyTime steadyTs, Duration timeout) {
      return (utcTs > lastExtend && utcTs - lastExtend > timeout) && (steadyTs > found && steadyTs - found > timeout);
    }
  };

  std::atomic_bool stop_{false};
  const Config &config_;
  flat::NodeId nodeId_;
  std::shared_ptr<kv::IKVEngine> kvEngine_;
  std::shared_ptr<hf3fs::client::ICommonMgmtdClient> mgmtd_;
  std::unique_ptr<BackgroundRunner> scanRunner_;
  std::unique_ptr<CoroutinesPool<std::unique_ptr<CloseTask>>> closeWorkers_;
  folly::Synchronized<SnapshotPtr> snapshot_;
  // Only cleanupTask accesses client liveness and the consumed generation.
  std::map<Uuid, ClientStatus> clients_;
  uint64_t cleanupGeneration_ = 0;
  CloseFunc close_;
  std::function<Duration()> timeGranularity_;

  analytics::StructuredTraceLog<MetaEventTrace> &metaEventTraceLog_;
};

}  // namespace hf3fs::meta::server

FMT_BEGIN_NAMESPACE

template <>
struct formatter<hf3fs::meta::server::FileSession> : formatter<std::string_view> {
  template <typename FormatContext>
  auto format(const hf3fs::meta::server::FileSession &session, FormatContext &ctx) const {
    return fmt::format_to(ctx.out(),
                          "{{inodeId {}, client {}, session {}}}",
                          session.inodeId,
                          session.clientId,
                          session.sessionId);
  }
};

FMT_END_NAMESPACE
