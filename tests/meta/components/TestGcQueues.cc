#include <algorithm>
#include <cstdlib>
#include <fcntl.h>
#include <folly/ScopeGuard.h>
#include <folly/experimental/coro/Baton.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/GtestHelpers.h>
#include <folly/experimental/coro/Sleep.h>
#include <future>
#include <gtest/gtest.h>
#include <linux/fs.h>
#include <map>
#include <set>

#include "client/storage/StorageClientInMem.h"
#include "common/monitor/Monitor.h"
#include "common/utils/RequestInfo.h"
#include "fdb/FDBKVEngine.h"
#include "meta/components/FileHelper.h"
#include "meta/components/GcLegacyQueues.h"
#include "meta/components/GcManager.h"
#include "meta/components/GcQueues.h"
#include "meta/store/FileSession.h"
#include "tests/GtestHelpers.h"
#include "tests/meta/MetaTestBase.h"
#include "tests/meta/components/GcTestEngines.h"

namespace hf3fs::meta::server {

namespace {

struct GcFileBatchWithoutEnqueueTime {
  SERDE_STRUCT_FIELD(priority, GcFilePriority::kMedium);
  SERDE_STRUCT_FIELD(files, std::vector<GcFile>());
};

struct FileMetricCounts {
  uint64_t enqueued = 0;
  uint64_t completed = 0;
};

std::vector<monitor::Sample> collectSamples() {
  std::vector<monitor::Sample> samples;
  monitor::Monitor::getDefaultInstance().getCollector().collectAll(0, samples, false);
  return samples;
}

FileMetricCounts collectFileCounts() {
  FileMetricCounts counts;
  for (const auto &sample : collectSamples()) {
    if (!sample.isNumber()) continue;
    if (sample.name == "meta_server.gc_files_enqueued") counts.enqueued += sample.number();
    if (sample.name == "meta_server.gc_files_completed") counts.completed += sample.number();
  }
  return counts;
}

std::map<std::string, int64_t> collectHeadAges() {
  std::map<std::string, int64_t> result;
  for (const auto &sample : collectSamples()) {
    if (sample.name == "meta_server.gc_queue_head_age_ms" && sample.isNumber()) {
      auto instance = sample.tags.find("instance");
      if (instance != sample.tags.end()) result[instance->second] = sample.number();
    }
  }
  return result;
}

}  // namespace

TEST(TestGcQueueSchema, ExecutionTimeIsBackwardCompatible) {
  auto check = []<typename Current, typename Previous>(Current current, Previous previous, auto samePayload) {
    Current decoded;
    ASSERT_TRUE(serde::deserialize(decoded, serde::serialize(previous)));
    EXPECT_FALSE(decoded.execEnqueuedAt.has_value());
    samePayload(decoded, current);

    current.execEnqueuedAt = UtcTime::now();
    Previous oldReader;
    ASSERT_TRUE(serde::deserialize(oldReader, serde::serialize(current)));
    samePayload(oldReader, previous);
    ASSERT_TRUE(serde::deserialize(decoded, serde::serialize(current)));
    EXPECT_EQ(decoded.execEnqueuedAt, current.execEnqueuedAt);
  };
  GcFileBatch batch;
  batch.priority = GcFilePriority::kSmall;
  batch.files.emplace_back();
  batch.files.back().id = InodeId(123);
  check(batch, GcFileBatchWithoutEnqueueTime{batch.priority, batch.files}, [](const auto &a, const auto &b) {
    EXPECT_EQ(a.priority, b.priority);
    EXPECT_EQ(a.files, b.files);
  });
}

class StoppingGcStorage : public storage::client::StorageClientInMem {
 public:
  using StorageClientInMem::StorageClientInMem;
  folly::coro::Baton entered;
  std::atomic<bool> sawContext{false}, sawStop{false};
  CoTryTask<void> removeChunks(std::span<storage::client::RemoveChunksOp>,
                               const flat::UserInfo &,
                               const storage::client::WriteOptions &,
                               std::vector<storage::client::RemoveChunksOp *> *) override {
    auto info = hf3fs::RequestInfo::get();
    sawContext = info != nullptr;
    SCOPE_EXIT { sawStop = info && info->canceled(); };
    entered.post();
    for (size_t i = 0; i < 1000 && (!info || !info->canceled()); ++i) co_await folly::coro::sleep(1_ms);
    co_return makeError(StorageClientCode::kRequestCanceled);
  }
};

class FailingGcStorage : public storage::client::StorageClientInMem {
 public:
  using StorageClientInMem::StorageClientInMem;
  std::optional<InodeId> failFile;
  folly::Synchronized<std::map<InodeId, size_t>> calls;
  folly::Synchronized<folly::Function<void()>> afterRemove;
  CoTryTask<void> removeChunks(std::span<storage::client::RemoveChunksOp> ops,
                               const flat::UserInfo &user,
                               const storage::client::WriteOptions &options,
                               std::vector<storage::client::RemoveChunksOp *> *failed) override {
    if (!ops.empty()) {
      auto chunk = ChunkId::unpack(ops.front().range.begin.data());
      CO_RETURN_ON_ERROR(chunk);
      ++(*calls.wlock())[chunk->inode()];
      if (failFile && chunk->inode() == *failFile) co_return makeError(StorageClientCode::kResourceBusy);
    }
    auto result = co_await StorageClientInMem::removeChunks(ops, user, options, failed);
    if (auto hook = afterRemove.withWLock([](auto &callback) { return std::move(callback); })) hook();
    co_return result;
  }
};

// Fail only the commit that retires a selected execution task, after storage work has completed.
class GcFinalizationEngine : public kv::MemKVEngine {
 public:
  std::string sourceKey;
  std::atomic<bool> failing{false};
  bool stall = false;
  folly::coro::Baton entered, release;
  std::atomic<size_t> attempts{0};
  std::atomic<bool> retired{false};
  std::atomic<size_t> readsAfterRetirement{0};

  std::unique_ptr<kv::IReadWriteTransaction> createReadWriteTransaction() override {
    return std::make_unique<tests::UntrackedTestTransaction<Transaction>>(*this);
  }

 private:
  class Transaction : public kv::MemTransaction {
   public:
    explicit Transaction(GcFinalizationEngine &engine)
        : MemTransaction(engine.getKV()),
          engine_(engine) {}
    CoTryTask<std::optional<String>> get(std::string_view key) override {
      if (key == engine_.sourceKey && engine_.retired) ++engine_.readsAfterRetirement;
      co_return co_await MemTransaction::get(key);
    }
    CoTryTask<void> clear(std::string_view key) override {
      selected_ |= key == engine_.sourceKey;
      co_return co_await MemTransaction::clear(key);
    }
    CoTryTask<void> commit() override {
      if (selected_) {
        ++engine_.attempts;
        if (engine_.stall) {
          engine_.entered.post();
          co_await engine_.release;
          co_return makeError(TransactionCode::kFailed, "released stalled GC finalization");
        }
        if (engine_.failing) {
          engine_.entered.post();
          co_return makeError(TransactionCode::kFailed, "injected GC finalization failure");
        }
      }
      auto result = co_await MemTransaction::commit();
      if (result && selected_) engine_.retired = true;
      co_return result;
    }
    void reset() override {
      MemTransaction::reset();
      selected_ = false;
    }

   private:
    GcFinalizationEngine &engine_;
    bool selected_ = false;
  };
};

// Observe only GC's transaction creation, independently of the cluster's background heartbeats.
class GcCountingEngine : public kv::IKVEngine {
 public:
  explicit GcCountingEngine(std::shared_ptr<kv::IKVEngine> base)
      : base_(std::move(base)) {}

  std::unique_ptr<kv::IReadOnlyTransaction> createReadonlyTransaction() override {
    return base_->createReadonlyTransaction();
  }
  std::unique_ptr<kv::IReadWriteTransaction> createReadWriteTransaction() override {
    ++writeTransactions;
    return base_->createReadWriteTransaction();
  }

  size_t writeTransactions = 0;

 private:
  std::shared_ptr<kv::IKVEngine> base_;
};

class TestGcQueues : public hf3fs::testing::SetupFDB {
 protected:
  using Type = GcQueueType;
  using Entry = GcQueues::Entry;
  static void configure(MockCluster::Config &config) {
    config.set_num_meta(1);
    auto &gc = config.mock_meta().gc();
    gc.set_enable(false);
    gc.set_gc_file_delay(0_s);
    gc.set_gc_directory_delay(0_s);
    gc.set_retry_delay(0_s);
    gc.set_gc_directory_split_threshold(1);  // These small trees split as soon as permits are idle.
  }
  static void configureMemory(MockCluster::Config &config) {
    configure(config);
    auto &gc = config.mock_meta().gc();
    const GcConfig defaults;
    ASSERT_EQ(defaults.session_check_mode(), "memory");
    gc.set_session_check_mode(defaults.session_check_mode());
    gc.set_session_check_grace(30_s);
    gc.set_session_snapshot_max_age(2_min);
    gc.set_retry_delay(10_min);
    gc.set_distributed_gc(false);
  }
  static void configureReadSessions(MockCluster::Config &config) {
    configure(config);
    config.mock_meta().read_sessions().set_enable(true);
    config.mock_meta().gc().set_gc_file_delay_steps({});
    config.mock_meta().gc().set_gc_directory_delay_steps({});
    config.mock_meta().gc().set_distributed_gc(false);
  }
  static ReadSessionManager::CheckResult readSessionResult(size_t count, bool held) {
    ReadSessionManager::CheckResult result;
    result.states.assign(count, held ? ReadSessionState::kHeld : ReadSessionState::kIdle);
    return result;
  }
  static void stopSessionScanner(MockMeta &meta) {
    auto &manager = meta.getSessionManager();
    manager.stopAndJoin();
    *manager.snapshot_.wlock() = nullptr;
  }
  static void publishSessions(SessionManager &manager,
                              std::initializer_list<InodeId> writing,
                              UtcTime startedAt = UtcTime::now(),
                              Duration age = 0_s) {
    auto snapshot = std::make_shared<SessionManager::Snapshot>();
    snapshot->startedAt = startedAt;
    snapshot->steadyStartedAt = SteadyClock::now() - age;
    auto previous = manager.snapshot();
    snapshot->generation = previous ? previous->generation + 1 : 1;
    snapshot->writingInodes.insert(writing.begin(), writing.end());
    snapshot->sessionCount = writing.size();
    *manager.snapshot_.wlock() = std::move(snapshot);
  }
  static void publishSessions(MockMeta &meta,
                              std::initializer_list<InodeId> writing,
                              UtcTime startedAt = UtcTime::now(),
                              Duration age = 0_s) {
    publishSessions(meta.getSessionManager(), writing, startedAt, age);
  }
  static void publishSessions(GcManager &manager,
                              std::initializer_list<InodeId> writing,
                              UtcTime startedAt = UtcTime::now(),
                              Duration age = 0_s) {
    publishSessions(*manager.sessionManager_, writing, startedAt, age);
  }
  static std::unique_ptr<GcManager> receivingManager(GcManager &source,
                                                     flat::NodeId node,
                                                     const Config *targetConfig = nullptr) {
    const auto &config = targetConfig ? *targetConfig : source.config_;
    auto sessions = std::make_shared<SessionManager>(config.session_manager(),
                                                     node,
                                                     source.kvEngine_,
                                                     source.mgmtd_,
                                                     source.metaEventTraceLog_);
    return std::make_unique<GcManager>(config,
                                       node,
                                       source.metaEventTraceLog_,
                                       source.kvEngine_,
                                       source.mgmtd_,
                                       source.idAlloc_,
                                       source.fileHelper_,
                                       std::move(sessions),
                                       source.userStore_,
                                       source.storageClients_);
  }
  static void setWritableNodes(GcQueues &gc, std::vector<flat::NodeId> nodes) {
    *gc.writable_.wlock() = std::move(nodes);
  }
  static void observeStorage(GcManager &manager, std::shared_ptr<storage::client::StorageClient> storage) {
    manager.storageClients_ = {std::move(storage)};
  }
  static void stopFileWorkers(GcManager &manager) { manager.gcWorkers_->stopAndJoin(); }
  static void enqueueDirectoryJob(GcManager &manager, folly::Function<CoTryTask<void>()> job) {
    manager.gcDirWorkers_->enqueue({GcManager::GcLane::DIRECTORY, "test directory job", std::move(job)}, 0);
  }
  static void expireSessions(GcManager &manager) {
    auto previous = manager.sessionManager_->snapshot();
    ASSERT_TRUE(previous);
    // Age the published view without inventing a newer successful scan.
    auto expired = std::make_shared<SessionManager::Snapshot>(*previous);
    expired->steadyStartedAt = SteadyClock::now() - 3_min;
    *manager.sessionManager_->snapshot_.wlock() = std::move(expired);
  }
  static std::shared_ptr<GcCountingEngine> countTransactions(GcManager &manager) {
    auto engine = std::make_shared<GcCountingEngine>(manager.kvEngine_);
    manager.kvEngine_ = engine;
    return engine;
  }
  static bool stopping(const GcManager &manager) { return manager.stop_.load(std::memory_order_relaxed); }
  static CoTryTask<void> scanReady(GcQueues &gc, Type type) {
    for (const auto &[id, queue] : gc.local_) {
      if (id.type == type) CO_RETURN_ON_ERROR(co_await gc.scan(queue));
    }
    co_return Void{};
  }
  static GcQueues &manual(GcManager &manager) {
    manager.legacy_->stopAndJoin();
    manager.queues_->stopAndJoin();
    manager.refreshGcDelays();
    return *manager.queues_;
  }
  static void refreshDelays(GcQueues &gc) { gc.manager_.refreshGcDelays(); }
  static Duration delayOf(GcQueues &gc, Type type) { return gc.entryDelay(type); }
  // Every shard of one queue type of the local node, sorted by queue order: times and
  // versionstamps are monotonic across shards, so this is the global order of the type.
  static CoTryTask<std::vector<Entry>> entries(GcQueues &gc, Type type) {
    std::vector<Entry> result;
    for (const auto &[id, queue] : gc.local_) {
      if (id.type != type) continue;
      auto txn = gc.manager_.kvEngine_->createReadonlyTransaction();
      auto page = co_await gc.list(*txn, id, "", "", 10000);
      CO_RETURN_ON_ERROR(page);
      result.insert(result.end(), page->begin(), page->end());
    }
    std::sort(result.begin(), result.end(), [](const auto &a, const auto &b) { return a.sortKey < b.sortKey; });
    co_return result;
  }
  // A directory task spends its quota while the memory-mode session snapshot has expired: it must
  // hand the tree back instead of renewing, whether the quota ran out in an ordinary batch or in
  // one that invalidated a shared path. A file created with a write session afterwards survives.
  static CoTask<void> expiredSnapshotStopsAtQuota(size_t lanes) {
    MockCluster::Config config;
    configure(config);
    config.mock_meta().event_trace_log().set_enabled(false);
    auto &gcConfig = config.mock_meta().gc();
    gcConfig.set_check_session(true);
    gcConfig.set_session_check_mode("memory");
    gcConfig.set_session_check_grace(0_s);
    gcConfig.set_session_snapshot_max_age(1_s);
    gcConfig.set_gc_directory_concurrent(lanes);
    gcConfig.set_gc_directory_entry_batch(1);
    gcConfig.set_gc_directory_quota(2);
    gcConfig.set_distributed_gc(false);
    auto engine = std::make_shared<GcInterleaveEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &manager = cluster.meta().getGcManager();
    auto &meta = cluster.meta().getOperator();
    auto &sessionManager = cluster.meta().getSessionManager();
    sessionManager.stopAndJoin();
    auto &gc = manual(manager);
    CO_ASSERT_OK(co_await meta.mkdirs({SUPER_USER, "R", p755, false}));
    auto t = co_await meta.mkdirs({SUPER_USER, "R/T", p755, false});
    CO_ASSERT_OK(t);
    CO_ASSERT_OK(co_await meta.mkdirs({SUPER_USER, "R/T/P", p755, false}));
    auto first = co_await meta.create({SUPER_USER, "R/T/P/m0", {}, O_RDONLY, p644});
    CO_ASSERT_OK(first);
    for (auto path : {"R/T/P/m1", "R/T/P/m2", "R/T/P/m3"}) {
      CO_ASSERT_OK(co_await meta.create({SUPER_USER, path, {}, O_RDONLY, p644}));
    }
    CO_ASSERT_OK(co_await meta.remove({SUPER_USER, "R", AtFlags(), true}));
    // Directory admission waits for the snapshot age plus the grace.
    manager.refreshGcDelays();
    co_await folly::coro::sleep(1100_ms);
    CO_ASSERT_OK(co_await transfer(gc, Type::EntryDir));
    auto task = co_await entries(gc, Type::ExecDir);
    CO_ASSERT_OK(task);
    CO_ASSERT_EQ(task->size(), 1);
    auto initial = std::make_shared<SessionManager::Snapshot>();
    initial->startedAt = UtcTime::now();
    initial->steadyStartedAt = SteadyClock::now();
    initial->generation = 1;
    *sessionManager.snapshot_.wlock() = initial;
    auto session = MetaTestHelper::randomSession();
    InodeId created;
    // After the first file is reclaimed: move P (shared with two lanes) out of the tree, open a new
    // file for write in the tree, and let the snapshot expire without a newer scan.
    engine->setHook(GcInterleaveEngine::Point::AfterClearCommit,
                    Inode::packKey(first->stat.id),
                    [&]() -> CoTryTask<void> {
                      CO_RETURN_ON_ERROR(co_await meta.rename({SUPER_USER, PathAt(t->stat.id, "P"), "rescued"}));
                      auto file = co_await meta.create({SUPER_USER, PathAt(t->stat.id, "F"), session, O_RDWR, p644});
                      CO_RETURN_ON_ERROR(file);
                      created = file->stat.id;
                      auto expired = std::make_shared<SessionManager::Snapshot>(*initial);
                      expired->steadyStartedAt = SteadyClock::now() - 3_min;
                      *sessionManager.snapshot_.wlock() = expired;
                      co_return Void{};
                    });
    gcConfig.set_enable(true);
    auto admitted = manager.sessionView();
    CO_ASSERT_TRUE(admitted.snapshot);
    CO_ASSERT_OK(co_await gc.directory(task->front(), admitted));
    CO_ASSERT_TRUE(created != InodeId());
    CO_ASSERT_FALSE(manager.sessionView().snapshot);

    auto txn = engine->createReadonlyTransaction();
    auto inode = co_await Inode::snapshotLoad(*txn, created);
    CO_ASSERT_OK(inode);
    CO_ASSERT_TRUE(inode->has_value());
    auto dentry = co_await DirEntry::snapshotLoad(*txn, t->stat.id, "F");
    CO_ASSERT_OK(dentry);
    CO_ASSERT_TRUE(dentry->has_value());
    auto remaining = co_await entries(gc, Type::ExecDir);
    CO_ASSERT_OK(remaining);
    CO_ASSERT_EQ(remaining->size(), 1);
    CO_ASSERT_NE(remaining->front().taskKey, task->front().taskKey);
    auto files = co_await entries(gc, Type::ExecFile);
    CO_ASSERT_OK(files);
    for (const auto &entry : *files) {
      for (const auto &file : entry.as<GcFileBatch>().files) CO_ASSERT_TRUE(file.id != created);
    }
  }
  static CoTryTask<void> transfer(GcQueues &gc, Type type) {
    gc.manager_.refreshGcDelays();
    co_return co_await transferWithPublishedDelays(gc, type);
  }
  // Leaves the delays as the last refresh published them, as a scan between two refreshes does.
  static CoTryTask<void> transferWithPublishedDelays(GcQueues &gc, Type type) {
    for (const auto &[id, queue] : gc.local_) {
      if (id.type == type) CO_RETURN_ON_ERROR(co_await gc.transfer(*queue));
    }
    co_return Void{};
  }
  static auto queueOf(GcQueues &gc, const Entry &entry) { return gc.local_.at(entry.queueId); }
  static auto firstQueue(GcQueues &gc, Type type) {
    return gc.local_.at(GcQueues::QueueId{gc.manager_.nodeId_, type, 0});
  }
  static CoTryTask<void> enqueue(GcQueues &gc,
                                 const std::shared_ptr<GcQueues::Queue> &queue,
                                 const GcQueues::Payload &payload) {
    co_return co_await gc.manager_.runReadWrite([&](IReadWriteTransaction &txn) -> CoTryTask<void> {
      co_return co_await gc.append(txn, queue->id.type, payload, UtcTime::now() - 1_s, queue->id);
    });
  }
  static GcFileBatch fileBatch(uint8_t priority, size_t files = 1) {
    GcFileBatch batch;
    batch.priority = priority;
    for (size_t i = 0; i < files; ++i) {
      GcFile file;
      file.id = InodeId(10000 + i);
      batch.files.push_back(std::move(file));
    }
    return batch;
  }
  static Layout chainListLayout() {
    return Layout::newChainList(ChainTableId(1), ChainTableVersion(1), 512 << 10, std::vector<uint32_t>(600, 1));
  }
  static CoTryTask<std::vector<InodeId>> storeGcFiles(GcQueues &gc,
                                                      std::optional<InodeId> parent,
                                                      bool keepHardlinks,
                                                      size_t count) {
    std::vector<InodeId> ids;
    for (size_t i = 0; i < count; ++i) {
      auto id = InodeId(1000000 + i);
      auto inode = Inode::newFile(id, Acl(Uid(0), Gid(0), p644), chainListLayout(), UtcTime::now());
      inode.nlink = parent ? (keepHardlinks && i % 2 == 0 ? 2 : 1) : 0;
      CO_RETURN_ON_ERROR(co_await gc.manager_.runReadWrite([&](IReadWriteTransaction &txn) -> CoTryTask<void> {
        CO_RETURN_ON_ERROR(co_await inode.store(txn));
        if (parent) {
          CO_RETURN_ON_ERROR(co_await DirEntry::newFile(*parent, fmt::format("file-{:03}", i), id).store(txn));
          if (inode.nlink == 2) {
            CO_RETURN_ON_ERROR(
                co_await DirEntry::newFile(InodeId::root(), fmt::format("kept-{:03}", i), id).store(txn));
          }
        }
        co_return Void{};
      }));
      ids.push_back(id);
    }
    co_return ids;
  }
  static CoTryTask<void> completeDispatched(GcQueues &gc, const Entry &entry) {
    CO_RETURN_ON_ERROR(co_await gc.manager_.runReadWrite(
        [&](IReadWriteTransaction &txn) -> CoTryTask<void> { co_return co_await GcQueues::erase(txn, entry); }));
    gc.local_.at(entry.queueId)->inflight.lock()->erase(entry.sortKey);
    co_return Void{};
  }
  static CoTryTask<void> scanQueue(GcQueues &gc, const std::shared_ptr<GcQueues::Queue> &queue) {
    return gc.scan(queue);
  }
  static CoTryTask<void> executeTask(GcQueues &gc, const std::shared_ptr<GcQueues::Queue> &queue, const Entry &entry) {
    return gc.execute(queue, entry, queue->id.type == Type::ExecDir ? gc.manager_.sessionView() : GcSessionView{});
  }
  static CoTask<void> waitForDispatched(const std::shared_ptr<GcQueues::Queue> &queue) {
    for (size_t i = 0; i < 5000 && !queue->inflight.lock()->empty(); ++i) co_await folly::coro::sleep(1_ms);
    CO_ASSERT_TRUE(queue->inflight.lock()->empty());
  }
  static CoTryTask<void> combineDirectories(GcQueues &gc, const std::vector<Entry> &entries) {
    co_return co_await gc.manager_.runReadWrite([&](IReadWriteTransaction &txn) -> CoTryTask<void> {
      GcDirectory combined;
      for (const auto &entry : entries) {
        const auto &items = entry.as<GcDirectory>().directories;
        combined.directories.insert(combined.directories.end(), items.begin(), items.end());
        CO_RETURN_ON_ERROR(co_await GcQueues::erase(txn, entry));
      }
      co_return co_await gc.append(txn, Type::ExecDir, combined);
    });
  }
  static CoTryTask<void> runDirectory(GcQueues &gc, const Entry &entry) {
    return gc.directory(entry, gc.manager_.sessionView());
  }
  static CoTryTask<void> runDirectory(GcQueues &gc, const Entry &entry, GcSessionView sessions) {
    return gc.directory(entry, std::move(sessions));
  }
  static GcSessionView directoryView(GcQueues &gc) { return gc.manager_.sessionView(); }
  // A directory task that waits for a worker. A spent quota requeues a task only while one waits.
  static void addWaitingDirectoryTask(GcQueues &gc) { gc.manager_.directoryPermits_.queueTask(); }
  // A directory task walks its whole tree; this loop only covers quota requeues.
  static CoTryTask<void> drainDirectories(GcQueues &gc, size_t steps = 4096) {
    for (size_t i = 0; i < steps; ++i) {
      auto tasks = co_await entries(gc, Type::ExecDir);
      CO_RETURN_ON_ERROR(tasks);
      if (tasks->empty()) co_return Void{};
      CO_RETURN_ON_ERROR(co_await runDirectory(gc, tasks->front()));
    }
    co_return makeError(MetaCode::kInconsistent, "directory drain did not converge");
  }
  static CoTryTask<size_t> countTasks(GcQueues &gc, Type type, InodeId dir) {
    auto tasks = co_await entries(gc, type);
    CO_RETURN_ON_ERROR(tasks);
    size_t count = 0;
    for (const auto &entry : *tasks) {
      for (const auto &item : entry.as<GcDirectory>().directories) count += item.dir == dir ? 1 : 0;
    }
    co_return count;
  }
  static CoTryTask<void> runFiles(GcQueues &gc, const Entry &entry) { return gc.files(entry); }
  static CoTask<void> reportHeadAges(GcQueues &gc) { return gc.reportHeadAges(); }
  static CoTryTask<void> runBlob(GcQueues &gc, const Entry &entry) { return gc.blob(entry); }
  static CoTryTask<void> age(GcQueues &gc, Type type, const Entry &entry, Duration age) {
    co_return co_await gc.manager_.runReadWrite([&](IReadWriteTransaction &txn) -> CoTryTask<void> {
      CO_RETURN_ON_ERROR(co_await GcQueues::erase(txn, entry));
      auto queue = entry.queueId;
      queue.type = type;
      queue.shard %= GcQueues::shards(type);
      co_return co_await gc.append(txn, type, entry.payload, UtcTime::now() - age, queue);
    });
  }
  static CoTryTask<void> consume(GcQueues &gc, const Entry &entry) {
    co_return co_await gc.manager_.runReadWrite(
        [&](IReadWriteTransaction &txn) -> CoTryTask<void> { co_return co_await GcQueues::erase(txn, entry); });
  }
  static CoTryTask<void> ageEntries(GcQueues &gc, Type type, Duration elapsed) {
    auto pending = co_await entries(gc, type);
    CO_RETURN_ON_ERROR(pending);
    for (const auto &entry : *pending) CO_RETURN_ON_ERROR(co_await age(gc, type, entry, elapsed));
    co_return Void{};
  }
  static flat::NodeId nodeOf(GcQueues &gc) { return gc.manager_.nodeId_; }
  using Lane = GcManager::GcLane;
  static Lane laneOf(uint8_t priority) { return GcManager::fileLaneOf(priority); }
  static uint8_t filePriority(uint64_t length, const GcConfig &config) {
    return GcQueues::filePriority(length, config);
  }
  static std::string laneName(uint8_t priority) { return GcManager::instanceOf(laneOf(priority)); }
  static int priorityOf(uint8_t priority) { return GcManager::workerPriorityOf(priority); }
  // Files of a batch or of a pending task.
  static std::vector<InodeId> fileIds(const Entry &entry) {
    std::vector<InodeId> ids;
    if (entry.kind() == GcTaskKind::PendingFile) return {entry.as<GcPendingFile>().inode};
    for (const auto &file : entry.as<GcFileBatch>().files) ids.push_back(file.id);
    return ids;
  }
  static CoTryTask<size_t> countFiles(GcQueues &gc, Type type) {
    auto batches = co_await entries(gc, type);
    CO_RETURN_ON_ERROR(batches);
    size_t files = 0;
    for (const auto &batch : *batches) files += fileIds(batch).size();
    co_return files;
  }
};

TEST_F(TestGcQueues, EntryTimeScanAndAmbiguousTransfer) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    configure(config);
    config.mock_meta().gc().set_gc_file_delay(1_h);
    auto engine = std::make_shared<GcCommitUnknownEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &meta = cluster.meta().getOperator();
    auto &gc = manual(cluster.meta().getGcManager());
    for (auto name : {"old", "young"}) {
      CO_ASSERT_OK(co_await meta.create({SUPER_USER, name, {}, O_RDONLY, p644}));
      CO_ASSERT_OK(co_await meta.remove({SUPER_USER, name, AtFlags(), false}));
    }
    auto waiting = co_await entries(gc, Type::EntryFile);
    CO_ASSERT_OK(waiting);
    CO_ASSERT_EQ(waiting->size(), 2);
    CO_ASSERT_OK(co_await age(gc, Type::EntryFile, waiting->front(), 2_h));
    waiting = co_await entries(gc, Type::EntryFile);
    engine->failClear.withWLock([&](auto &key) { key = waiting->front().taskKey; });
    auto transferStart = UtcTime::now();
    CO_ASSERT_OK(co_await transfer(gc, Type::EntryFile));
    auto ready = co_await entries(gc, Type::ExecFile);
    CO_ASSERT_OK(ready);
    CO_ASSERT_EQ(ready->size(), 1);
    CO_ASSERT_TRUE(GcQueues::timeOf(ready->front()).has_value());
    CO_ASSERT_GE(*GcQueues::timeOf(ready->front()), transferStart);
    CO_ASSERT_LE(*GcQueues::timeOf(ready->front()), UtcTime::now());
    CO_ASSERT_EQ(fileIds(ready->front()).size(), 1);
    waiting = co_await entries(gc, Type::EntryFile);
    CO_ASSERT_EQ(waiting->size(), 1);
    // A late insertion preceding the previous scan position is picked up on the next scan.
    CO_ASSERT_OK(co_await age(gc, Type::EntryFile, waiting->front(), 3_h));
    CO_ASSERT_OK(co_await transfer(gc, Type::EntryFile));
    waiting = co_await entries(gc, Type::EntryFile);
    CO_ASSERT_TRUE(waiting->empty());
    ready = co_await entries(gc, Type::ExecFile);
    CO_ASSERT_EQ(ready->size(), 2);
    CO_ASSERT_EQ(ready->front().sortKey.size(), 1 + 10 + 4);  // class + versionstamp + sequence
    CO_ASSERT_LT(ready->front().sortKey, ready->back().sortKey);
  }());
}

TEST_F(TestGcQueues, MultipleDirectoriesShareQuotaAndDurableProgress) {
  for (int mode : {0, 1, 2}) {
    folly::coro::blockingWait([&]() -> CoTask<void> {
      MockCluster::Config config;
      configure(config);
      config.mock_meta().gc().set_gc_directory_quota(3);
      config.mock_meta().gc().set_gc_directory_entry_batch(1);
      auto engine = std::make_shared<GcCommitUnknownEngine>();
      auto cluster = MockCluster::create(engine, config);
      auto &meta = cluster.meta().getOperator();
      auto &gc = manual(cluster.meta().getGcManager());
      std::vector<InodeId> ids;
      for (auto path : {"a", "b", "c"}) {
        auto dir = co_await meta.mkdirs({SUPER_USER, path, p755, false});
        CO_ASSERT_OK(dir);
        ids.push_back(dir->stat.id);
        CO_ASSERT_OK(co_await meta.create({SUPER_USER, fmt::format("{}/file", path), {}, O_RDONLY, p644}));
        CO_ASSERT_OK(co_await meta.remove({SUPER_USER, path, AtFlags(), true}));
        CO_ASSERT_OK(co_await transfer(gc, Type::EntryDir));
      }
      auto original = co_await entries(gc, Type::ExecDir);
      CO_ASSERT_OK(original);
      CO_ASSERT_EQ(original->size(), 3);
      std::sort(original->begin(), original->end(), [](const auto &a, const auto &b) {
        return a.template as<GcDirectory>().directories.front().dir <
               b.template as<GcDirectory>().directories.front().dir;
      });
      CO_ASSERT_OK(co_await combineDirectories(gc, *original));
      auto tasks = co_await entries(gc, Type::ExecDir);
      CO_ASSERT_OK(tasks);
      CO_ASSERT_EQ(tasks->size(), 1);
      addWaitingDirectoryTask(gc);
      config.mock_meta().gc().set_enable(true);
      const bool ambiguous = mode == 1;
      if (mode == 2) {
        config.mock_meta().gc().set_gc_directory_quota(100);
        auto txn = engine->createReadWriteTransaction();
        CO_ASSERT_OK(co_await txn->clear(Inode::packKey(ids[1])));
        CO_ASSERT_OK(co_await txn->commit());
        CO_ASSERT_ERROR(co_await executeTask(gc, queueOf(gc, tasks->front()), tasks->front()), MetaCode::kInconsistent);
        auto retries = co_await entries(gc, Type::Retry);
        CO_ASSERT_OK(retries);
        CO_ASSERT_EQ(retries->size(), 1);
        const auto &pending = retries->front().as<GcDirectory>().directories;
        CO_ASSERT_EQ(pending.size(), 2);
        CO_ASSERT_EQ(pending.front().dir, ids[1]);
        CO_ASSERT_EQ(pending.back().dir, ids[2]);
        co_return;
      }
      if (ambiguous) *engine->failClear.wlock() = Inode::packKey(ids.front());
      CO_ASSERT_OK(co_await runDirectory(gc, tasks->front()));
      auto remaining = co_await entries(gc, Type::ExecDir);
      CO_ASSERT_OK(remaining);
      CO_ASSERT_EQ(remaining->size(), 1);
      const auto &items = remaining->front().as<GcDirectory>().directories;
      // Lost commit replies may consume extra work; completed roots never return.
      CO_ASSERT_FALSE(items.empty());
      CO_ASSERT_EQ(items.back().dir, ids.back());
      if (!ambiguous) {
        CO_ASSERT_EQ(items.size(), 2);
        CO_ASSERT_EQ(items.front().dir, ids[1]);
      } else {
        CO_ASSERT_TRUE(engine->failClear.rlock()->empty());
      }
      CO_ASSERT_NE(items.front().dir, ids.front());
      CO_ASSERT_OK(co_await drainDirectories(gc));
      auto snapshot = engine->createReadonlyTransaction();
      for (auto id : ids) {
        auto inode = co_await Inode::snapshotLoad(*snapshot, id);
        CO_ASSERT_OK(inode);
        CO_ASSERT_FALSE(inode->has_value());
      }
    }());
  }
}

TEST_F(TestGcQueues, DirectoryQuotaAndAmbiguousRequeue) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    configure(config);
    config.mock_meta().gc().set_gc_directory_quota(1);
    config.mock_meta().gc().set_gc_directory_entry_batch(1);
    auto engine = std::make_shared<GcCommitUnknownEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &meta = cluster.meta().getOperator();
    auto &gc = manual(cluster.meta().getGcManager());
    std::vector<InodeId> dirs;
    for (auto path : {"large", "large/a", "large/a/deep", "large/b", "small"}) {
      auto dir = co_await meta.mkdirs({SUPER_USER, path, p755, false});
      CO_ASSERT_OK(dir);
      dirs.push_back(dir->stat.id);
    }
    for (auto path : {"large/a/deep/f", "large/a/f", "large/b/f", "small/f"}) {
      CO_ASSERT_OK(co_await meta.create({SUPER_USER, path, {}, O_RDONLY, p644}));
    }
    CO_ASSERT_OK(co_await meta.remove({SUPER_USER, "large", AtFlags(), true}));
    CO_ASSERT_OK(co_await transfer(gc, Type::EntryDir));
    CO_ASSERT_OK(co_await meta.remove({SUPER_USER, "small", AtFlags(), true}));
    CO_ASSERT_OK(co_await transfer(gc, Type::EntryDir));
    auto roots = co_await entries(gc, Type::ExecDir);
    CO_ASSERT_OK(roots);
    CO_ASSERT_EQ(roots->size(), 2);
    CO_ASSERT_EQ(roots->front().as<GcDirectory>().directories.front().dir, dirs.front());
    addWaitingDirectoryTask(gc);
    config.mock_meta().gc().set_enable(true);
    // Simulate loss of the requeue commit reply: the directory must not be queued twice, and the
    // single entry the quota allowed must be gone.
    engine->failClear.withWLock([&](auto &key) { key = roots->front().taskKey; });
    auto requeueStart = UtcTime::now();
    CO_ASSERT_OK(co_await runDirectory(gc, roots->front()));
    {
      // Depth first: the walk descended large -> a -> deep and removed its single file, then the
      // quota stopped it. Every directory on the way stays linked, so the next run finds the same
      // path again without any persisted traversal state.
      auto snapshot = engine->createReadonlyTransaction();
      for (size_t i = 0; i < 3; ++i) {
        auto dir = co_await Inode::snapshotLoad(*snapshot, dirs[i]);
        CO_ASSERT_OK(dir);
        CO_ASSERT_TRUE(dir->has_value());
        CO_ASSERT_EQ((**dir).nlink, i == 0 ? 0 : 1);
      }
      auto link = co_await DirEntry::load(*snapshot, dirs[0], "a");
      CO_ASSERT_OK(link);
      CO_ASSERT_TRUE(link->has_value());
      auto file = co_await DirEntry::load(*snapshot, dirs[2], "f");
      CO_ASSERT_OK(file);
      CO_ASSERT_FALSE(file->has_value());
      auto untouched = co_await DirEntry::load(*snapshot, dirs[1], "f");
      CO_ASSERT_OK(untouched);
      CO_ASSERT_TRUE(untouched->has_value());  // the quota stopped after the first entry
    }
    auto requeued = co_await countTasks(gc, Type::ExecDir, dirs.front());
    CO_ASSERT_OK(requeued);
    CO_ASSERT_EQ(*requeued, 1);
    roots = co_await entries(gc, Type::ExecDir);
    CO_ASSERT_OK(roots);
    // The requeued root and the untouched "small" tree: subdirectories never become tasks.
    CO_ASSERT_EQ(roots->size(), 2);
    auto requeuedRoot = std::find_if(roots->begin(), roots->end(), [&](const auto &entry) {
      return entry.template as<GcDirectory>().directories.front().dir == dirs.front();
    });
    CO_ASSERT_NE(requeuedRoot, roots->end());
    CO_ASSERT_TRUE(GcQueues::timeOf(*requeuedRoot).has_value());
    CO_ASSERT_GE(*GcQueues::timeOf(*requeuedRoot), requeueStart);
    {
      // The requeue carries the progress of the first execution and keeps the entry time.
      const auto &item = requeuedRoot->template as<GcDirectory>().directories.front();
      CO_ASSERT_TRUE(item.enqueuedAt.has_value());
      CO_ASSERT_LE(*item.enqueuedAt, requeueStart);
      CO_ASSERT_EQ(item.progress.executions, 1);
      CO_ASSERT_GE(item.progress.processed, 1);
      CO_ASSERT_EQ(item.progress.files, 1);
    }
    {
      // The next execution stops at the quota as well, after removing the emptied "deep": its
      // requeue adds that work to the totals of the first one.
      const auto first = requeuedRoot->template as<GcDirectory>().directories.front();
      CO_ASSERT_OK(co_await runDirectory(gc, *requeuedRoot));
      roots = co_await entries(gc, Type::ExecDir);
      CO_ASSERT_OK(roots);
      CO_ASSERT_EQ(roots->size(), 2);
      auto again = std::find_if(roots->begin(), roots->end(), [&](const auto &entry) {
        return entry.template as<GcDirectory>().directories.front().dir == dirs.front();
      });
      CO_ASSERT_NE(again, roots->end());
      const auto &item = again->template as<GcDirectory>().directories.front();
      CO_ASSERT_TRUE(item.enqueuedAt.has_value());
      CO_ASSERT_EQ(*item.enqueuedAt, *first.enqueuedAt);
      CO_ASSERT_EQ(item.progress.executions, 2);
      CO_ASSERT_EQ(item.progress.processed, first.progress.processed + 1);
      CO_ASSERT_EQ(item.progress.files, first.progress.files);
      CO_ASSERT_EQ(item.progress.directories, first.progress.directories + 1);
    }
    // A restart resumes from the queue: no traversal state was ever persisted.
    CO_ASSERT_OK(co_await drainDirectories(gc));
    for (auto id : dirs) {
      auto txn = engine->createReadonlyTransaction();
      auto inode = co_await Inode::snapshotLoad(*txn, id);
      CO_ASSERT_OK(inode);
      CO_ASSERT_FALSE(inode->has_value());
    }
    auto files = co_await countFiles(gc, Type::ExecFile);
    CO_ASSERT_OK(files);
    CO_ASSERT_EQ(*files, 4);  // Directory completion does not wait for storage reclamation.
  }());
}

TEST_F(TestGcQueues, ChildDirectoryIsWalkedInPlace) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    configure(config);
    auto engine = std::make_shared<tests::UntrackedTestMemKVEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &meta = cluster.meta().getOperator();
    auto &gc = manual(cluster.meta().getGcManager());
    auto tree = co_await meta.mkdirs({SUPER_USER, "tree", p755, false});
    CO_ASSERT_OK(tree);
    auto sub = co_await meta.mkdirs({SUPER_USER, "tree/sub", p755, false});
    CO_ASSERT_OK(sub);
    CO_ASSERT_OK(co_await meta.create({SUPER_USER, "tree/sub/f", {}, O_RDONLY, p644}));
    CO_ASSERT_OK(co_await meta.remove({SUPER_USER, "tree", AtFlags(), true}));
    CO_ASSERT_OK(co_await transfer(gc, Type::EntryDir));
    auto roots = co_await entries(gc, Type::ExecDir);
    CO_ASSERT_OK(roots);
    CO_ASSERT_EQ(roots->size(), 1);
    config.mock_meta().gc().set_enable(true);
    // One run reclaims the whole tree: the subdirectory is walked in place, never queued.
    CO_ASSERT_OK(co_await runDirectory(gc, roots->front()));
    auto after = engine->createReadonlyTransaction();
    for (auto id : {tree->stat.id, sub->stat.id}) {
      auto gone = co_await Inode::snapshotLoad(*after, id);
      CO_ASSERT_OK(gone);
      CO_ASSERT_FALSE(gone->has_value());
    }
    auto link = co_await DirEntry::load(*after, tree->stat.id, "sub");
    CO_ASSERT_OK(link);
    CO_ASSERT_FALSE(link->has_value());
    auto tasks = co_await entries(gc, Type::ExecDir);
    CO_ASSERT_OK(tasks);
    CO_ASSERT_TRUE(tasks->empty());
    auto files = co_await countFiles(gc, Type::ExecFile);
    CO_ASSERT_OK(files);
    CO_ASSERT_EQ(*files, 1);
  }());
}

TEST_F(TestGcQueues, MovedSubtreeKeepsItsFiles) {
  // Move the current directory or its ancestor while selecting a subtree, between committed
  // file batches, or before the deletion commit.
  for (bool ancestor : {false, true}) {
    for (int phase : {0, 1, 2}) {
      auto point = phase == 2   ? GcInterleaveEngine::Point::BeforeClear
                   : phase == 0 ? GcInterleaveEngine::Point::AfterRead
                                : GcInterleaveEngine::Point::AfterReadCommit;
      SCOPED_TRACE(fmt::format("ancestor={}, phase={}", ancestor, phase));
      folly::coro::blockingWait([&]() -> CoTask<void> {
        MockCluster::Config config;
        configure(config);
        config.mock_meta().gc().set_gc_directory_entry_batch(1);
        auto engine = std::make_shared<GcInterleaveEngine>();
        auto cluster = MockCluster::create(engine, config);
        auto &meta = cluster.meta().getOperator();
        auto &gc = manual(cluster.meta().getGcManager());
        auto parent = co_await meta.mkdirs({SUPER_USER, "tree/a", p755, true});
        CO_ASSERT_OK(parent);
        auto moved = co_await meta.mkdirs({SUPER_USER, "tree/a/b", p755, false});
        CO_ASSERT_OK(moved);
        auto current = co_await meta.mkdirs({SUPER_USER, "tree/a/b/c", p755, false});
        CO_ASSERT_OK(current);
        auto file = co_await meta.create({SUPER_USER, "tree/a/b/c/file", {}, O_RDONLY, p644});
        CO_ASSERT_OK(file);
        auto watch = phase == 0 ? current->stat.id : file->stat.id;
        if (phase == 1) {
          auto first = co_await meta.create({SUPER_USER, "tree/a/b/c/a-first", {}, O_RDONLY, p644});
          CO_ASSERT_OK(first);
          watch = first->stat.id;
        }
        CO_ASSERT_OK(co_await meta.remove({SUPER_USER, "tree", AtFlags(), true}));
        CO_ASSERT_OK(co_await transfer(gc, Type::EntryDir));
        auto roots = co_await entries(gc, Type::ExecDir);
        CO_ASSERT_OK(roots);
        CO_ASSERT_EQ(roots->size(), 1);
        bool renamed = false;
        engine->setHook(point, Inode::packKey(watch), [&]() -> CoTryTask<void> {
          auto source = ancestor ? PathAt(parent->stat.id, "b") : PathAt(moved->stat.id, "c");
          CO_RETURN_ON_ERROR(co_await meta.rename({SUPER_USER, source, "rescued"}));
          renamed = true;
          co_return Void{};
        });
        config.mock_meta().gc().set_enable(true);
        CO_ASSERT_OK(co_await runDirectory(gc, roots->front()));
        CO_ASSERT_TRUE(renamed);
        auto kept = co_await meta.stat({SUPER_USER, ancestor ? "rescued/c/file" : "rescued/file", AtFlags()});
        CO_ASSERT_OK(kept);
        CO_ASSERT_EQ(kept->stat.id, file->stat.id);
        auto files = co_await countFiles(gc, Type::ExecFile);
        CO_ASSERT_OK(files);
        CO_ASSERT_EQ(*files, phase == 1 ? 1 : 0);
        roots = co_await entries(gc, Type::ExecDir);
        CO_ASSERT_OK(roots);
        CO_ASSERT_TRUE(roots->empty());
      }());
    }
  }
}

TEST_F(TestGcQueues, FileRenameOutRacesGcPage) {
  // Before descent, after the file was selected but before commit, and after GC committed.
  for (int phase : {0, 1, 2}) {
    SCOPED_TRACE(phase);
    folly::coro::blockingWait([&]() -> CoTask<void> {
      MockCluster::Config config;
      configure(config);
      config.mock_meta().gc().set_gc_directory_entry_batch(1);
      auto engine = std::make_shared<GcInterleaveEngine>();
      auto cluster = MockCluster::create(engine, config);
      auto &meta = cluster.meta().getOperator();
      auto &gc = manual(cluster.meta().getGcManager());
      auto deep = co_await meta.mkdirs({SUPER_USER, "tree/a/b", p755, true});
      CO_ASSERT_OK(deep);
      auto file = co_await meta.create({SUPER_USER, "tree/a/b/file", {}, O_RDONLY, p644});
      CO_ASSERT_OK(file);
      CO_ASSERT_OK(co_await meta.remove({SUPER_USER, "tree", AtFlags(), true}));
      CO_ASSERT_OK(co_await transfer(gc, Type::EntryDir));
      auto roots = co_await entries(gc, Type::ExecDir);
      CO_ASSERT_OK(roots);
      CO_ASSERT_EQ(roots->size(), 1);
      std::optional<Result<RenameRsp>> renamed;
      auto point = phase == 1   ? GcInterleaveEngine::Point::BeforeClear
                   : phase == 0 ? GcInterleaveEngine::Point::AfterRead
                                : GcInterleaveEngine::Point::AfterReadCommit;
      engine->setHook(point, Inode::packKey(phase == 0 ? deep->stat.id : file->stat.id), [&]() -> CoTryTask<void> {
        renamed = co_await meta.rename({SUPER_USER, PathAt(deep->stat.id, "file"), "rescued"});
        co_return Void{};
      });
      config.mock_meta().gc().set_enable(true);
      CO_ASSERT_OK(co_await runDirectory(gc, roots->front()));
      CO_ASSERT_TRUE(renamed.has_value());
      auto tasks = co_await entries(gc, Type::ExecFile);
      CO_ASSERT_OK(tasks);
      if (phase == 2) {
        CO_ASSERT_ERROR(*renamed, MetaCode::kNotFound);
        CO_ASSERT_ERROR(co_await meta.stat({SUPER_USER, "rescued", AtFlags()}), MetaCode::kNotFound);
        CO_ASSERT_EQ(tasks->size(), 1);
        CO_ASSERT_EQ(fileIds(tasks->front()), std::vector<InodeId>{file->stat.id});
      } else {
        CO_ASSERT_OK(*renamed);
        auto kept = co_await meta.stat({SUPER_USER, "rescued", AtFlags()});
        CO_ASSERT_OK(kept);
        CO_ASSERT_EQ(kept->stat.id, file->stat.id);
        CO_ASSERT_EQ(kept->stat.nlink, 1);
        // The aborted GC page must not leave a storage-deletion task for the rescued inode.
        CO_ASSERT_TRUE(tasks->empty());
      }
      roots = co_await entries(gc, Type::ExecDir);
      CO_ASSERT_OK(roots);
      CO_ASSERT_TRUE(roots->empty());
    }());
  }
}

TEST_F(TestGcQueues, FileRenameIntoTerminalGcPage) {
  for (bool gcFirst : {false, true}) {
    SCOPED_TRACE(gcFirst);
    folly::coro::blockingWait([&]() -> CoTask<void> {
      MockCluster::Config config;
      configure(config);
      auto engine = std::make_shared<GcInterleaveEngine>();
      auto cluster = MockCluster::create(engine, config);
      auto &meta = cluster.meta().getOperator();
      auto &gc = manual(cluster.meta().getGcManager());
      auto deep = co_await meta.mkdirs({SUPER_USER, "tree/a/b", p755, true});
      CO_ASSERT_OK(deep);
      auto file = co_await meta.create({SUPER_USER, "incoming", {}, O_RDONLY, p644});
      CO_ASSERT_OK(file);
      CO_ASSERT_OK(co_await meta.remove({SUPER_USER, "tree", AtFlags(), true}));
      CO_ASSERT_OK(co_await transfer(gc, Type::EntryDir));
      auto roots = co_await entries(gc, Type::ExecDir);
      CO_ASSERT_OK(roots);
      CO_ASSERT_EQ(roots->size(), 1);
      std::optional<Result<RenameRsp>> renamed;
      auto point = gcFirst ? GcInterleaveEngine::Point::AfterClearCommit : GcInterleaveEngine::Point::BeforeClear;
      engine->setHook(point, Inode::packKey(deep->stat.id), [&]() -> CoTryTask<void> {
        renamed = co_await meta.rename({SUPER_USER, "incoming", PathAt(deep->stat.id, "file")});
        co_return Void{};
      });
      config.mock_meta().gc().set_enable(true);
      CO_ASSERT_OK(co_await runDirectory(gc, roots->front()));
      CO_ASSERT_TRUE(renamed.has_value());
      auto tasks = co_await entries(gc, Type::ExecFile);
      CO_ASSERT_OK(tasks);
      if (gcFirst) {
        CO_ASSERT_ERROR(*renamed, MetaCode::kNotFound);
        auto kept = co_await meta.stat({SUPER_USER, "incoming", AtFlags()});
        CO_ASSERT_OK(kept);
        CO_ASSERT_EQ(kept->stat.id, file->stat.id);
        CO_ASSERT_TRUE(tasks->empty());
      } else {
        CO_ASSERT_OK(*renamed);
        // The empty-page range conflict must force GC to revisit and reclaim the inserted file.
        CO_ASSERT_ERROR(co_await meta.stat({SUPER_USER, file->stat.id, AtFlags()}), MetaCode::kNotFound);
        CO_ASSERT_ERROR(co_await meta.stat({SUPER_USER, "incoming", AtFlags()}), MetaCode::kNotFound);
        CO_ASSERT_EQ(tasks->size(), 1);
        CO_ASSERT_EQ(fileIds(tasks->front()), std::vector<InodeId>{file->stat.id});
      }
      auto snapshot = engine->createReadonlyTransaction();
      auto stranded = co_await DirEntry::load(*snapshot, deep->stat.id, "file");
      CO_ASSERT_OK(stranded);
      CO_ASSERT_FALSE(stranded->has_value());
      roots = co_await entries(gc, Type::ExecDir);
      CO_ASSERT_OK(roots);
      CO_ASSERT_TRUE(roots->empty());
    }());
  }
}

TEST_F(TestGcQueues, FileExchangeRacesGcPage) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    configure(config);
    auto engine = std::make_shared<GcInterleaveEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &meta = cluster.meta().getOperator();
    auto &gc = manual(cluster.meta().getGcManager());
    auto deep = co_await meta.mkdirs({SUPER_USER, "tree/a/b", p755, true});
    CO_ASSERT_OK(deep);
    auto outgoing = co_await meta.create({SUPER_USER, "tree/a/b/file", {}, O_RDONLY, p644});
    auto incoming = co_await meta.create({SUPER_USER, "live", {}, O_RDONLY, p644});
    CO_ASSERT_OK(outgoing);
    CO_ASSERT_OK(incoming);
    CO_ASSERT_OK(co_await meta.remove({SUPER_USER, "tree", AtFlags(), true}));
    CO_ASSERT_OK(co_await transfer(gc, Type::EntryDir));
    auto roots = co_await entries(gc, Type::ExecDir);
    CO_ASSERT_OK(roots);
    CO_ASSERT_EQ(roots->size(), 1);
    bool exchanged = false;
    engine->setHook(GcInterleaveEngine::Point::BeforeClear,
                    Inode::packKey(outgoing->stat.id),
                    [&]() -> CoTryTask<void> {
                      RenameReq req(SUPER_USER, PathAt(deep->stat.id, "file"), "live");
                      req.flags = RENAME_EXCHANGE;
                      CO_RETURN_ON_ERROR(co_await meta.rename(req));
                      exchanged = true;
                      co_return Void{};
                    });
    config.mock_meta().gc().set_enable(true);
    CO_ASSERT_OK(co_await runDirectory(gc, roots->front()));
    CO_ASSERT_TRUE(exchanged);
    auto kept = co_await meta.stat({SUPER_USER, "live", AtFlags()});
    CO_ASSERT_OK(kept);
    CO_ASSERT_EQ(kept->stat.id, outgoing->stat.id);
    CO_ASSERT_EQ(kept->stat.nlink, 1);
    CO_ASSERT_ERROR(co_await meta.stat({SUPER_USER, incoming->stat.id, AtFlags()}), MetaCode::kNotFound);
    auto tasks = co_await entries(gc, Type::ExecFile);
    CO_ASSERT_OK(tasks);
    CO_ASSERT_EQ(tasks->size(), 1);
    CO_ASSERT_EQ(fileIds(tasks->front()), std::vector<InodeId>{incoming->stat.id});
    roots = co_await entries(gc, Type::ExecDir);
    CO_ASSERT_OK(roots);
    CO_ASSERT_TRUE(roots->empty());
  }());
}

TEST_F(TestGcQueues, SubdirectoryCompletionSurvivesAmbiguousCommit) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    configure(config);
    auto engine = std::make_shared<GcCommitUnknownEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &meta = cluster.meta().getOperator();
    auto &gc = manual(cluster.meta().getGcManager());
    auto root = co_await meta.mkdirs({SUPER_USER, "tree", p755, false});
    CO_ASSERT_OK(root);
    CO_ASSERT_OK(co_await meta.mkdirs({SUPER_USER, "tree/child", p755, false}));
    CO_ASSERT_OK(co_await meta.remove({SUPER_USER, "tree", AtFlags(), true}));
    CO_ASSERT_OK(co_await transfer(gc, Type::EntryDir));
    auto roots = co_await entries(gc, Type::ExecDir);
    CO_ASSERT_OK(roots);
    CO_ASSERT_EQ(roots->size(), 1);
    *engine->failClear.wlock() = DirEntry::packKey(root->stat.id, "child");
    config.mock_meta().gc().set_enable(true);
    CO_ASSERT_OK(co_await runDirectory(gc, roots->front()));
    CO_ASSERT_TRUE(engine->failClear.rlock()->empty());
    roots = co_await entries(gc, Type::ExecDir);
    CO_ASSERT_OK(roots);
    CO_ASSERT_TRUE(roots->empty());
    CO_ASSERT_ERROR(co_await meta.stat({SUPER_USER, root->stat.id, AtFlags()}), MetaCode::kNotFound);
  }());
}

TEST_F(TestGcQueues, AncestorMadeImmutableIsPreserved) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    configure(config);
    auto engine = std::make_shared<GcInterleaveEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &meta = cluster.meta().getOperator();
    auto &gc = manual(cluster.meta().getGcManager());
    auto ancestor = co_await meta.mkdirs({SUPER_USER, "tree/a/b", p755, true});
    CO_ASSERT_OK(ancestor);
    auto current = co_await meta.mkdirs({SUPER_USER, "tree/a/b/c", p755, false});
    CO_ASSERT_OK(current);
    auto file = co_await meta.create({SUPER_USER, "tree/a/b/c/file", {}, O_RDONLY, p644});
    CO_ASSERT_OK(file);
    CO_ASSERT_OK(co_await meta.remove({SUPER_USER, "tree", AtFlags(), true}));
    CO_ASSERT_OK(co_await transfer(gc, Type::EntryDir));
    auto roots = co_await entries(gc, Type::ExecDir);
    CO_ASSERT_OK(roots);
    CO_ASSERT_EQ(roots->size(), 1);
    bool protectedAncestor = false;
    engine->setHook(GcInterleaveEngine::Point::AfterRead, Inode::packKey(current->stat.id), [&]() -> CoTryTask<void> {
      CO_RETURN_ON_ERROR(
          co_await meta.setAttr(SetAttrReq::setIFlags(SUPER_USER, ancestor->stat.id, IFlags(FS_IMMUTABLE_FL))));
      protectedAncestor = true;
      co_return Void{};
    });
    config.mock_meta().gc().set_enable(true);
    CO_ASSERT_OK(co_await runDirectory(gc, roots->front()));
    CO_ASSERT_TRUE(protectedAncestor);
    CO_ASSERT_OK(co_await meta.stat({SUPER_USER, PathAt(current->stat.id, "file"), AtFlags()}));
    auto kept = co_await meta.stat({SUPER_USER, ancestor->stat.id, AtFlags()});
    CO_ASSERT_OK(kept);
    CO_ASSERT_NE(kept->stat.asDirectory().parent, ancestor->stat.asDirectory().parent);
    auto files = co_await countFiles(gc, Type::ExecFile);
    CO_ASSERT_OK(files);
    CO_ASSERT_EQ(*files, 0);
  }());
}

TEST_F(TestGcQueues, ConcurrentWriterKeepsFilePendingUntilClose) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    configure(config);
    auto engine = std::make_shared<GcInterleaveEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &meta = cluster.meta().getOperator();
    auto &gc = manual(cluster.meta().getGcManager());
    auto parent = co_await meta.mkdirs({SUPER_USER, "tree/a", p755, true});
    CO_ASSERT_OK(parent);
    auto file = co_await meta.create({SUPER_USER, "tree/a/file", {}, O_RDONLY, p644});
    CO_ASSERT_OK(file);
    CO_ASSERT_OK(co_await meta.remove({SUPER_USER, "tree", AtFlags(), true}));
    CO_ASSERT_OK(co_await transfer(gc, Type::EntryDir));
    auto roots = co_await entries(gc, Type::ExecDir);
    CO_ASSERT_OK(roots);
    CO_ASSERT_EQ(roots->size(), 1);
    auto session = MetaTestHelper::randomSession();
    bool opened = false;
    engine->setHook(GcInterleaveEngine::Point::BeforeClear, Inode::packKey(file->stat.id), [&]() -> CoTryTask<void> {
      CO_RETURN_ON_ERROR(co_await meta.open({SUPER_USER, PathAt(parent->stat.id, "file"), session, O_WRONLY, true}));
      opened = true;
      co_return Void{};
    });
    config.mock_meta().gc().set_enable(true);
    CO_ASSERT_OK(co_await runDirectory(gc, roots->front()));
    CO_ASSERT_TRUE(opened);
    auto inode = co_await meta.stat({SUPER_USER, file->stat.id, AtFlags()});
    CO_ASSERT_OK(inode);
    CO_ASSERT_EQ(inode->stat.nlink, 0);
    auto files = co_await countFiles(gc, Type::ExecFile);
    CO_ASSERT_OK(files);
    CO_ASSERT_EQ(*files, 0);
    auto pending = co_await entries(gc, Type::Retry);
    CO_ASSERT_OK(pending);
    CO_ASSERT_EQ(pending->size(), 1);
    CO_ASSERT_EQ(fileIds(pending->front()), std::vector<InodeId>{file->stat.id});
    CO_ASSERT_OK(co_await meta.close({SUPER_USER, file->stat.id, session, true, std::nullopt, std::nullopt}));
    CO_ASSERT_OK(co_await transfer(gc, Type::Retry));
    files = co_await countFiles(gc, Type::ExecFile);
    CO_ASSERT_OK(files);
    CO_ASSERT_EQ(*files, 1);
    CO_ASSERT_ERROR(co_await meta.stat({SUPER_USER, file->stat.id, AtFlags()}), MetaCode::kNotFound);
  }());
}

TEST_F(TestGcQueues, InconsistentTaskIsQuarantined) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    configure(config);
    auto engine = std::make_shared<tests::UntrackedTestMemKVEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &meta = cluster.meta().getOperator();
    auto &gc = manual(cluster.meta().getGcManager());
    std::vector<InodeId> files;
    for (auto name : {"stuck", "moves"}) {
      auto file = co_await meta.create({SUPER_USER, name, {}, O_RDONLY, p644});
      CO_ASSERT_OK(file);
      files.push_back(file->stat.id);
      CO_ASSERT_OK(co_await meta.remove({SUPER_USER, name, AtFlags(), false}));
    }
    // Make one task permanently unreclaimable: an immutable file is never removed by GC.
    {
      auto txn = engine->createReadWriteTransaction();
      auto inode = co_await Inode::load(*txn, files.front());
      CO_ASSERT_OK(inode);
      CO_ASSERT_TRUE(inode->has_value());
      (**inode).acl.iflags = IFlags(FS_IMMUTABLE_FL);
      CO_ASSERT_OK(co_await (**inode).store(*txn));
      CO_ASSERT_OK(co_await txn->commit());
    }
    // The broken task must not stall the shard: it is parked in the retry queue, which has its own
    // shards, and the rest of the page is transferred.
    CO_ASSERT_OK(co_await transfer(gc, Type::EntryFile));
    auto ready = co_await entries(gc, Type::ExecFile);
    CO_ASSERT_OK(ready);
    CO_ASSERT_EQ(ready->size(), 1);
    CO_ASSERT_EQ(fileIds(ready->front()), std::vector<InodeId>{files.back()});
    auto retries = co_await entries(gc, Type::Retry);
    CO_ASSERT_OK(retries);
    CO_ASSERT_EQ(retries->size(), 1);
    CO_ASSERT_EQ(retries->front().kind(), GcTaskKind::PendingFile);
    CO_ASSERT_EQ(fileIds(retries->front()), std::vector<InodeId>{files.front()});
    // The quarantined file keeps its inode; the transferred one is already gone.
    CO_ASSERT_OK(co_await meta.stat({SUPER_USER, files.front(), AtFlags()}));
    CO_ASSERT_ERROR(co_await meta.stat({SUPER_USER, files.back(), AtFlags()}), MetaCode::kNotFound);
  }());
}

TEST_F(TestGcQueues, MissingDirectoryInodePreservesChildrenAndTask) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    configure(config);
    auto engine = std::make_shared<tests::UntrackedTestMemKVEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &meta = cluster.meta().getOperator();
    auto &gc = manual(cluster.meta().getGcManager());
    auto directory = co_await meta.mkdirs({SUPER_USER, "broken", p755, false});
    CO_ASSERT_OK(directory);
    auto file = co_await meta.create({SUPER_USER, "broken/file", {}, O_RDONLY, p644});
    CO_ASSERT_OK(file);
    CO_ASSERT_OK(co_await meta.remove({SUPER_USER, "broken", AtFlags(), true}));
    CO_ASSERT_OK(co_await transfer(gc, Type::EntryDir));
    auto tasks = co_await entries(gc, Type::ExecDir);
    CO_ASSERT_OK(tasks);
    CO_ASSERT_EQ(tasks->size(), 1);
    auto task = tasks->front();
    // Corrupt metadata deliberately. A lost commit reply cannot produce this state because
    // normal completion deletes the root inode and task in the same transaction.
    {
      auto txn = engine->createReadWriteTransaction();
      CO_ASSERT_OK(co_await txn->clear(Inode::packKey(directory->stat.id)));
      CO_ASSERT_OK(co_await txn->commit());
    }
    config.mock_meta().gc().set_enable(true);
    CO_ASSERT_ERROR(co_await runDirectory(gc, task), MetaCode::kInconsistent);
    auto stillQueued = co_await entries(gc, Type::ExecDir);
    CO_ASSERT_OK(stillQueued);
    CO_ASSERT_EQ(stillQueued->size(), 1);
    CO_ASSERT_EQ(stillQueued->front().taskKey, task.taskKey);
    // The worker retains the failed task through its normal retry handoff, without reclaiming
    // children whose directory metadata could not be validated.
    CO_ASSERT_ERROR(co_await executeTask(gc, queueOf(gc, task), task), MetaCode::kInconsistent);
    auto retries = co_await entries(gc, Type::Retry);
    CO_ASSERT_OK(retries);
    CO_ASSERT_EQ(retries->size(), 1);
    // The retry keeps the task and adds the failed execution to the root's progress.
    auto retried = retries->front().as<GcDirectory>();
    CO_ASSERT_EQ(retried.directories.size(), 1);
    CO_ASSERT_EQ(retried.directories.front().progress.executions, 1);
    retried.directories.front().progress = task.as<GcDirectory>().directories.front().progress;
    CO_ASSERT_EQ(retried, task.as<GcDirectory>());
    auto txn = engine->createReadonlyTransaction();
    auto child = co_await DirEntry::snapshotLoad(*txn, directory->stat.id, "file");
    CO_ASSERT_OK(child);
    CO_ASSERT_TRUE(child->has_value());
    CO_ASSERT_EQ((**child).id, file->stat.id);
    auto inode = co_await Inode::snapshotLoad(*txn, file->stat.id);
    CO_ASSERT_OK(inode);
    CO_ASSERT_TRUE(inode->has_value());
    CO_ASSERT_EQ((**inode).nlink, 1);
    auto files = co_await entries(gc, Type::ExecFile);
    CO_ASSERT_OK(files);
    CO_ASSERT_TRUE(files->empty());
  }());
}

TEST_F(TestGcQueues, BatchHardlinksImmutableAndBusyFile) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    configure(config);
    auto engine = std::make_shared<tests::UntrackedTestMemKVEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &meta = cluster.meta().getOperator();
    auto &gc = manual(cluster.meta().getGcManager());
    CO_ASSERT_OK(co_await meta.mkdirs({SUPER_USER, "dir", p755, false}));
    auto linked = co_await meta.create({SUPER_USER, "dir/link1", {}, O_RDONLY, p644});
    CO_ASSERT_OK(linked);
    CO_ASSERT_OK(co_await meta.hardLink({SUPER_USER, "dir/link1", "dir/link2", AtFlags()}));
    auto session = MetaTestHelper::randomSession();
    auto busy = co_await meta.create({SUPER_USER, "dir/busy", session, O_RDWR, p644});
    CO_ASSERT_OK(busy);
    auto &storage = cluster.meta().getStorageClient();
    co_await randomWrite(meta, storage, linked->stat, 0, 4096);
    co_await randomWrite(meta, storage, busy->stat, 0, 4096);
    auto immutable = co_await meta.create({SUPER_USER, "dir/immutable", {}, O_RDONLY, p644});
    CO_ASSERT_OK(immutable);
    CO_ASSERT_OK(co_await meta.setAttr(SetAttrReq::setIFlags(SUPER_USER, "dir/immutable", IFlags(FS_IMMUTABLE_FL))));
    CO_ASSERT_OK(co_await meta.remove({SUPER_USER, "dir", AtFlags(), true}));
    CO_ASSERT_OK(co_await transfer(gc, Type::EntryDir));
    auto roots = co_await entries(gc, Type::ExecDir);
    CO_ASSERT_EQ(roots->size(), 1);
    config.mock_meta().gc().set_enable(true);
    CO_ASSERT_OK(co_await runDirectory(gc, roots->front()));
    // The walk deleted the hardlinked file's inode and queued its chunks; the busy file keeps its
    // inode (unlinked) and waits in the retry queue as a pending file.
    auto batches = co_await entries(gc, Type::ExecFile);
    CO_ASSERT_OK(batches);
    CO_ASSERT_EQ(batches->size(), 1);
    CO_ASSERT_EQ(fileIds(batches->front()), std::vector<InodeId>{linked->stat.id});
    CO_ASSERT_EQ(batches->front().as<GcFileBatch>().priority, GcFilePriority::kSmall);
    CO_ASSERT_ERROR(co_await meta.stat({SUPER_USER, linked->stat.id, AtFlags()}), MetaCode::kNotFound);
    auto retries = co_await entries(gc, Type::Retry);
    CO_ASSERT_OK(retries);
    CO_ASSERT_EQ(retries->size(), 1);
    CO_ASSERT_EQ(retries->front().kind(), GcTaskKind::PendingFile);
    CO_ASSERT_EQ(fileIds(retries->front()), std::vector<InodeId>{busy->stat.id});
    auto kept = co_await meta.stat({SUPER_USER, busy->stat.id, AtFlags()});
    CO_ASSERT_OK(kept);
    CO_ASSERT_EQ(kept->stat.nlink, 0);
    CO_ASSERT_OK(co_await runFiles(gc, batches->front()));
    CO_ASSERT_OK(co_await meta.stat({SUPER_USER, immutable->stat.id, AtFlags()}));
    CO_ASSERT_OK(co_await meta.close({SUPER_USER, busy->stat.id, session, true, std::nullopt, std::nullopt}));
    CO_ASSERT_OK(co_await transfer(gc, Type::Retry));
    batches = co_await entries(gc, Type::ExecFile);
    CO_ASSERT_EQ(batches->size(), 1);
    CO_ASSERT_EQ(fileIds(batches->front()), std::vector<InodeId>{busy->stat.id});
    CO_ASSERT_ERROR(co_await meta.stat({SUPER_USER, busy->stat.id, AtFlags()}), MetaCode::kNotFound);
    CO_ASSERT_OK(co_await runFiles(gc, batches->front()));
    retries = co_await entries(gc, Type::Retry);
    CO_ASSERT_TRUE(retries->empty());
    auto chunks = co_await queryTotalChunks(storage, *cluster.mgmtdClient());
    CO_ASSERT_OK(chunks);
    CO_ASSERT_EQ(*chunks, 0);
  }());
}

TEST_F(TestGcQueues, MissingBlobInodePreservesTask) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    configure(config);
    config.mock_meta().set_enable_blob_dir(true);
    auto engine = std::make_shared<tests::UntrackedTestMemKVEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &meta = cluster.meta().getOperator();
    auto &gc = manual(cluster.meta().getGcManager());
    auto blob = co_await meta.mkdirs({SUPER_USER, "blob", p755, false, std::nullopt, true});
    CO_ASSERT_OK(blob);
    CO_ASSERT_OK(co_await meta.remove({SUPER_USER, "blob", AtFlags(), true}));
    auto tasks = co_await entries(gc, Type::EntryBlob);
    CO_ASSERT_OK(tasks);
    CO_ASSERT_EQ(tasks->size(), 1);
    const auto task = tasks->front();
    {
      auto txn = engine->createReadWriteTransaction();
      CO_ASSERT_OK(co_await txn->clear(Inode::packKey(blob->stat.id)));
      CO_ASSERT_OK(co_await txn->commit());
    }
    // Blob directories have no FDB children, so an empty namespace cannot justify forgetting
    // their task when the inode/layout is missing.
    CO_ASSERT_ERROR(co_await runBlob(gc, task), MetaCode::kInconsistent);
    tasks = co_await entries(gc, Type::EntryBlob);
    CO_ASSERT_OK(tasks);
    CO_ASSERT_EQ(tasks->size(), 1);
    CO_ASSERT_EQ(tasks->front().taskKey, task.taskKey);
    CO_ASSERT_FALSE(tasks->front().as<GcBlob>().sweepStarted);
    config.mock_meta().gc().set_enable(true);
    CO_ASSERT_ERROR(co_await executeTask(gc, queueOf(gc, task), task), MetaCode::kInconsistent);
    auto retries = co_await entries(gc, Type::Retry);
    CO_ASSERT_OK(retries);
    CO_ASSERT_EQ(retries->size(), 1);
    CO_ASSERT_EQ(retries->front().as<GcBlob>(), task.as<GcBlob>());
  }());
}

TEST_F(TestGcQueues, InterruptedBlobSweepRestartsWait) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    configure(config);
    auto engine = std::make_shared<tests::UntrackedTestMemKVEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &meta = cluster.meta().getOperator();
    auto &gc = manual(cluster.meta().getGcManager());
    auto blob = co_await meta.mkdirs({SUPER_USER, "blob", p755, false, std::nullopt, true});
    CO_ASSERT_OK(blob);
    CO_ASSERT_OK(co_await meta.remove({SUPER_USER, "blob", AtFlags(), true}));
    auto tasks = co_await entries(gc, Type::EntryBlob);
    CO_ASSERT_EQ(tasks->size(), 1);
    auto task = tasks->front();
    auto started = task.as<GcBlob>();
    started.sweepStarted = true;
    auto txn = engine->createReadWriteTransaction();
    CO_ASSERT_OK(co_await txn->set(task.taskKey, serde::serialize(started)));
    CO_ASSERT_OK(co_await txn->commit());
    auto start = UtcTime::now();
    // The run sees the persisted marker even though its scan snapshot predates it.
    CO_ASSERT_OK(co_await runBlob(gc, task));
    tasks = co_await entries(gc, Type::EntryBlob);
    CO_ASSERT_EQ(tasks->size(), 1);
    CO_ASSERT_FALSE(tasks->front().as<GcBlob>().sweepStarted);
    CO_ASSERT_GE(*GcQueues::timeOf(tasks->front()), start);
    CO_ASSERT_NE(tasks->front().taskKey, task.taskKey);
    CO_ASSERT_OK(co_await meta.stat({SUPER_USER, blob->stat.id, AtFlags()}));
  }());
}

TEST_F(TestGcQueues, FdbBatchesUseOneCommitVersion) {
  auto clusterFile = std::getenv("FDB_UNITTEST_CLUSTER");
  if (!clusterFile) GTEST_SKIP() << "FDB_UNITTEST_CLUSTER not set";
  folly::coro::blockingWait([&]() -> CoTask<void> {
    fdb::DB db(clusterFile, false);
    CO_ASSERT_FALSE(db.error());
    auto engine = std::make_shared<tests::UntrackedTestFDBKVEngine>(std::move(db));
    MockCluster::Config config;
    configure(config);
    config.mock_meta().gc().set_gc_file_batch_size(2);
    config.mock_meta().gc().set_gc_directory_entry_batch(8);
    auto cluster = MockCluster::create(engine, config);
    auto &meta = cluster.meta().getOperator();
    auto &gc = manual(cluster.meta().getGcManager());
    CO_ASSERT_OK(co_await meta.mkdirs({SUPER_USER, "gc-v2-fdb", p755, false}));
    for (size_t i = 0; i < 6; ++i) {
      CO_ASSERT_OK(co_await meta.create({SUPER_USER, fmt::format("gc-v2-fdb/{}", i), {}, O_RDONLY, p644}));
    }
    CO_ASSERT_OK(co_await meta.remove({SUPER_USER, "gc-v2-fdb", AtFlags(), true}));
    CO_ASSERT_OK(co_await transfer(gc, Type::EntryDir));
    auto roots = co_await entries(gc, Type::ExecDir);
    CO_ASSERT_EQ(roots->size(), 1);
    config.mock_meta().gc().set_enable(true);
    CO_ASSERT_OK(co_await runDirectory(gc, roots->front()));
    auto batches = co_await entries(gc, Type::ExecFile);
    CO_ASSERT_OK(batches);
    CO_ASSERT_EQ(batches->size(), 3);
    // Real FDB assigns the SAME 10 bytes to all mutations in a transaction. The
    // explicit user suffix must distinguish the batches (MemKV stamps each mutation).
    for (size_t i = 0; i < batches->size(); ++i) {
      CO_ASSERT_EQ((*batches)[i].sortKey.substr(1, 10), batches->front().sortKey.substr(1, 10));
      if (i) CO_ASSERT_LT((*batches)[i - 1].sortKey, (*batches)[i].sortKey);
      CO_ASSERT_EQ(fileIds((*batches)[i]).size(), 2);
      CO_ASSERT_OK(co_await runFiles(gc, (*batches)[i]));
    }
    batches = co_await entries(gc, Type::ExecFile);
    CO_ASSERT_TRUE(batches->empty());
  }());
}

TEST_F(TestGcQueues, HeadAgeReportsOldestTaskOfEachLane) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    configure(config);
    config.mock_meta().gc().set_small_file_size(1);
    config.mock_meta().gc().set_large_file_size(2);
    config.mock_meta().gc().set_xlarge_file_size(3);
    auto engine = std::make_shared<tests::UntrackedTestMemKVEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &meta = cluster.meta().getOperator();
    auto &manager = cluster.meta().getGcManager();
    auto &gc = manual(manager);
    stopFileWorkers(manager);
    config.mock_meta().gc().set_enable(true);

    auto rewrite = [&](Entry task, UtcTime enqueuedAt) -> CoTask<void> {
      std::visit(
          [&](auto &payload) {
            if constexpr (requires { payload.execEnqueuedAt; }) payload.execEnqueuedAt = enqueuedAt;
          },
          task.payload);
      auto value = std::visit([](const auto &payload) { return serde::serialize(payload); }, task.payload);
      auto txn = engine->createReadWriteTransaction();
      CO_ASSERT_OK(co_await txn->set(task.taskKey, value));
      CO_ASSERT_OK(co_await txn->commit());
    };
    const std::vector<std::string> lanes{"file_small", "file_medium", "file_large", "file_xlarge", "directory"};

    // Empty lanes report zero instead of nothing.
    co_await reportHeadAges(gc);
    auto ages = collectHeadAges();
    for (const auto &lane : lanes) {
      CO_ASSERT_TRUE(ages.contains(lane));
      CO_ASSERT_EQ(ages.at(lane), 0);
    }

    // One batch per lane. The small batch is the oldest and sorts last.
    std::map<std::string, Entry> tasks;
    for (size_t length = 0; length < 4; ++length) {
      auto name = fmt::format("age-{}", length);
      auto file = co_await meta.create({SUPER_USER, name, {}, O_RDONLY, p644});
      CO_ASSERT_OK(file);
      if (length) {
        co_await randomWrite(meta, cluster.meta().getStorageClient(), file->stat, 0, length);
        CO_ASSERT_OK(co_await meta.sync({SUPER_USER, file->stat.id, true, std::nullopt, std::nullopt}));
      }
      CO_ASSERT_OK(co_await meta.remove({SUPER_USER, name, AtFlags(), false}));
      CO_ASSERT_OK(co_await transfer(gc, Type::EntryFile));
    }
    auto batches = co_await entries(gc, Type::ExecFile);
    CO_ASSERT_OK(batches);
    CO_ASSERT_EQ(batches->size(), 4);
    for (const auto &batch : *batches) {
      tasks.emplace(laneName(batch.as<GcFileBatch>().priority), batch);
    }
    CO_ASSERT_EQ(tasks.size(), 4);
    co_await rewrite(tasks.at("file_small"), UtcTime::now() - 3_h);
    co_await rewrite(tasks.at("file_medium"), UtcTime::now() - 2_h);
    co_await rewrite(tasks.at("file_large"), UtcTime::now() + 1_h);  // clock skew clamps to zero
    co_await rewrite(tasks.at("file_xlarge"), UtcTime::now() - 1_h);
    co_await reportHeadAges(gc);
    ages = collectHeadAges();
    CO_ASSERT_GE(ages.at("file_small"), (3_h).asMs().count());
    CO_ASSERT_LT(ages.at("file_small"), (4_h).asMs().count());
    CO_ASSERT_GE(ages.at("file_medium"), (2_h).asMs().count());
    CO_ASSERT_LT(ages.at("file_medium"), (3_h).asMs().count());
    CO_ASSERT_EQ(ages.at("file_large"), 0);
    CO_ASSERT_GE(ages.at("file_xlarge"), (1_h).asMs().count());
    CO_ASSERT_LT(ages.at("file_xlarge"), (2_h).asMs().count());

    // Executing the batch removes it from the queue, emptying the lane.
    batches = co_await entries(gc, Type::ExecFile);
    CO_ASSERT_OK(batches);
    for (const auto &batch : *batches) {
      if (laneOf(batch.as<GcFileBatch>().priority) == Lane::FILE_SMALL) {
        CO_ASSERT_OK(co_await runFiles(gc, batch));
      }
    }
    co_await reportHeadAges(gc);
    ages = collectHeadAges();
    CO_ASSERT_EQ(ages.at("file_small"), 0);
    CO_ASSERT_GE(ages.at("file_medium"), (2_h).asMs().count());

    CO_ASSERT_OK(co_await meta.mkdirs({SUPER_USER, "directory", p755, false}));
    CO_ASSERT_OK(co_await meta.create({SUPER_USER, "directory/file", {}, O_RDONLY, p644}));
    CO_ASSERT_OK(co_await meta.remove({SUPER_USER, "directory", AtFlags(), true}));
    CO_ASSERT_OK(co_await transfer(gc, Type::EntryDir));
    auto directories = co_await entries(gc, Type::ExecDir);
    CO_ASSERT_OK(directories);
    CO_ASSERT_EQ(directories->size(), 1);
    co_await rewrite(directories->front(), UtcTime::now() - 1_h);
    co_await reportHeadAges(gc);
    CO_ASSERT_GE(collectHeadAges().at("directory"), (1_h).asMs().count());
  }());
}

TEST_F(TestGcQueues, KeyLayoutIsolatesQueuesAndPadding) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    configure(config);
    auto engine = std::make_shared<tests::UntrackedTestMemKVEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &meta = cluster.meta().getOperator();
    auto &gc = manual(cluster.meta().getGcManager());
    auto node = nodeOf(gc);
    // Queues are laid out node-major, then type, then shard; the padding of a queue sorts right
    // before its tasks, so every pair of adjacent task ranges is separated by one padding range.
    std::vector<std::string> keys;
    for (auto type : magic_enum::enum_values<Type>()) {
      CO_ASSERT_GT(GcQueues::shards(type), 0);
      for (size_t shard = 0; shard < GcQueues::shards(type); ++shard) {
        GcQueues::QueueId id{node, type, shard};
        keys.push_back(GcQueues::paddingPrefix(id));
        keys.push_back(GcQueues::paddingKey(id, 0));
        keys.push_back(GcQueues::paddingKey(id, 1));
        keys.push_back(GcQueues::queuePrefix(id) + '\x01');
      }
    }
    keys.push_back(GcQueues::queuePrefix({flat::NodeId(node.toUnderType() + 1), Type::EntryFile, 0}));
    CO_ASSERT_TRUE(std::is_sorted(keys.begin(), keys.end()));
    CO_ASSERT_EQ(std::adjacent_find(keys.begin(), keys.end()), keys.end());
    // Padding is invisible to the queue: a listing only returns decodable tasks.
    GcQueues::QueueId id{node, Type::EntryFile, 0};
    {
      auto txn = engine->createReadWriteTransaction();
      CO_ASSERT_OK(co_await txn->set(GcQueues::paddingKey(id, 0), std::string(16, 'p')));
      CO_ASSERT_OK(co_await txn->commit());
    }
    auto file = co_await meta.create({SUPER_USER, "file", {}, O_RDONLY, p644});
    CO_ASSERT_OK(file);
    CO_ASSERT_OK(co_await meta.remove({SUPER_USER, "file", AtFlags(), false}));
    auto tasks = co_await entries(gc, Type::EntryFile);
    CO_ASSERT_OK(tasks);
    CO_ASSERT_EQ(tasks->size(), 1);
    const auto &entry = tasks->front();
    CO_ASSERT_EQ(entry.queueId.node, node);
    CO_ASSERT_EQ(entry.queueId.type, Type::EntryFile);
    CO_ASSERT_EQ(fileIds(entry), std::vector<InodeId>{file->stat.id});
    CO_ASSERT_EQ(entry.sortKey.size(), 8 + 10 + 4);  // time + versionstamp + sequence
    CO_ASSERT_TRUE(GcQueues::timeOf(entry).has_value());
    CO_ASSERT_TRUE(entry.taskKey.starts_with(GcQueues::queuePrefix(entry.queueId)));
    // The raw key/value round-trips through decode(), which the admin CLI relies on.
    auto txn = engine->createReadonlyTransaction();
    auto value = co_await txn->snapshotGet(entry.taskKey);
    CO_ASSERT_OK(value);
    CO_ASSERT_TRUE(value->has_value());
    auto decoded = GcQueues::decode(entry.taskKey, **value);
    CO_ASSERT_OK(decoded);
    CO_ASSERT_EQ(decoded->payload, entry.payload);
    CO_ASSERT_EQ(decoded->sortKey, entry.sortKey);
    CO_ASSERT_ERROR(GcQueues::decode(GcQueues::paddingKey(id, 0), ""), MetaCode::kInconsistent);
    CO_ASSERT_ERROR(GcQueues::decode(entry.taskKey, "garbage"), MetaCode::kInconsistent);
    // With a single node, distributed and local placement both stay on this node's queues.
    config.mock_meta().gc().set_distributed_gc(true);
    CO_ASSERT_OK(co_await meta.create({SUPER_USER, "other", {}, O_RDONLY, p644}));
    CO_ASSERT_OK(co_await meta.remove({SUPER_USER, "other", AtFlags(), false}));
    tasks = co_await entries(gc, Type::EntryFile);
    CO_ASSERT_EQ(tasks->size(), 2);
  }());
}

TEST_F(TestGcQueues, FilePriorityBoundaries) {
  GcConfig config;
  // Assert the on-disk bytes, including the values written by older nodes.
  EXPECT_EQ(filePriority(16_MB - 1, config), 192);
  EXPECT_EQ(filePriority(16_MB, config), 128);
  EXPECT_EQ(filePriority(64_MB - 1, config), 128);
  EXPECT_EQ(filePriority(64_MB, config), 64);
  EXPECT_EQ(filePriority(1_GB - 1, config), 64);
  EXPECT_EQ(filePriority(1_GB, config), 32);
  config.set_xlarge_file_size(2_GB);
  EXPECT_EQ(filePriority(1_GB, config), 64);
  EXPECT_EQ(filePriority(2_GB, config), 32);

  EXPECT_EQ(laneOf(0), Lane::FILE_XLARGE);
  EXPECT_EQ(laneOf(32), Lane::FILE_XLARGE);
  EXPECT_EQ(laneOf(63), Lane::FILE_XLARGE);
  EXPECT_EQ(laneOf(64), Lane::FILE_LARGE);
  EXPECT_EQ(laneOf(127), Lane::FILE_LARGE);
  EXPECT_EQ(laneOf(128), Lane::FILE_MEDIUM);
  EXPECT_EQ(laneOf(191), Lane::FILE_MEDIUM);
  EXPECT_EQ(laneOf(192), Lane::FILE_SMALL);
  EXPECT_EQ(laneOf(255), Lane::FILE_SMALL);
}

TEST_F(TestGcQueues, FileClassOrdersExecutionQueue) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    configure(config);
    // Classify by length: an empty file is small, anything written is large.
    config.mock_meta().gc().set_small_file_size(1);
    config.mock_meta().gc().set_large_file_size(2);
    auto engine = std::make_shared<tests::UntrackedTestMemKVEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &meta = cluster.meta().getOperator();
    auto &storage = cluster.meta().getStorageClient();
    auto &gc = manual(cluster.meta().getGcManager());
    // Small files enter first; the large file still sorts ahead of them in every shard.
    std::vector<InodeId> small;
    for (size_t i = 0; i < 8; ++i) {
      auto name = fmt::format("small-{}", i);
      auto file = co_await meta.create({SUPER_USER, name, {}, O_RDONLY, p644});
      CO_ASSERT_OK(file);
      small.push_back(file->stat.id);
      CO_ASSERT_OK(co_await meta.remove({SUPER_USER, name, AtFlags(), false}));
    }
    CO_ASSERT_OK(co_await transfer(gc, Type::EntryFile));
    auto large = co_await meta.create({SUPER_USER, "large", {}, O_RDONLY, p644});
    CO_ASSERT_OK(large);
    co_await randomWrite(meta, storage, large->stat, 0, 4096);
    CO_ASSERT_OK(co_await meta.sync({SUPER_USER, large->stat.id, true, std::nullopt, std::nullopt}));
    CO_ASSERT_OK(co_await meta.remove({SUPER_USER, "large", AtFlags(), false}));
    CO_ASSERT_OK(co_await transfer(gc, Type::EntryFile));
    auto tasks = co_await entries(gc, Type::ExecFile);
    CO_ASSERT_OK(tasks);
    CO_ASSERT_GE(tasks->size(), 2);
    CO_ASSERT_EQ(tasks->front().as<GcFileBatch>().priority, GcFilePriority::kLarge);
    CO_ASSERT_EQ(fileIds(tasks->front()), std::vector<InodeId>{large->stat.id});
    // The record carries what chunk removal needs; the inode itself is gone.
    CO_ASSERT_EQ(tasks->front().as<GcFileBatch>().files.front().length, 4096);
    CO_ASSERT_ERROR(co_await meta.stat({SUPER_USER, large->stat.id, AtFlags()}), MetaCode::kNotFound);
    CO_ASSERT_EQ(static_cast<uint8_t>(tasks->front().sortKey.front()), GcFilePriority::kLarge);
    size_t files = 0;
    for (size_t i = 1; i < tasks->size(); ++i) {
      CO_ASSERT_EQ((*tasks)[i].as<GcFileBatch>().priority, GcFilePriority::kSmall);
      CO_ASSERT_EQ(static_cast<uint8_t>((*tasks)[i].sortKey.front()), GcFilePriority::kSmall);
      files += fileIds((*tasks)[i]).size();
    }
    CO_ASSERT_EQ(files, small.size());
    // Persisted priorities select distinct worker scheduling lanes.
    auto queue = queueOf(gc, tasks->front());
    CO_ASSERT_EQ(priorityOf(GcFilePriority::kXLarge), GcWorkerPriority::kXLarge);
    CO_ASSERT_EQ(priorityOf(GcFilePriority::kLarge), GcWorkerPriority::kLarge);
    CO_ASSERT_EQ(laneOf(GcFilePriority::kLarge), Lane::FILE_LARGE);
    CO_ASSERT_EQ(laneOf(GcFilePriority::kSmall), Lane::FILE_SMALL);
    // A tier inserted between two classes maps to the nearest lane and keeps its place in the key.
    CO_ASSERT_EQ(laneOf(GcFilePriority::kLarge + 1), Lane::FILE_LARGE);
    CO_ASSERT_EQ(laneOf(GcFilePriority::kMedium), Lane::FILE_MEDIUM);
    CO_ASSERT_EQ(priorityOf(GcFilePriority::kMedium), GcWorkerPriority::kMedium);
    CO_ASSERT_EQ(priorityOf(GcFilePriority::kSmall), GcWorkerPriority::kSmall);
    CO_ASSERT_NE(queue, nullptr);
  }());
}

TEST_F(TestGcQueues, OnlySmallFilesShareExecutionTasks) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    configure(config);
    config.mock_meta().gc().set_small_file_size(4);
    config.mock_meta().gc().set_large_file_size(32);
    config.mock_meta().gc().set_xlarge_file_size(128);
    config.mock_meta().gc().set_gc_file_batch_size(512);
    config.mock_meta().gc().set_gc_directory_entry_batch(1024);
    auto engine = std::make_shared<tests::UntrackedTestMemKVEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &meta = cluster.meta().getOperator();
    auto &storage = cluster.meta().getStorageClient();
    auto &gc = manual(cluster.meta().getGcManager());
    CO_ASSERT_OK(co_await meta.mkdirs({SUPER_USER, "tree", p755, false}));
    for (uint64_t length : {0, 8, 64, 128}) {
      for (size_t i = 0; i < (length == 0 ? 200 : 3); ++i) {
        auto file = co_await meta.create({SUPER_USER, fmt::format("tree/{}-{}", length, i), {}, O_RDONLY, p644});
        CO_ASSERT_OK(file);
        co_await randomWrite(meta, storage, file->stat, 0, 1);
        auto txn = engine->createReadWriteTransaction();
        auto inode = co_await Inode::load(*txn, file->stat.id);
        CO_ASSERT_OK(inode);
        CO_ASSERT_TRUE(inode->has_value());
        (**inode).asFile().length = length;
        CO_ASSERT_OK(co_await (**inode).store(*txn));
        CO_ASSERT_OK(co_await txn->commit());
      }
    }
    auto chunks = co_await queryTotalChunks(storage, *cluster.mgmtdClient());
    CO_ASSERT_OK(chunks);
    CO_ASSERT_EQ(*chunks, 209);
    CO_ASSERT_OK(co_await meta.remove({SUPER_USER, "tree", AtFlags(), true}));
    CO_ASSERT_OK(co_await transfer(gc, Type::EntryDir));
    config.mock_meta().gc().set_enable(true);
    CO_ASSERT_OK(co_await drainDirectories(gc));
    auto tasks = co_await entries(gc, Type::ExecFile);
    CO_ASSERT_OK(tasks);
    CO_ASSERT_EQ(tasks->size(), 10);
    std::map<uint8_t, size_t> tasksByPriority;
    for (const auto &task : *tasks) {
      const auto &batch = task.as<GcFileBatch>();
      ++tasksByPriority[batch.priority];
      CO_ASSERT_EQ(batch.files.size(), batch.priority == GcFilePriority::kSmall ? 200 : 1);
    }
    CO_ASSERT_EQ(tasksByPriority[GcFilePriority::kSmall], 1);
    CO_ASSERT_EQ(tasksByPriority[GcFilePriority::kMedium], 3);
    CO_ASSERT_EQ(tasksByPriority[GcFilePriority::kLarge], 3);
    CO_ASSERT_EQ(tasksByPriority[GcFilePriority::kXLarge], 3);
    // Execute the persisted 200-file batch, including actual chunk removal.
    for (const auto &task : *tasks) CO_ASSERT_OK(co_await runFiles(gc, task));
    chunks = co_await queryTotalChunks(storage, *cluster.mgmtdClient());
    CO_ASSERT_OK(chunks);
    CO_ASSERT_EQ(*chunks, 0);
    tasks = co_await entries(gc, Type::ExecFile);
    CO_ASSERT_OK(tasks);
    CO_ASSERT_TRUE(tasks->empty());
    auto retries = co_await entries(gc, Type::Retry);
    CO_ASSERT_OK(retries);
    CO_ASSERT_TRUE(retries->empty());
  }());
}

TEST_F(TestGcQueues, CompactFileBatchRemovesBothLayouts) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    configure(config);
    auto engine = std::make_shared<tests::UntrackedTestMemKVEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &meta = cluster.meta().getOperator();
    auto &storage = cluster.meta().getStorageClient();
    auto &gc = manual(cluster.meta().getGcManager());
    auto created = co_await meta.create({SUPER_USER, "migrating", {}, O_RDONLY, p644});
    CO_ASSERT_OK(created);
    Inode inode(created->stat);
    auto &file = inode.asFile();
    file.length = 4096;
    file.dynStripe = 1;
    file.truncateVer = 12345;
    file.flags = File::Flags(File::Flags::kHasHole);
    file.physicalSize = 8192;
    file.exclusiveWriteToken = Uuid::random();
    file.secondaryLayout = file.layout;
    file.secondaryLayout->version = LayoutVersion(file.layout.version + 1);
    file.secondaryLayoutStatus = SecondaryLayoutStatus::MIGRATING;
    co_await randomWrite(meta, storage, inode, 0, 4096);
    auto secondary = inode;
    secondary.asFile().layout = *file.secondaryLayout;
    secondary.asFile().dynStripe = 0;
    CO_ASSERT_GT(secondary.asFile().layout.stripeSize, file.dynStripe);
    // A secondary layout owns its entire stripe, even when the primary has only one stripe.
    co_await randomWrite(meta, storage, secondary, file.layout.chunkSize, 4096);
    auto chunks = co_await queryTotalChunks(storage, *cluster.mgmtdClient());
    CO_ASSERT_OK(chunks);
    CO_ASSERT_EQ(*chunks, 2);
    auto txn = engine->createReadWriteTransaction();
    CO_ASSERT_OK(co_await inode.store(*txn));
    CO_ASSERT_OK(co_await txn->commit());
    CO_ASSERT_OK(co_await meta.remove({SUPER_USER, "migrating", AtFlags(), false}));
    CO_ASSERT_OK(co_await transfer(gc, Type::EntryFile));
    auto tasks = co_await entries(gc, Type::ExecFile);
    CO_ASSERT_OK(tasks);
    CO_ASSERT_EQ(tasks->size(), 1);
    const auto &queued = tasks->front().as<GcFileBatch>().files.front();
    CO_ASSERT_EQ(queued.id, inode.id);
    CO_ASSERT_EQ(queued.owner, inode.acl.uid);
    CO_ASSERT_EQ(queued.length, file.length);
    CO_ASSERT_EQ(queued.dynStripe, 1);
    CO_ASSERT_EQ(queued.layout, file.layout);
    CO_ASSERT_EQ(queued.secondaryLayout, file.secondaryLayout);
    CO_ASSERT_LT(serde::serialize(queued).size(), serde::serialize(inode).size());
    CO_ASSERT_ERROR(co_await meta.stat({SUPER_USER, inode.id, AtFlags()}), MetaCode::kNotFound);
    config.mock_meta().gc().set_enable(true);
    CO_ASSERT_OK(co_await runFiles(gc, tasks->front()));
    chunks = co_await queryTotalChunks(storage, *cluster.mgmtdClient());
    CO_ASSERT_OK(chunks);
    CO_ASSERT_EQ(*chunks, 0);

    // An inactive secondary layout never participates in deletion or occupies queue space.
    file.secondaryLayout = chainListLayout();
    file.secondaryLayoutStatus = SecondaryLayoutStatus::INVALID;
    auto layoutBytes = serde::serialize(*file.secondaryLayout).size();
    auto compact = GcFile::fromInode(inode);
    CO_ASSERT_FALSE(compact.secondaryLayout);
    CO_ASSERT_GE(serde::serialize(inode).size() - serde::serialize(compact).size(), layoutBytes);
  }());
}

TEST_F(TestGcQueues, RecursivePermissionPreservesNonemptyDirectory) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    configure(config);
    config.mock_meta().set_recursive_remove_perm_check(0);
    auto engine = std::make_shared<tests::UntrackedTestMemKVEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &meta = cluster.meta().getOperator();
    auto &gc = manual(cluster.meta().getGcManager());
    auto ua = flat::UserInfo(flat::Uid(1), flat::Gid(1));
    auto ub = flat::UserInfo(flat::Uid(2), flat::Gid(2));
    CO_ASSERT_OK(co_await meta.mkdirs({SUPER_USER, "share", p777, false}));
    auto root = co_await meta.mkdirs({ua, "share/tree", p777, false});
    CO_ASSERT_OK(root);
    auto blocked = co_await meta.mkdirs({ub, "share/tree/blocked", p700, false});
    CO_ASSERT_OK(blocked);
    auto empty = co_await meta.mkdirs({ub, "share/tree/empty", p700, false});
    CO_ASSERT_OK(empty);
    CO_ASSERT_OK(co_await meta.create({ub, "share/tree/blocked/file", {}, O_RDONLY, p644}));
    CO_ASSERT_OK(co_await meta.remove({ua, "share/tree", AtFlags(), true}));
    CO_ASSERT_OK(co_await transfer(gc, Type::EntryDir));
    auto roots = co_await entries(gc, Type::ExecDir);
    CO_ASSERT_EQ(roots->size(), 1);
    config.mock_meta().gc().set_enable(true);
    CO_ASSERT_OK(co_await runDirectory(gc, roots->front()));
    CO_ASSERT_ERROR(co_await meta.stat({SUPER_USER, root->stat.id, AtFlags()}), MetaCode::kNotFound);
    // The empty subdirectory is reclaimed by the same walk.
    CO_ASSERT_ERROR(co_await meta.stat({SUPER_USER, empty->stat.id, AtFlags()}), MetaCode::kNotFound);
    auto kept = co_await meta.stat({SUPER_USER, blocked->stat.id, AtFlags()});
    CO_ASSERT_OK(kept);
    CO_ASSERT_EQ(kept->stat.nlink, 1);
    CO_ASSERT_NE(kept->stat.asDirectory().parent, root->stat.id);
    CO_ASSERT_OK(co_await meta.stat({SUPER_USER, PathAt(blocked->stat.id, "file"), AtFlags()}));
  }());
}

TEST_F(TestGcQueues, ExpiredSnapshotStopsSerialTreeAtQuota) {
  folly::coro::blockingWait(expiredSnapshotStopsAtQuota(1));
}

TEST_F(TestGcQueues, ExpiredSnapshotStopsReplannedTreeAtQuota) {
  folly::coro::blockingWait(expiredSnapshotStopsAtQuota(2));
}

TEST_F(TestGcQueues, DeprecatedRecursivePermissionSwitchIsIgnored) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    // An old config that disabled the check still loads; the key is ignored.
    CO_ASSERT_OK(config.mock_meta().gc().update(toml::parse("recursive_perm_check = false"), false));
    configure(config);
    config.mock_meta().set_recursive_remove_perm_check(0);
    auto engine = std::make_shared<GcInterleaveEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &meta = cluster.meta().getOperator();
    auto &gc = manual(cluster.meta().getGcManager());
    auto ua = flat::UserInfo(flat::Uid(1), flat::Gid(1));
    auto ub = flat::UserInfo(flat::Uid(2), flat::Gid(2));
    CO_ASSERT_OK(co_await meta.mkdirs({SUPER_USER, "share", p777, false}));
    auto root = co_await meta.mkdirs({ua, "share/tree", p777, false});
    CO_ASSERT_OK(root);
    auto blocked = co_await meta.mkdirs({ub, "share/tree/blocked", p700, false});
    CO_ASSERT_OK(blocked);
    auto first = co_await meta.create({ub, "share/tree/blocked/first", {}, O_RDONLY, p644});
    CO_ASSERT_OK(first);
    CO_ASSERT_OK(co_await meta.mkdirs({SUPER_USER, "share/tree/blocked/second", p777, false}));
    auto remaining = co_await meta.create({SUPER_USER, "share/tree/blocked/second/file", {}, O_RDONLY, p644});
    CO_ASSERT_OK(remaining);
    CO_ASSERT_OK(co_await meta.remove({ua, "share/tree", AtFlags(), true}));
    CO_ASSERT_OK(co_await transfer(gc, Type::EntryDir));
    auto roots = co_await entries(gc, Type::ExecDir);
    CO_ASSERT_OK(roots);
    CO_ASSERT_EQ(roots->size(), 1);

    // The deprecated switch does not skip the check: "blocked" is not removable by the
    // deleting user, so it moves to the orphan directory with all of its contents.
    config.mock_meta().gc().set_enable(true);
    CO_ASSERT_OK(co_await runDirectory(gc, roots->front()));
    CO_ASSERT_ERROR(co_await meta.stat({SUPER_USER, root->stat.id, AtFlags()}), MetaCode::kNotFound);
    auto keptFirst = co_await meta.stat({SUPER_USER, PathAt(blocked->stat.id, "first"), AtFlags()});
    CO_ASSERT_OK(keptFirst);
    CO_ASSERT_EQ(keptFirst->stat.id, first->stat.id);
    auto kept = co_await meta.stat({SUPER_USER, blocked->stat.id, AtFlags()});
    CO_ASSERT_OK(kept);
    CO_ASSERT_EQ(kept->stat.nlink, 1);
    CO_ASSERT_NE(kept->stat.asDirectory().parent, root->stat.id);
    auto file = co_await meta.stat({SUPER_USER, PathAt(blocked->stat.id, "second/file"), AtFlags()});
    CO_ASSERT_OK(file);
    CO_ASSERT_EQ(file->stat.id, remaining->stat.id);
    auto files = co_await countFiles(gc, Type::ExecFile);
    CO_ASSERT_OK(files);
    CO_ASSERT_EQ(*files, 0);
    roots = co_await entries(gc, Type::ExecDir);
    CO_ASSERT_OK(roots);
    CO_ASSERT_TRUE(roots->empty());
  }());
}

TEST_F(TestGcQueues, LegalDeepTreeAndCycleDetection) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    configure(config);
    auto engine = std::make_shared<tests::UntrackedTestMemKVEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &meta = cluster.meta().getOperator();
    auto &gc = manual(cluster.meta().getGcManager());
    auto root = co_await meta.mkdirs({SUPER_USER, "deep", p755, false});
    CO_ASSERT_OK(root);
    std::string path;
    for (long i = 0; i < config.mock_meta().max_directory_depth() + 1; ++i) path += "d/";
    path += "leaf";
    auto leaf = co_await meta.mkdirs({SUPER_USER, PathAt(root->stat.id, path), p755, true});
    CO_ASSERT_OK(leaf);
    CO_ASSERT_OK(co_await meta.create({SUPER_USER, PathAt(leaf->stat.id, "file"), {}, O_RDONLY, p644}));
    CO_ASSERT_OK(co_await meta.remove({SUPER_USER, "deep", AtFlags(), true}));
    CO_ASSERT_OK(co_await transfer(gc, Type::EntryDir));
    auto roots = co_await entries(gc, Type::ExecDir);
    CO_ASSERT_EQ(roots->size(), 1);
    config.mock_meta().gc().set_enable(true);
    // Deeper than max_directory_depth: the walk keeps an explicit stack, so depth is not limited.
    CO_ASSERT_OK(co_await runDirectory(gc, roots->front()));
    CO_ASSERT_ERROR(co_await meta.stat({SUPER_USER, root->stat.id, AtFlags()}), MetaCode::kNotFound);
    CO_ASSERT_ERROR(co_await meta.stat({SUPER_USER, leaf->stat.id, AtFlags()}), MetaCode::kNotFound);

    // A real metadata cycle must still stop without deleting the corrupt subtree.
    auto cycle = co_await meta.mkdirs({SUPER_USER, "cycle", p755, false});
    CO_ASSERT_OK(cycle);
    auto child = co_await meta.mkdirs({SUPER_USER, "cycle/child", p755, false});
    CO_ASSERT_OK(child);
    CO_ASSERT_OK(co_await meta.remove({SUPER_USER, "cycle", AtFlags(), true}));
    CO_ASSERT_OK(co_await transfer(gc, Type::EntryDir));
    auto txn = engine->createReadWriteTransaction();
    auto inode = co_await Inode::load(*txn, cycle->stat.id);
    CO_ASSERT_OK(inode);
    (**inode).asDirectory().parent = child->stat.id;
    (**inode).asDirectory().name = "loop";
    CO_ASSERT_OK(co_await (**inode).store(*txn));
    CO_ASSERT_OK(co_await DirEntry::newDirectory(child->stat.id, "loop", cycle->stat.id, (**inode).acl).store(*txn));
    CO_ASSERT_OK(co_await txn->commit());
    roots = co_await entries(gc, Type::ExecDir);
    CO_ASSERT_EQ(roots->size(), 1);
    // The child's dentry points back at the unlinked root: refuse instead of looping, and keep the
    // corrupt subtree for inspection.
    CO_ASSERT_FALSE(co_await runDirectory(gc, roots->front()));
    CO_ASSERT_OK(co_await meta.stat({SUPER_USER, child->stat.id, AtFlags()}));
  }());
}

TEST_F(TestGcQueues, ShutdownSignalsRunningStorageWork) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    configure(config);
    storage::client::StorageClient::Config storageConfig;
    auto engine = std::make_shared<tests::UntrackedTestMemKVEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &meta = cluster.meta().getOperator();
    auto &manager = cluster.meta().getGcManager();
    auto &gc = manual(manager);
    auto observed = std::make_shared<StoppingGcStorage>(ClientId::random(), storageConfig, *cluster.mgmtdClient());
    observeStorage(manager, observed);
    auto file = co_await meta.create({SUPER_USER, "file", {}, O_RDONLY, p644});
    CO_ASSERT_OK(file);
    CO_ASSERT_OK(co_await meta.remove({SUPER_USER, "file", AtFlags(), false}));
    CO_ASSERT_OK(co_await transfer(gc, Type::EntryFile));
    config.mock_meta().gc().set_enable(true);
    CO_ASSERT_OK(co_await scanReady(gc, Type::ExecFile));
    co_await observed->entered;
    auto stopped = std::async(std::launch::async, [&] { manager.stopAndJoin(); });
    while (stopped.wait_for(std::chrono::seconds(0)) != std::future_status::ready) co_await folly::coro::sleep(10_ms);
    stopped.get();
    CO_ASSERT_TRUE(observed->sawContext.load());
    CO_ASSERT_TRUE(observed->sawStop.load());
    // The interrupted task stays in its execution queue: a restart resumes it immediately instead of
    // waiting for the retry delay.
    auto pending = co_await entries(gc, Type::ExecFile);
    CO_ASSERT_OK(pending);
    CO_ASSERT_EQ(pending->size(), 1);
    CO_ASSERT_EQ(fileIds(pending->front()), std::vector<InodeId>{file->stat.id});
    auto retries = co_await entries(gc, Type::Retry);
    CO_ASSERT_OK(retries);
    CO_ASSERT_TRUE(retries->empty());
  }());
}

TEST_F(TestGcQueues, FileAdmissionCountsFilesNotTasks) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    configure(config);
    auto engine = std::make_shared<tests::UntrackedTestMemKVEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &meta = cluster.meta().getOperator();
    auto &gc = manual(cluster.meta().getGcManager());
    for (const auto &name : {"a", "b", "c"}) {
      CO_ASSERT_OK(co_await meta.create({SUPER_USER, name, {}, O_RDONLY, p644}));
      CO_ASSERT_OK(co_await meta.remove({SUPER_USER, name, AtFlags(), false}));
    }
    collectFileCounts();
    CO_ASSERT_OK(co_await transfer(gc, Type::EntryFile));
    auto counts = collectFileCounts();
    CO_ASSERT_EQ(counts.enqueued, 3);
    CO_ASSERT_EQ(counts.completed, 0);
    CO_ASSERT_OK(co_await transfer(gc, Type::EntryFile));
    counts = collectFileCounts();
    CO_ASSERT_EQ(counts.enqueued, 0);
  }());
}

TEST_F(TestGcQueues, StorageFailureRetriesOnlyFailedFiles) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    configure(config);
    storage::client::StorageClient::Config storageConfig;
    auto engine = std::make_shared<tests::UntrackedTestMemKVEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &meta = cluster.meta().getOperator();
    auto &manager = cluster.meta().getGcManager();
    auto &gc = manual(manager);
    auto storage = std::make_shared<FailingGcStorage>(ClientId::random(), storageConfig, *cluster.mgmtdClient());
    observeStorage(manager, storage);
    CO_ASSERT_OK(co_await meta.mkdirs({SUPER_USER, "dir", p755, false}));
    auto failed = co_await meta.create({SUPER_USER, "dir/failed", {}, O_RDONLY, p644});
    CO_ASSERT_OK(failed);
    CO_ASSERT_OK(co_await meta.create({SUPER_USER, "dir/success", {}, O_RDONLY, p644}));
    storage->failFile = failed->stat.id;
    CO_ASSERT_OK(co_await meta.remove({SUPER_USER, "dir", AtFlags(), true}));
    CO_ASSERT_OK(co_await transfer(gc, Type::EntryDir));
    auto directories = co_await entries(gc, Type::ExecDir);
    CO_ASSERT_OK(directories);
    CO_ASSERT_EQ(directories->size(), 1);
    collectFileCounts();
    config.mock_meta().gc().set_enable(true);
    CO_ASSERT_OK(co_await runDirectory(gc, directories->front()));
    auto admitted = collectFileCounts();
    CO_ASSERT_EQ(admitted.enqueued, 2);
    CO_ASSERT_EQ(admitted.completed, 0);
    auto executing = co_await entries(gc, Type::ExecFile);
    CO_ASSERT_OK(executing);
    CO_ASSERT_EQ(executing->size(), 1);
    CO_ASSERT_EQ(fileIds(executing->front()).size(), 2);
    CO_ASSERT_ERROR(co_await executeTask(gc, queueOf(gc, executing->front()), executing->front()),
                    StorageClientCode::kResourceBusy);
    auto partial = collectFileCounts();
    CO_ASSERT_EQ(partial.enqueued, 0);
    CO_ASSERT_EQ(partial.completed, 1);
    auto retries = co_await entries(gc, Type::Retry);
    CO_ASSERT_OK(retries);
    CO_ASSERT_EQ(retries->size(), 1);
    CO_ASSERT_EQ(fileIds(retries->front()), std::vector<InodeId>{failed->stat.id});
    executing = co_await entries(gc, Type::ExecFile);
    CO_ASSERT_OK(executing);
    CO_ASSERT_TRUE(executing->empty());
    storage->failFile.reset();
    auto retryTransferStart = UtcTime::now();
    CO_ASSERT_OK(co_await transfer(gc, Type::Retry));
    auto retried = collectFileCounts();
    CO_ASSERT_EQ(retried.enqueued, 0);
    CO_ASSERT_EQ(retried.completed, 0);
    executing = co_await entries(gc, Type::ExecFile);
    CO_ASSERT_OK(executing);
    CO_ASSERT_EQ(executing->size(), 1);
    CO_ASSERT_TRUE(GcQueues::timeOf(executing->front()).has_value());
    CO_ASSERT_GE(*GcQueues::timeOf(executing->front()), retryTransferStart);
    CO_ASSERT_OK(co_await executeTask(gc, queueOf(gc, executing->front()), executing->front()));
    auto completed = collectFileCounts();
    CO_ASSERT_EQ(completed.enqueued, 0);
    CO_ASSERT_EQ(completed.completed, 1);
    retries = co_await entries(gc, Type::Retry);
    CO_ASSERT_OK(retries);
    CO_ASSERT_TRUE(retries->empty());
    executing = co_await entries(gc, Type::ExecFile);
    CO_ASSERT_OK(executing);
    CO_ASSERT_TRUE(executing->empty());
  }());
}

TEST_F(TestGcQueues, FailedFinalizationKeepsOwnershipAndDoesNotRepeatStorage) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    configure(config);
    storage::client::StorageClient::Config storageConfig;
    auto engine = std::make_shared<GcFinalizationEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &meta = cluster.meta().getOperator();
    auto &manager = cluster.meta().getGcManager();
    auto &gc = manual(manager);
    auto storage = std::make_shared<FailingGcStorage>(ClientId::random(), storageConfig, *cluster.mgmtdClient());
    observeStorage(manager, storage);
    CO_ASSERT_OK(co_await meta.mkdirs({SUPER_USER, "dir", p755, false}));
    auto failed = co_await meta.create({SUPER_USER, "dir/failed", {}, O_RDONLY, p644});
    CO_ASSERT_OK(failed);
    auto success = co_await meta.create({SUPER_USER, "dir/success", {}, O_RDONLY, p644});
    CO_ASSERT_OK(success);
    storage->failFile = failed->stat.id;
    CO_ASSERT_OK(co_await meta.remove({SUPER_USER, "dir", AtFlags(), true}));
    CO_ASSERT_OK(co_await transfer(gc, Type::EntryDir));
    config.mock_meta().gc().set_enable(true);
    CO_ASSERT_OK(co_await drainDirectories(gc));
    auto tasks = co_await entries(gc, Type::ExecFile);
    CO_ASSERT_OK(tasks);
    CO_ASSERT_EQ(tasks->size(), 1);
    auto task = tasks->front();
    auto queue = queueOf(gc, task);
    engine->sourceKey = task.taskKey;
    engine->failing = true;
    CO_ASSERT_OK(co_await scanQueue(gc, queue));
    co_await engine->entered;
    CO_ASSERT_TRUE(queue->inflight.lock()->contains(task.sortKey));
    auto pending = co_await engine->createReadonlyTransaction()->get(task.taskKey);
    CO_ASSERT_OK(pending);
    CO_ASSERT_TRUE(pending->has_value());
    auto before = storage->calls.copy();
    CO_ASSERT_GT(before.at(failed->stat.id), 0);
    CO_ASSERT_GT(before.at(success->stat.id), 0);

    engine->failing = false;
    for (size_t i = 0; i < 2000 && queue->inflight.lock()->contains(task.sortKey); ++i) {
      co_await folly::coro::sleep(1_ms);
    }
    CO_ASSERT_TRUE(queue->inflight.lock()->empty());
    CO_ASSERT_GE(engine->attempts.load(), 2);
    CO_ASSERT_TRUE(engine->retired.load());
    CO_ASSERT_EQ(engine->readsAfterRetirement.load(), 0);
    CO_ASSERT_EQ(storage->calls.copy(), before);
    tasks = co_await entries(gc, Type::ExecFile);
    CO_ASSERT_OK(tasks);
    CO_ASSERT_TRUE(tasks->empty());
    auto retries = co_await entries(gc, Type::Retry);
    CO_ASSERT_OK(retries);
    CO_ASSERT_EQ(retries->size(), 1);
    CO_ASSERT_EQ(fileIds(retries->front()), std::vector<InodeId>{failed->stat.id});
  }());
}

TEST_F(TestGcQueues, ShutdownWaitsForCurrentFinalization) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    configure(config);
    auto engine = std::make_shared<GcFinalizationEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &meta = cluster.meta().getOperator();
    auto &manager = cluster.meta().getGcManager();
    auto &gc = manual(manager);
    CO_ASSERT_OK(co_await meta.create({SUPER_USER, "file", {}, O_RDONLY, p644}));
    CO_ASSERT_OK(co_await meta.remove({SUPER_USER, "file", AtFlags(), false}));
    CO_ASSERT_OK(co_await transfer(gc, Type::EntryFile));
    auto tasks = co_await entries(gc, Type::ExecFile);
    CO_ASSERT_OK(tasks);
    CO_ASSERT_EQ(tasks->size(), 1);
    auto task = tasks->front();
    engine->sourceKey = task.taskKey;
    engine->stall = true;
    config.mock_meta().gc().set_enable(true);
    CO_ASSERT_OK(co_await scanQueue(gc, queueOf(gc, task)));
    co_await engine->entered;
    auto stopped = std::async(std::launch::async, [&] { manager.stopAndJoin(); });
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (!stopping(manager) && std::chrono::steady_clock::now() < deadline) {
      co_await folly::coro::sleep(1_ms);
    }
    const bool sawStop = stopping(manager);
    const bool waiting = stopped.wait_for(std::chrono::seconds(0)) != std::future_status::ready;
    // The outstanding operation returns normally; shutdown then observes stop_ and leaves the
    // durable task for restart. Release it before assertions so a failure can still clean up.
    engine->release.post();
    stopped.get();
    CO_ASSERT_TRUE(sawStop);
    CO_ASSERT_TRUE(waiting);
    auto pending = co_await engine->createReadonlyTransaction()->get(task.taskKey);
    CO_ASSERT_OK(pending);
    CO_ASSERT_TRUE(pending->has_value());
    auto retries = co_await entries(gc, Type::Retry);
    CO_ASSERT_OK(retries);
    CO_ASSERT_TRUE(retries->empty());
  }());
}

TEST_F(TestGcQueues, DisabledWorkerHandsOffWithoutRemovingChunks) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    configure(config);
    storage::client::StorageClient::Config storageConfig;
    auto engine = std::make_shared<tests::UntrackedTestMemKVEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &meta = cluster.meta().getOperator();
    auto &manager = cluster.meta().getGcManager();
    auto &gc = manual(manager);
    auto storage = std::make_shared<FailingGcStorage>(ClientId::random(), storageConfig, *cluster.mgmtdClient());
    observeStorage(manager, storage);
    auto file = co_await meta.create({SUPER_USER, "file", {}, O_RDONLY, p644});
    CO_ASSERT_OK(file);
    CO_ASSERT_OK(co_await meta.remove({SUPER_USER, "file", AtFlags(), false}));
    CO_ASSERT_OK(co_await transfer(gc, Type::EntryFile));
    auto tasks = co_await entries(gc, Type::ExecFile);
    CO_ASSERT_OK(tasks);
    CO_ASSERT_EQ(tasks->size(), 1);
    auto task = tasks->front();
    auto queue = queueOf(gc, task);
    queue->inflight.lock()->insert(task.sortKey);
    auto handoffStart = UtcTime::now();
    CO_ASSERT_OK(co_await executeTask(gc, queue, task));
    CO_ASSERT_TRUE(queue->inflight.lock()->empty());
    CO_ASSERT_TRUE(storage->calls.copy().empty());
    tasks = co_await entries(gc, Type::ExecFile);
    CO_ASSERT_OK(tasks);
    CO_ASSERT_EQ(tasks->size(), 1);
    CO_ASSERT_NE(tasks->front().taskKey, task.taskKey);
    CO_ASSERT_EQ(tasks->front().queueId, task.queueId);
    CO_ASSERT_TRUE(GcQueues::timeOf(tasks->front()).has_value());
    CO_ASSERT_GE(*GcQueues::timeOf(tasks->front()), handoffStart);
    CO_ASSERT_EQ(fileIds(tasks->front()), std::vector<InodeId>{file->stat.id});
    auto retries = co_await entries(gc, Type::Retry);
    CO_ASSERT_OK(retries);
    CO_ASSERT_TRUE(retries->empty());
  }());
}

TEST_F(TestGcQueues, DisableDuringDirectoryWalkRequeuesRoot) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    configure(config);
    auto engine = std::make_shared<GcInterleaveEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &meta = cluster.meta().getOperator();
    auto &gc = manual(cluster.meta().getGcManager());
    auto root = co_await meta.mkdirs({SUPER_USER, "tree", p755, false});
    CO_ASSERT_OK(root);
    CO_ASSERT_OK(co_await meta.mkdirs({SUPER_USER, "tree/sub", p755, false}));
    auto file = co_await meta.create({SUPER_USER, "tree/sub/file", {}, O_RDONLY, p644});
    CO_ASSERT_OK(file);
    CO_ASSERT_OK(co_await meta.remove({SUPER_USER, "tree", AtFlags(), true}));
    CO_ASSERT_OK(co_await transfer(gc, Type::EntryDir));
    auto tasks = co_await entries(gc, Type::ExecDir);
    CO_ASSERT_OK(tasks);
    CO_ASSERT_EQ(tasks->size(), 1);
    auto task = tasks->front();
    engine->setHook(GcInterleaveEngine::Point::AfterRead, Inode::packKey(root->stat.id), [&]() -> CoTryTask<void> {
      config.mock_meta().gc().set_enable(false);
      co_return Void{};
    });
    config.mock_meta().gc().set_enable(true);
    CO_ASSERT_OK(co_await runDirectory(gc, task));
    tasks = co_await entries(gc, Type::ExecDir);
    CO_ASSERT_OK(tasks);
    CO_ASSERT_EQ(tasks->size(), 1);
    CO_ASSERT_NE(tasks->front().taskKey, task.taskKey);
    CO_ASSERT_EQ(tasks->front().as<GcDirectory>().directories.front().dir, root->stat.id);
    CO_ASSERT_OK(co_await meta.stat({SUPER_USER, file->stat.id, AtFlags()}));
    config.mock_meta().gc().set_enable(true);
    CO_ASSERT_OK(co_await drainDirectories(gc));
    CO_ASSERT_ERROR(co_await meta.stat({SUPER_USER, file->stat.id, AtFlags()}), MetaCode::kNotFound);
  }());
}

TEST_F(TestGcQueues, DisableDuringFileBatchRetriesOnlyUnstartedFiles) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    configure(config);
    config.mock_meta().gc().set_gc_batch_job_size(1);
    storage::client::StorageClient::Config storageConfig;
    auto engine = std::make_shared<tests::UntrackedTestMemKVEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &meta = cluster.meta().getOperator();
    auto &manager = cluster.meta().getGcManager();
    auto &gc = manual(manager);
    auto storage = std::make_shared<FailingGcStorage>(ClientId::random(), storageConfig, *cluster.mgmtdClient());
    observeStorage(manager, storage);
    CO_ASSERT_OK(co_await meta.mkdirs({SUPER_USER, "dir", p755, false}));
    for (auto path : {"dir/a", "dir/b", "dir/c"}) {
      CO_ASSERT_OK(co_await meta.create({SUPER_USER, path, {}, O_RDONLY, p644}));
    }
    CO_ASSERT_OK(co_await meta.remove({SUPER_USER, "dir", AtFlags(), true}));
    CO_ASSERT_OK(co_await transfer(gc, Type::EntryDir));
    config.mock_meta().gc().set_enable(true);
    CO_ASSERT_OK(co_await drainDirectories(gc));
    auto tasks = co_await entries(gc, Type::ExecFile);
    CO_ASSERT_OK(tasks);
    CO_ASSERT_EQ(tasks->size(), 1);
    auto task = tasks->front();
    auto ids = fileIds(task);
    CO_ASSERT_EQ(ids.size(), 3);
    *storage->afterRemove.wlock() = [&] { config.mock_meta().gc().set_enable(false); };
    CO_ASSERT_ERROR(co_await executeTask(gc, queueOf(gc, task), task), StatusCode::kInterrupted);
    auto calls = storage->calls.copy();
    CO_ASSERT_EQ(calls.size(), 1);
    CO_ASSERT_GT(calls.at(ids.front()), 0);
    tasks = co_await entries(gc, Type::ExecFile);
    CO_ASSERT_OK(tasks);
    CO_ASSERT_TRUE(tasks->empty());
    auto retries = co_await entries(gc, Type::Retry);
    CO_ASSERT_OK(retries);
    CO_ASSERT_EQ(retries->size(), 1);
    CO_ASSERT_EQ(fileIds(retries->front()), (std::vector<InodeId>{ids[1], ids[2]}));
  }());
}

// Complete a queued task after the scan's range read, before the scanner consumes its result.
class GcSnapshotCompletionEngine : public kv::MemKVEngine {
 public:
  using Hook = folly::Function<CoTryTask<void>()>;
  Hook afterRead;
  std::string watchedPrefix;
  int32_t pageSize = 0;
  bool emptyNonterminalPage = false;
  std::atomic<bool> readInclusiveBound{false};
  std::atomic<size_t> rangeReads{0};
  std::atomic<size_t> rowsRead{0};
  std::unique_ptr<kv::IReadWriteTransaction> createReadWriteTransaction() override {
    return std::make_unique<tests::UntrackedTestTransaction<Transaction>>(*this);
  }

 private:
  class Transaction : public kv::MemTransaction {
   public:
    explicit Transaction(GcSnapshotCompletionEngine &engine)
        : MemTransaction(engine.getKV()),
          engine_(engine) {}
    CoTryTask<GetRangeResult> snapshotGetRange(const KeySelector &begin,
                                               const KeySelector &end,
                                               int32_t limit) override {
      if (begin.key == engine_.watchedPrefix && begin.inclusive) engine_.readInclusiveBound = true;
      if (begin.key.starts_with(engine_.watchedPrefix) && engine_.emptyNonterminalPage) {
        co_return GetRangeResult({}, true);
      }
      if (begin.key.starts_with(engine_.watchedPrefix) && engine_.pageSize) {
        limit = std::min(limit, engine_.pageSize);
      }
      auto result = co_await MemTransaction::snapshotGetRange(begin, end, limit);
      CO_RETURN_ON_ERROR(result);
      if (begin.key.starts_with(engine_.watchedPrefix)) {
        ++engine_.rangeReads;
        engine_.rowsRead += result->kvs.size();
        if (auto hook = std::move(engine_.afterRead)) CO_RETURN_ON_ERROR(co_await hook());
      }
      co_return result;
    }

   private:
    GcSnapshotCompletionEngine &engine_;
  };
};

TEST_F(TestGcQueues, FinishedDuringSnapshotScan) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    configure(config);
    auto engine = std::make_shared<GcSnapshotCompletionEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &meta = cluster.meta().getOperator();
    auto &gc = manual(cluster.meta().getGcManager());
    // Keep a mistakenly redispatched worker from completing and hiding the dedup failure.
    stopFileWorkers(cluster.meta().getGcManager());
    auto file = co_await meta.create({SUPER_USER, "race", {}, O_RDONLY, p644});
    CO_ASSERT_OK(file);
    CO_ASSERT_OK(co_await meta.remove({SUPER_USER, "race", AtFlags(), false}));
    CO_ASSERT_OK(co_await transfer(gc, Type::EntryFile));
    auto tasks = co_await entries(gc, Type::ExecFile);
    CO_ASSERT_EQ(tasks->size(), 1);
    auto task = tasks->front();
    auto queue = queueOf(gc, task);
    // The task is already with a worker; its completion lands between the range read and dispatch.
    queue->inflight.lock()->insert(task.sortKey);
    CO_ASSERT_EQ(task.as<GcFileBatch>().priority, GcFilePriority::kSmall);
    engine->watchedPrefix = task.taskKey.substr(0, task.taskKey.size() - task.sortKey.size() + 1);
    config.mock_meta().gc().set_enable(true);
    bool completed = false;
    engine->afterRead = [&]() -> CoTryTask<void> {
      CO_RETURN_ON_ERROR(co_await executeTask(gc, queue, task));
      completed = true;
      co_return Void{};
    };
    CO_ASSERT_OK(co_await scanQueue(gc, queue));
    CO_ASSERT_TRUE(completed);
    CO_ASSERT_ERROR(co_await meta.stat({SUPER_USER, file->stat.id, AtFlags()}), MetaCode::kNotFound);
    // The stale snapshot must not dispatch the completed task again.
    CO_ASSERT_TRUE(queue->inflight.lock()->empty());
    // A fresh snapshot no longer sees the entry; no completed-key state needs to survive.
    queue->nextScan = RelativeTime::zero();
    CO_ASSERT_OK(co_await scanQueue(gc, queue));
    CO_ASSERT_TRUE(queue->inflight.lock()->empty());
  }());
}

TEST_F(TestGcQueues, RefillsTasksAcrossPrioritiesAtLowWater) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    configure(config);
    config.mock_meta().gc().set_scan_batch(8);
    config.mock_meta().gc().set_gc_file_concurrent(1);
    auto engine = std::make_shared<GcSnapshotCompletionEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &manager = cluster.meta().getGcManager();
    auto &gc = manual(manager);
    stopFileWorkers(manager);
    auto queue = firstQueue(gc, Type::ExecFile);
    for (size_t i = 0; i < 8; ++i) {
      CO_ASSERT_OK(co_await enqueue(gc, queue, fileBatch(192, i == 0 ? 64 : 1)));
    }
    auto original = co_await entries(gc, Type::ExecFile);
    CO_ASSERT_OK(original);
    CO_ASSERT_EQ(original->size(), 8);
    CO_ASSERT_EQ(fileIds(original->front()).size(), 64);
    engine->watchedPrefix = GcQueues::queuePrefix(queue->id);
    engine->rangeReads = 0;
    config.mock_meta().gc().set_enable(true);
    CO_ASSERT_OK(co_await scanQueue(gc, queue));
    const auto initialReads = engine->rangeReads.load();
    CO_ASSERT_GT(initialReads, 0);
    // The first task has 64 files but still consumes only one of the eight prefetch slots.
    CO_ASSERT_EQ(queue->inflight.lock()->size(), 8);

    for (uint8_t priority : {32, 96, 240}) {
      CO_ASSERT_OK(co_await enqueue(gc, queue, fileBatch(priority)));
    }
    for (size_t i = 0; i < 3; ++i) CO_ASSERT_OK(co_await completeDispatched(gc, (*original)[i]));
    for (size_t i = 0; i < 10; ++i) CO_ASSERT_OK(co_await scanQueue(gc, queue));
    CO_ASSERT_EQ(engine->rangeReads.load(), initialReads);
    CO_ASSERT_EQ(queue->inflight.lock()->size(), 5);

    CO_ASSERT_OK(co_await completeDispatched(gc, (*original)[3]));
    CO_ASSERT_OK(co_await scanQueue(gc, queue));
    // Refill discovers later arrivals on both sides of the old priority prefix.
    CO_ASSERT_GT(engine->rangeReads.load(), initialReads);
    auto pending = co_await entries(gc, Type::ExecFile);
    CO_ASSERT_OK(pending);
    CO_ASSERT_EQ(pending->size(), 7);
    CO_ASSERT_EQ(queue->inflight.lock()->size(), 7);
    for (const auto &entry : *pending) CO_ASSERT_TRUE(queue->inflight.lock()->contains(entry.sortKey));
    CO_ASSERT_EQ(pending->front().as<GcFileBatch>().priority, 32);
    CO_ASSERT_EQ(pending->back().as<GcFileBatch>().priority, 240);
  }());
}

TEST_F(TestGcQueues, TinyFileWindowsRotateAcrossBackloggedLanes) {
  for (size_t window : {1, 2, 3}) {
    SCOPED_TRACE(window);
    folly::coro::blockingWait([&]() -> CoTask<void> {
      MockCluster::Config config;
      configure(config);
      config.mock_meta().gc().set_scan_batch(window);
      config.mock_meta().gc().set_gc_file_concurrent(1);
      auto cluster = MockCluster::create(std::make_shared<tests::UntrackedTestMemKVEngine>(), config);
      auto &manager = cluster.meta().getGcManager();
      auto &gc = manual(manager);
      stopFileWorkers(manager);
      auto queue = firstQueue(gc, Type::ExecFile);
      const std::vector<uint8_t> priorities{0, 127, 128, 255};
      for (size_t i = 0; i < 16; ++i) {
        for (auto priority : priorities) CO_ASSERT_OK(co_await enqueue(gc, queue, fileBatch(priority)));
      }
      auto tasks = co_await entries(gc, Type::ExecFile);
      CO_ASSERT_OK(tasks);
      config.mock_meta().gc().set_enable(true);
      std::map<uint8_t, size_t> served;
      for (size_t round = 0; round < 8; ++round) {
        CO_ASSERT_OK(co_await scanQueue(gc, queue));
        auto admitted = queue->inflight.copy();
        CO_ASSERT_EQ(admitted.size(), window);
        for (const auto &task : *tasks) {
          if (!admitted.contains(task.sortKey)) continue;
          ++served[task.as<GcFileBatch>().priority];
          CO_ASSERT_OK(co_await completeDispatched(gc, task));
        }
      }
      for (auto priority : priorities) CO_ASSERT_EQ(served[priority], priority == 0 ? 5 * window : window);
    }());
  }
}

TEST_F(TestGcQueues, FileWindowReservesEachLaneAndLendsTheSurplusToXLarge) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    configure(config);
    config.mock_meta().gc().set_scan_batch(16);
    auto engine = std::make_shared<GcSnapshotCompletionEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &manager = cluster.meta().getGcManager();
    auto &gc = manual(manager);
    stopFileWorkers(manager);
    auto queue = firstQueue(gc, Type::ExecFile);
    for (uint8_t priority : {63, 64, 191, 192}) {
      for (size_t i = 0; i < 16; ++i) CO_ASSERT_OK(co_await enqueue(gc, queue, fileBatch(priority)));
    }
    auto tasks = co_await entries(gc, Type::ExecFile);
    CO_ASSERT_OK(tasks);
    CO_ASSERT_EQ(tasks->size(), 64);
    // Fail the second range after reading the first. A retry must start from the heads again.
    const auto &large = tasks->at(16);
    engine->watchedPrefix = large.taskKey.substr(0, large.taskKey.size() - large.sortKey.size() + 1);
    engine->readInclusiveBound = false;
    engine->emptyNonterminalPage = true;
    config.mock_meta().gc().set_enable(true);
    CO_ASSERT_ERROR(co_await scanQueue(gc, queue), MetaCode::kInconsistent);
    // A malformed task exactly equal to the bare priority prefix must reach decode().
    CO_ASSERT_TRUE(engine->readInclusiveBound.load());
    CO_ASSERT_TRUE(queue->inflight.lock()->empty());
    CO_ASSERT_EQ(queue->nextFileLane, 0);
    engine->emptyNonterminalPage = false;
    engine->watchedPrefix = GcQueues::queuePrefix(queue->id);
    engine->rowsRead = 0;
    queue->nextScan = RelativeTime::zero();
    CO_ASSERT_OK(co_await scanQueue(gc, queue));
    CO_ASSERT_EQ(engine->rowsRead.load(), 16);
    CO_ASSERT_EQ(queue->inflight.lock()->size(), 16);
    std::map<uint8_t, size_t> counts;
    for (const auto &task : *tasks) {
      if (queue->inflight.lock()->contains(task.sortKey)) ++counts[task.as<GcFileBatch>().priority];
    }
    CO_ASSERT_EQ(counts, (std::map<uint8_t, size_t>{{63, 10}, {64, 2}, {191, 2}, {192, 2}}));
  }());
}

TEST_F(TestGcQueues, LateSmallTaskGetsFirstRefillOfXLargeBacklog) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    configure(config);
    config.mock_meta().gc().set_scan_batch(8);
    config.mock_meta().gc().set_gc_file_concurrent(1);
    auto cluster = MockCluster::create(std::make_shared<tests::UntrackedTestMemKVEngine>(), config);
    auto &manager = cluster.meta().getGcManager();
    auto &gc = manual(manager);
    stopFileWorkers(manager);
    auto queue = firstQueue(gc, Type::ExecFile);
    for (size_t i = 0; i < 16; ++i) CO_ASSERT_OK(co_await enqueue(gc, queue, fileBatch(32)));
    config.mock_meta().gc().set_enable(true);
    CO_ASSERT_OK(co_await scanQueue(gc, queue));
    CO_ASSERT_EQ(queue->inflight.lock()->size(), 8);
    CO_ASSERT_OK(co_await enqueue(gc, queue, fileBatch(255)));
    auto tasks = co_await entries(gc, Type::ExecFile);
    CO_ASSERT_OK(tasks);
    CO_ASSERT_EQ(tasks->size(), 17);
    const auto &small = tasks->back();
    CO_ASSERT_EQ(small.as<GcFileBatch>().priority, 255);
    for (size_t i = 0; i < 4; ++i) CO_ASSERT_OK(co_await completeDispatched(gc, tasks->at(i)));
    CO_ASSERT_EQ(queue->inflight.lock()->size(), 4);
    CO_ASSERT_OK(co_await scanQueue(gc, queue));
    CO_ASSERT_EQ(queue->inflight.lock()->size(), 8);
    CO_ASSERT_TRUE(queue->inflight.lock()->contains(small.sortKey));
  }());
}

TEST_F(TestGcQueues, EmptyScansBackOffAndResumeWhenWorkArrives) {
  for (auto type : {Type::ExecFile, Type::EntryFile, Type::Retry}) {
    SCOPED_TRACE(GcQueues::typeName(type));
    folly::coro::blockingWait([&]() -> CoTask<void> {
      MockCluster::Config config;
      configure(config);
      auto engine = std::make_shared<GcSnapshotCompletionEngine>();
      auto cluster = MockCluster::create(engine, config);
      auto &manager = cluster.meta().getGcManager();
      auto &gc = manual(manager);
      stopFileWorkers(manager);
      config.mock_meta().gc().set_enable(true);
      auto queue = firstQueue(gc, type);
      engine->watchedPrefix = GcQueues::queuePrefix(queue->id);
      engine->rangeReads = 0;
      CO_ASSERT_OK(co_await scanQueue(gc, queue));
      const auto emptyReads = type == Type::ExecFile ? 4u : 1u;
      CO_ASSERT_EQ(engine->rangeReads.load(), emptyReads);
      for (size_t i = 0; i < 20; ++i) CO_ASSERT_OK(co_await scanQueue(gc, queue));
      CO_ASSERT_EQ(engine->rangeReads.load(), emptyReads);

      auto firstDelay = queue->idleBackoff;
      for (size_t i = 0; i < 10; ++i) {
        queue->nextScan = RelativeTime::zero();
        CO_ASSERT_OK(co_await scanQueue(gc, queue));
      }
      CO_ASSERT_GT(queue->idleBackoff, firstDelay);
      CO_ASSERT_LE(queue->idleBackoff, 5_s);
      auto before = engine->rangeReads.load();
      if (type == Type::ExecFile) {
        CO_ASSERT_OK(co_await enqueue(gc, queue, fileBatch(96)));
      } else {
        // Use a valid unlinked file: corrupt pending records stay in retry for inspection.
        auto files = co_await storeGcFiles(gc, std::nullopt, false, 1);
        CO_ASSERT_OK(files);
        GcPendingFile task;
        task.inode = files->front();
        CO_ASSERT_OK(co_await enqueue(gc, queue, task));
      }
      CO_ASSERT_OK(co_await scanQueue(gc, queue));
      CO_ASSERT_EQ(engine->rangeReads.load(), before);
      queue->nextScan = RelativeTime::zero();
      CO_ASSERT_OK(co_await scanQueue(gc, queue));
      CO_ASSERT_EQ(engine->rangeReads.load(), before + emptyReads);
      CO_ASSERT_EQ(queue->idleBackoff, 0_s);
      if (type == Type::ExecFile) {
        CO_ASSERT_EQ(queue->inflight.lock()->size(), 1);
      } else {
        auto pending = co_await entries(gc, type);
        CO_ASSERT_OK(pending);
        CO_ASSERT_TRUE(pending->empty());
      }
    }());
  }
}

TEST_F(TestGcQueues, ShorterDelayWakesBackedOffEntryQueue) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    configure(config);
    config.mock_meta().gc().set_gc_file_delay(1_h);
    auto engine = std::make_shared<GcSnapshotCompletionEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &meta = cluster.meta().getOperator();
    auto &gc = manual(cluster.meta().getGcManager());
    auto file = co_await meta.create({SUPER_USER, "file", {}, O_RDONLY, p644});
    CO_ASSERT_OK(file);
    CO_ASSERT_OK(co_await meta.remove({SUPER_USER, "file", AtFlags(), false}));
    auto waiting = co_await entries(gc, Type::EntryFile);
    CO_ASSERT_OK(waiting);
    CO_ASSERT_EQ(waiting->size(), 1);
    auto queue = queueOf(gc, waiting->front());
    engine->watchedPrefix = GcQueues::queuePrefix(queue->id);
    config.mock_meta().gc().set_enable(true);
    for (size_t i = 0; i < 10; ++i) {
      queue->nextScan = RelativeTime::zero();
      CO_ASSERT_OK(co_await scanQueue(gc, queue));
    }
    CO_ASSERT_EQ(queue->idleBackoff, 5_s);
    CO_ASSERT_GT(queue->nextScan, RelativeTime::now());
    CO_ASSERT_OK(co_await meta.stat({SUPER_USER, file->stat.id, AtFlags()}));
    auto before = engine->rangeReads.load();
    config.mock_meta().gc().set_gc_file_delay(0_s);
    refreshDelays(gc);
    // Keep the future nextScan intact: shortening the delay must itself wake this queue.
    CO_ASSERT_OK(co_await scanQueue(gc, queue));
    CO_ASSERT_EQ(engine->rangeReads.load(), before + 1);
    CO_ASSERT_EQ(queue->idleBackoff, 0_s);
    waiting = co_await entries(gc, Type::EntryFile);
    CO_ASSERT_OK(waiting);
    CO_ASSERT_TRUE(waiting->empty());
    auto ready = co_await entries(gc, Type::ExecFile);
    CO_ASSERT_OK(ready);
    CO_ASSERT_EQ(ready->size(), 1);
    CO_ASSERT_EQ(fileIds(ready->front()), std::vector<InodeId>{file->stat.id});
    CO_ASSERT_ERROR(co_await meta.stat({SUPER_USER, file->stat.id, AtFlags()}), MetaCode::kNotFound);
  }());
}

TEST_F(TestGcQueues, ShortPagesDoNotHideWorkBehindInflightTasks) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    configure(config);
    config.mock_meta().gc().set_scan_batch(8);
    config.mock_meta().gc().set_gc_file_concurrent(1);
    auto engine = std::make_shared<GcSnapshotCompletionEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &manager = cluster.meta().getGcManager();
    auto &gc = manual(manager);
    stopFileWorkers(manager);
    auto queue = firstQueue(gc, Type::ExecFile);
    for (uint8_t priority : {32, 64, 96, 128, 160, 192, 208, 224, 240}) {
      CO_ASSERT_OK(co_await enqueue(gc, queue, fileBatch(priority)));
    }
    auto pending = co_await entries(gc, Type::ExecFile);
    CO_ASSERT_OK(pending);
    CO_ASSERT_EQ(pending->size(), 9);
    // The first small-file FDB page contains only the two keys already owned by workers.
    for (size_t i : {5, 6}) queue->inflight.lock()->insert((*pending)[i].sortKey);

    // FDB may return a short page with hasMore=true. A logical scan must fill the window
    // even when its reads include already dispatched work and multiple pages in one lane.
    engine->watchedPrefix = GcQueues::queuePrefix(queue->id);
    engine->pageSize = 2;
    engine->rangeReads = 0;
    engine->rowsRead = 0;
    config.mock_meta().gc().set_enable(true);
    CO_ASSERT_OK(co_await scanQueue(gc, queue));
    CO_ASSERT_GT(engine->rangeReads.load(), 4);
    CO_ASSERT_EQ(engine->rowsRead.load(), 8);
    CO_ASSERT_EQ(queue->inflight.lock()->size(), 8);
    for (size_t i = 0; i < 8; ++i) CO_ASSERT_TRUE(queue->inflight.lock()->contains((*pending)[i].sortKey));
    CO_ASSERT_FALSE(queue->inflight.lock()->contains(pending->back().sortKey));
    CO_ASSERT_EQ(queue->idleBackoff, 0_s);
  }());
}

TEST_F(TestGcQueues, EmptyNonterminalPageIsAnError) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    configure(config);
    auto engine = std::make_shared<GcSnapshotCompletionEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &gc = manual(cluster.meta().getGcManager());
    auto queue = firstQueue(gc, Type::Retry);
    CO_ASSERT_OK(co_await enqueue(gc, queue, fileBatch(GcFilePriority::kSmall)));
    engine->watchedPrefix = GcQueues::queuePrefix(queue->id);
    engine->emptyNonterminalPage = true;
    CO_ASSERT_ERROR(co_await scanQueue(gc, queue), MetaCode::kInconsistent);
    engine->emptyNonterminalPage = false;
    auto remaining = co_await entries(gc, Type::Retry);
    CO_ASSERT_OK(remaining);
    CO_ASSERT_EQ(remaining->size(), 1);
  }());
}

TEST_F(TestGcQueues, ListingCursorStaysInsideSelectedTaskRange) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    configure(config);
    auto engine = std::make_shared<tests::UntrackedTestMemKVEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &gc = manual(cluster.meta().getGcManager());
    auto queue = firstQueue(gc, Type::ExecFile);
    for (uint8_t priority : {64, 128, 192}) CO_ASSERT_OK(co_await enqueue(gc, queue, fileBatch(priority)));
    auto tasks = co_await entries(gc, Type::ExecFile);
    CO_ASSERT_OK(tasks);
    CO_ASSERT_EQ(tasks->size(), 3);
    auto txn = engine->createReadonlyTransaction();
    auto page = co_await GcQueues::list(*txn, queue->id, tasks->front().taskKey, "", 1);
    CO_ASSERT_OK(page);
    CO_ASSERT_EQ(page->size(), 1);
    CO_ASSERT_EQ(page->front().taskKey, (*tasks)[1].taskKey);

    auto neighbor = queue->id;
    ++neighbor.shard;
    CO_ASSERT_ERROR(co_await GcQueues::list(*txn, neighbor, tasks->front().taskKey, "", 10), StatusCode::kInvalidArg);
    CO_ASSERT_ERROR(co_await GcQueues::list(*txn, queue->id, GcQueues::paddingKey(queue->id, 0), "", 10),
                    StatusCode::kInvalidArg);
  }());
}

TEST_F(TestGcQueues, LargePrefetchWindowDoesNotEnlargeRetryTransactions) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    configure(config);
    config.mock_meta().gc().set_scan_batch(4096);
    auto engine = std::make_shared<tests::UntrackedTestMemKVEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &gc = manual(cluster.meta().getGcManager());
    auto queue = firstQueue(gc, Type::Retry);
    for (size_t i = 0; i < 130; ++i) {
      auto batch = fileBatch(GcFilePriority::kMedium);
      batch.files.front().layout = chainListLayout();
      CO_ASSERT_OK(co_await enqueue(gc, queue, batch));
    }

    CO_ASSERT_OK(co_await scanQueue(gc, queue));
    auto waiting = co_await entries(gc, Type::Retry);
    CO_ASSERT_OK(waiting);
    CO_ASSERT_EQ(waiting->size(), 2);
    auto ready = co_await entries(gc, Type::ExecFile);
    CO_ASSERT_OK(ready);
    CO_ASSERT_EQ(ready->size(), 128);
    CO_ASSERT_OK(co_await scanQueue(gc, queue));
    waiting = co_await entries(gc, Type::Retry);
    CO_ASSERT_OK(waiting);
    CO_ASSERT_TRUE(waiting->empty());
    ready = co_await entries(gc, Type::ExecFile);
    CO_ASSERT_OK(ready);
    CO_ASSERT_EQ(ready->size(), 130);
  }());
}

TEST_F(TestGcQueues, PendingFilesKeepTheirKeysAcrossTransferCountBoundary) {
  for (size_t transferLimit : {128, 256}) {
    SCOPED_TRACE(transferLimit);
    for (auto type : {Type::EntryFile, Type::Retry}) {
      SCOPED_TRACE(GcQueues::typeName(type));
      folly::coro::blockingWait([&]() -> CoTask<void> {
        MockCluster::Config config;
        configure(config);
        config.mock_meta().gc().set_scan_batch(4096);
        config.mock_meta().gc().set_transfer_batch_size(transferLimit);
        config.mock_meta().gc().set_retry_delay(10_min);
        auto engine = std::make_shared<tests::UntrackedTestMemKVEngine>();
        auto cluster = MockCluster::create(engine, config);
        auto &gc = manual(cluster.meta().getGcManager());
        auto ids = co_await storeGcFiles(gc, std::nullopt, false, transferLimit + 2);
        CO_ASSERT_OK(ids);
        auto queue = firstQueue(gc, type);
        for (auto id : *ids) {
          GcPendingFile pending;
          pending.inode = id;
          CO_ASSERT_OK(co_await enqueue(gc, queue, pending));
        }
        auto original = co_await entries(gc, type);
        CO_ASSERT_OK(original);
        CO_ASSERT_EQ(original->size(), transferLimit + 2);

        CO_ASSERT_OK(co_await scanQueue(gc, queue));
        auto waiting = co_await entries(gc, type);
        CO_ASSERT_OK(waiting);
        CO_ASSERT_EQ(waiting->size(), 2);
        auto readyFiles = co_await countFiles(gc, Type::ExecFile);
        CO_ASSERT_OK(readyFiles);
        CO_ASSERT_EQ(*readyFiles, transferLimit);
        for (size_t i = 0; i < waiting->size(); ++i) {
          const auto &source = (*original)[transferLimit + i];
          const auto &remaining = (*waiting)[i];
          CO_ASSERT_EQ(remaining.queueId, source.queueId);
          CO_ASSERT_EQ(remaining.taskKey, source.taskKey);
          CO_ASSERT_EQ(remaining.as<GcPendingFile>().inode, source.as<GcPendingFile>().inode);
          CO_ASSERT_EQ(GcQueues::timeOf(remaining), GcQueues::timeOf(source));
        }
        CO_ASSERT_OK(co_await scanQueue(gc, queue));
        waiting = co_await entries(gc, type);
        CO_ASSERT_OK(waiting);
        CO_ASSERT_TRUE(waiting->empty());
        auto ready = co_await entries(gc, Type::ExecFile);
        CO_ASSERT_OK(ready);
        std::vector<InodeId> transferred;
        for (const auto &task : *ready) {
          auto members = fileIds(task);
          transferred.insert(transferred.end(), members.begin(), members.end());
        }
        std::sort(transferred.begin(), transferred.end());
        CO_ASSERT_EQ(transferred, *ids);
        auto retries = co_await entries(gc, Type::Retry);
        CO_ASSERT_OK(retries);
        CO_ASSERT_TRUE(retries->empty());
      }());
    }
  }
}

TEST_F(TestGcQueues, PendingFileTransferBudgetsExpandedLayouts) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    configure(config);
    config.mock_meta().gc().set_scan_batch(4096);
    config.mock_meta().gc().set_transfer_batch_size(4096);
    auto engine = std::make_shared<tests::UntrackedTestMemKVEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &gc = manual(cluster.meta().getGcManager());
    auto ids = co_await storeGcFiles(gc, std::nullopt, false, 500);
    CO_ASSERT_OK(ids);
    auto queue = firstQueue(gc, Type::EntryFile);
    for (auto id : *ids) CO_ASSERT_OK(co_await enqueue(gc, queue, GcPendingFile{id}));
    auto original = co_await entries(gc, Type::EntryFile);
    CO_ASSERT_OK(original);
    CO_ASSERT_OK(co_await scanQueue(gc, queue));
    auto waiting = co_await entries(gc, Type::EntryFile);
    CO_ASSERT_OK(waiting);
    CO_ASSERT_GT(waiting->size(), 0);
    CO_ASSERT_LT(waiting->size(), ids->size());
    auto count = co_await countFiles(gc, Type::ExecFile);
    CO_ASSERT_OK(count);
    CO_ASSERT_EQ(*count + waiting->size(), ids->size());
    // Every deferred task retains its original identity and its inode for the next transaction.
    auto txn = engine->createReadonlyTransaction();
    for (size_t i = 0; i < waiting->size(); ++i) {
      CO_ASSERT_EQ((*waiting)[i].taskKey, (*original)[*count + i].taskKey);
      auto inode = co_await Inode::snapshotLoad(*txn, (*waiting)[i].as<GcPendingFile>().inode);
      CO_ASSERT_OK(inode);
      CO_ASSERT_TRUE(inode->has_value());
    }
    auto ready = co_await entries(gc, Type::ExecFile);
    CO_ASSERT_OK(ready);
    size_t bytes = 0;
    for (const auto &entry : *ready) bytes += serde::serialize(entry.as<GcFileBatch>()).size();
    CO_ASSERT_LE(bytes, GcConfig::kMaxTransferBatchBytes);
    CO_ASSERT_OK(co_await scanQueue(gc, queue));
    waiting = co_await entries(gc, Type::EntryFile);
    CO_ASSERT_OK(waiting);
    CO_ASSERT_TRUE(waiting->empty());
    count = co_await countFiles(gc, Type::ExecFile);
    CO_ASSERT_OK(count);
    CO_ASSERT_EQ(*count, ids->size());
  }());
}

TEST_F(TestGcQueues, RetryTransferByteBudgetPreservesUnprocessedKeys) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    configure(config);
    config.mock_meta().gc().set_scan_batch(4096);
    config.mock_meta().gc().set_transfer_batch_size(4096);
    auto engine = std::make_shared<tests::UntrackedTestMemKVEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &gc = manual(cluster.meta().getGcManager());
    auto queue = firstQueue(gc, Type::Retry);
    auto batch = fileBatch(GcFilePriority::kSmall, 16);
    for (auto &file : batch.files) file.layout = chainListLayout();
    for (size_t i = 0; i < 40; ++i) CO_ASSERT_OK(co_await enqueue(gc, queue, batch));
    auto original = co_await entries(gc, Type::Retry);
    CO_ASSERT_OK(original);
    CO_ASSERT_OK(co_await scanQueue(gc, queue));
    auto waiting = co_await entries(gc, Type::Retry);
    CO_ASSERT_OK(waiting);
    CO_ASSERT_GT(waiting->size(), 0);
    CO_ASSERT_LT(waiting->size(), 40);
    size_t transferred = 40 - waiting->size();
    for (size_t i = 0; i < waiting->size(); ++i) {
      CO_ASSERT_EQ((*waiting)[i].taskKey, (*original)[transferred + i].taskKey);
    }
    auto ready = co_await entries(gc, Type::ExecFile);
    CO_ASSERT_OK(ready);
    CO_ASSERT_EQ(ready->size(), transferred);
    size_t bytes = 0;
    for (const auto &entry : *ready) bytes += serde::serialize(entry.as<GcFileBatch>()).size();
    CO_ASSERT_LE(bytes, GcConfig::kMaxTransferBatchBytes);
    for (size_t i = 0; i < 40 && !waiting->empty(); ++i) {
      CO_ASSERT_OK(co_await scanQueue(gc, queue));
      waiting = co_await entries(gc, Type::Retry);
      CO_ASSERT_OK(waiting);
    }
    CO_ASSERT_TRUE(waiting->empty());
    ready = co_await entries(gc, Type::ExecFile);
    CO_ASSERT_OK(ready);
    CO_ASSERT_EQ(ready->size(), 40);
  }());
}

TEST_F(TestGcQueues, DirectoryPagesPreserveOutsideHardlinks) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    configure(config);
    config.mock_meta().gc().set_gc_directory_entry_batch(128);
    config.mock_meta().gc().set_gc_directory_quota(128);
    auto engine = std::make_shared<tests::UntrackedTestMemKVEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &meta = cluster.meta().getOperator();
    auto &gc = manual(cluster.meta().getGcManager());
    auto root = co_await meta.mkdirs({SUPER_USER, "tree", p755, false});
    CO_ASSERT_OK(root);
    // Cross a page boundary with both unlinked files and files retained by an outside hardlink.
    auto ids = co_await storeGcFiles(gc, root->stat.id, true, 130);
    CO_ASSERT_OK(ids);
    CO_ASSERT_OK(co_await meta.remove({SUPER_USER, "tree", AtFlags(), true}));
    CO_ASSERT_OK(co_await transfer(gc, Type::EntryDir));
    auto roots = co_await entries(gc, Type::ExecDir);
    CO_ASSERT_OK(roots);
    CO_ASSERT_EQ(roots->size(), 1);
    addWaitingDirectoryTask(gc);
    config.mock_meta().gc().set_enable(true);
    CO_ASSERT_OK(co_await runDirectory(gc, roots->front()));
    {
      auto txn = engine->createReadonlyTransaction();
      auto remaining = co_await DirEntryList::snapshotLoad(*txn, root->stat.id, "", 128);
      CO_ASSERT_OK(remaining);
      CO_ASSERT_EQ(remaining->entries.size(), 2);
      auto readyFiles = co_await countFiles(gc, Type::ExecFile);
      CO_ASSERT_OK(readyFiles);
      CO_ASSERT_EQ(*readyFiles, 64);
    }
    CO_ASSERT_OK(co_await drainDirectories(gc));

    auto snapshot = engine->createReadonlyTransaction();
    auto removedRoot = co_await Inode::snapshotLoad(*snapshot, root->stat.id);
    CO_ASSERT_OK(removedRoot);
    CO_ASSERT_FALSE(removedRoot->has_value());
    std::vector<InodeId> expected;
    for (size_t i = 0; i < ids->size(); ++i) {
      auto inode = co_await Inode::snapshotLoad(*snapshot, (*ids)[i]);
      CO_ASSERT_OK(inode);
      if (i % 2 == 0) {
        CO_ASSERT_TRUE(inode->has_value());
        CO_ASSERT_EQ((**inode).nlink, 1);
        auto kept = co_await DirEntry::snapshotLoad(*snapshot, InodeId::root(), fmt::format("kept-{:03}", i));
        CO_ASSERT_OK(kept);
        CO_ASSERT_TRUE(kept->has_value());
        CO_ASSERT_EQ((**kept).id, (*ids)[i]);
      } else {
        CO_ASSERT_FALSE(inode->has_value());
        expected.push_back((*ids)[i]);
      }
    }
    auto ready = co_await entries(gc, Type::ExecFile);
    CO_ASSERT_OK(ready);
    std::vector<InodeId> transferred;
    for (const auto &task : *ready) {
      auto members = fileIds(task);
      transferred.insert(transferred.end(), members.begin(), members.end());
    }
    std::sort(transferred.begin(), transferred.end());
    CO_ASSERT_EQ(transferred, expected);
    roots = co_await entries(gc, Type::ExecDir);
    CO_ASSERT_OK(roots);
    CO_ASSERT_TRUE(roots->empty());
  }());
}

TEST_F(TestGcQueues, MemorySessionChecksPauseWithoutFreshSnapshot) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    configureMemory(config);
    auto engine = std::make_shared<GcSnapshotCompletionEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &meta = cluster.meta().getOperator();
    auto &gc = manual(cluster.meta().getGcManager());
    stopSessionScanner(cluster.meta());
    auto file = co_await meta.create({SUPER_USER, "file", {}, O_RDONLY, p644});
    CO_ASSERT_OK(file);
    CO_ASSERT_OK(co_await meta.remove({SUPER_USER, "file", AtFlags(), false}));
    auto waiting = co_await entries(gc, Type::EntryFile);
    CO_ASSERT_OK(waiting);
    CO_ASSERT_EQ(waiting->size(), 1);
    CO_ASSERT_OK(co_await age(gc, Type::EntryFile, waiting->front(), 1_min));
    waiting = co_await entries(gc, Type::EntryFile);
    CO_ASSERT_OK(waiting);
    const auto originalKey = waiting->front().taskKey;
    engine->watchedPrefix = "INOS";
    engine->rangeReads = 0;

    auto counted = countTransactions(cluster.meta().getGcManager());
    // Neither startup nor an expired scan may open write transactions or read per-file sessions.
    for (bool expired : {false, true}) {
      if (expired) publishSessions(cluster.meta(), {}, UtcTime::now(), 3_min);
      CO_ASSERT_OK(co_await transfer(gc, Type::EntryFile));
      CO_ASSERT_EQ(counted->writeTransactions, 0);
      waiting = co_await entries(gc, Type::EntryFile);
      CO_ASSERT_OK(waiting);
      CO_ASSERT_EQ(waiting->size(), 1);
      CO_ASSERT_EQ(waiting->front().taskKey, originalKey);
      CO_ASSERT_OK(co_await meta.stat({SUPER_USER, file->stat.id, AtFlags()}));
      auto retries = co_await entries(gc, Type::Retry);
      CO_ASSERT_OK(retries);
      CO_ASSERT_TRUE(retries->empty());
    }

    publishSessions(cluster.meta(), {});
    CO_ASSERT_OK(co_await transfer(gc, Type::EntryFile));
    CO_ASSERT_ERROR(co_await meta.stat({SUPER_USER, file->stat.id, AtFlags()}), MetaCode::kNotFound);
    auto ready = co_await countFiles(gc, Type::ExecFile);
    CO_ASSERT_OK(ready);
    CO_ASSERT_EQ(*ready, 1);
    CO_ASSERT_EQ(engine->rangeReads.load(), 0);
  }());
}

TEST_F(TestGcQueues, MemoryApprovedFileBatchesRunWithoutFreshSnapshot) {
  for (bool expired : {false, true}) {
    SCOPED_TRACE(expired);
    folly::coro::blockingWait([&]() -> CoTask<void> {
      MockCluster::Config config;
      configureMemory(config);
      auto engine = std::make_shared<tests::UntrackedTestMemKVEngine>();
      auto cluster = MockCluster::create(engine, config);
      auto &meta = cluster.meta().getOperator();
      auto &manager = cluster.meta().getGcManager();
      auto &gc = manual(manager);
      stopSessionScanner(cluster.meta());
      stopFileWorkers(manager);
      auto file = co_await meta.create({SUPER_USER, "file", {}, O_RDONLY, p644});
      CO_ASSERT_OK(file);
      CO_ASSERT_OK(co_await meta.remove({SUPER_USER, "file", AtFlags(), false}));
      CO_ASSERT_OK(co_await ageEntries(gc, Type::EntryFile, 1_min));
      publishSessions(cluster.meta(), {});
      CO_ASSERT_OK(co_await transfer(gc, Type::EntryFile));
      CO_ASSERT_ERROR(co_await meta.stat({SUPER_USER, file->stat.id, AtFlags()}), MetaCode::kNotFound);
      auto tasks = co_await entries(gc, Type::ExecFile);
      CO_ASSERT_OK(tasks);
      CO_ASSERT_EQ(tasks->size(), 1);
      const auto task = tasks->front();
      if (expired) {
        publishSessions(cluster.meta(), {}, UtcTime::now(), 3_min);
      } else {
        stopSessionScanner(cluster.meta());
      }
      config.mock_meta().gc().set_enable(true);
      auto queue = queueOf(gc, task);
      CO_ASSERT_OK(co_await scanQueue(gc, queue));
      CO_ASSERT_TRUE(queue->inflight.lock()->contains(task.sortKey));
      auto running =
          std::async(std::launch::async, [&] { return folly::coro::blockingWait(executeTask(gc, queue, task)); });
      SCOPE_EXIT { config.mock_meta().gc().set_enable(false); };
      CO_ASSERT_EQ(running.wait_for(std::chrono::seconds(2)), std::future_status::ready);
      CO_ASSERT_OK(running.get());
      tasks = co_await entries(gc, Type::ExecFile);
      CO_ASSERT_OK(tasks);
      CO_ASSERT_TRUE(tasks->empty());
      CO_ASSERT_TRUE(queue->inflight.lock()->empty());
    }());
  }
}

TEST_F(TestGcQueues, MemoryBlobSweepRunsWithoutSnapshot) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    configureMemory(config);
    config.mock_meta().set_enable_blob_dir(true);
    config.mock_meta().gc().set_blob_dir_gc_delay(0_s);
    auto engine = std::make_shared<tests::UntrackedTestMemKVEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &meta = cluster.meta().getOperator();
    auto &manager = cluster.meta().getGcManager();
    auto &gc = manual(manager);
    stopSessionScanner(cluster.meta());
    stopFileWorkers(manager);
    auto blob = co_await meta.mkdirs({SUPER_USER, "blob", p755, false, std::nullopt, true});
    CO_ASSERT_OK(blob);
    CO_ASSERT_OK(co_await meta.remove({SUPER_USER, "blob", AtFlags(), true}));
    auto tasks = co_await entries(gc, Type::EntryBlob);
    CO_ASSERT_OK(tasks);
    CO_ASSERT_EQ(tasks->size(), 1);
    const auto task = tasks->front();
    config.mock_meta().gc().set_enable(true);
    auto queue = queueOf(gc, task);
    CO_ASSERT_OK(co_await scanQueue(gc, queue));
    CO_ASSERT_TRUE(queue->inflight.lock()->contains(task.sortKey));
    auto running =
        std::async(std::launch::async, [&] { return folly::coro::blockingWait(executeTask(gc, queue, task)); });
    SCOPE_EXIT { config.mock_meta().gc().set_enable(false); };
    CO_ASSERT_EQ(running.wait_for(std::chrono::seconds(2)), std::future_status::ready);
    // MemKV's storage client cannot sweep blob data: reaching that error proves the sweep was attempted.
    CO_ASSERT_ERROR(running.get(), StatusCode::kInvalidConfig);
    tasks = co_await entries(gc, Type::EntryBlob);
    CO_ASSERT_OK(tasks);
    CO_ASSERT_TRUE(tasks->empty());
    CO_ASSERT_TRUE(queue->inflight.lock()->empty());
    auto retries = co_await entries(gc, Type::Retry);
    CO_ASSERT_OK(retries);
    CO_ASSERT_EQ(retries->size(), 1);
    CO_ASSERT_EQ(retries->front().as<GcBlob>().dir, blob->stat.id);
  }());
}

TEST_F(TestGcQueues, MemoryCloseThenUnlinkWaitsForNewSnapshot) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    configureMemory(config);
    config.mock_meta().gc().set_session_check_grace(0_s);
    auto engine = std::make_shared<GcSnapshotCompletionEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &meta = cluster.meta().getOperator();
    auto &gc = manual(cluster.meta().getGcManager());
    stopSessionScanner(cluster.meta());
    auto session = MetaTestHelper::randomSession();
    auto file = co_await meta.create({SUPER_USER, "file", session, O_RDWR, p644});
    CO_ASSERT_OK(file);
    publishSessions(cluster.meta(), {file->stat.id}, UtcTime::now() - 1_s);
    CO_ASSERT_OK(co_await meta.close({SUPER_USER, file->stat.id, session, true, std::nullopt, std::nullopt}));
    CO_ASSERT_OK(co_await meta.remove({SUPER_USER, "file", AtFlags(), false}));
    engine->watchedPrefix = "INOS";
    engine->rangeReads = 0;
    CO_ASSERT_OK(co_await transfer(gc, Type::EntryFile));
    auto waiting = co_await entries(gc, Type::EntryFile);
    CO_ASSERT_OK(waiting);
    CO_ASSERT_EQ(waiting->size(), 1);
    auto retries = co_await entries(gc, Type::Retry);
    CO_ASSERT_OK(retries);
    CO_ASSERT_TRUE(retries->empty());

    // The old positive result must not send a recently closed file to the 10min retry queue.
    publishSessions(cluster.meta(), {});
    CO_ASSERT_OK(co_await transfer(gc, Type::EntryFile));
    CO_ASSERT_ERROR(co_await meta.stat({SUPER_USER, file->stat.id, AtFlags()}), MetaCode::kNotFound);
    retries = co_await entries(gc, Type::Retry);
    CO_ASSERT_OK(retries);
    CO_ASSERT_TRUE(retries->empty());
    CO_ASSERT_EQ(engine->rangeReads.load(), 0);
  }());
}

TEST_F(TestGcQueues, MemoryBusySessionPreservesRetryDelay) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    configureMemory(config);
    auto engine = std::make_shared<GcSnapshotCompletionEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &meta = cluster.meta().getOperator();
    auto &gc = manual(cluster.meta().getGcManager());
    stopSessionScanner(cluster.meta());
    auto session = MetaTestHelper::randomSession();
    auto file = co_await meta.create({SUPER_USER, "file", session, O_RDWR, p644});
    CO_ASSERT_OK(file);
    CO_ASSERT_OK(co_await meta.remove({SUPER_USER, "file", AtFlags(), false}));
    auto waiting = co_await entries(gc, Type::EntryFile);
    CO_ASSERT_OK(waiting);
    CO_ASSERT_EQ(waiting->size(), 1);
    CO_ASSERT_OK(co_await age(gc, Type::EntryFile, waiting->front(), 1_min));
    publishSessions(cluster.meta(), {file->stat.id});
    engine->watchedPrefix = "INOS";
    engine->rangeReads = 0;
    const auto before = UtcTime::now();
    CO_ASSERT_OK(co_await transfer(gc, Type::EntryFile));
    const auto after = UtcTime::now();
    auto retries = co_await entries(gc, Type::Retry);
    CO_ASSERT_OK(retries);
    CO_ASSERT_EQ(retries->size(), 1);
    CO_ASSERT_EQ(retries->front().kind(), GcTaskKind::PendingFile);
    CO_ASSERT_EQ(fileIds(retries->front()), (std::vector<InodeId>{file->stat.id}));
    auto due = GcQueues::timeOf(retries->front());
    CO_ASSERT_TRUE(due.has_value());
    CO_ASSERT_GE(*due, before + 10_min);
    CO_ASSERT_LE(*due, after + 10_min);
    auto kept = co_await meta.stat({SUPER_USER, file->stat.id, AtFlags()});
    CO_ASSERT_OK(kept);
    CO_ASSERT_EQ(kept->stat.nlink, 0);
    CO_ASSERT_EQ(engine->rangeReads.load(), 0);

    CO_ASSERT_OK(co_await meta.close({SUPER_USER, file->stat.id, session, true, std::nullopt, std::nullopt}));
    publishSessions(cluster.meta(), {});
    CO_ASSERT_OK(co_await transfer(gc, Type::Retry));
    retries = co_await entries(gc, Type::Retry);
    CO_ASSERT_OK(retries);
    CO_ASSERT_EQ(retries->size(), 1);
    CO_ASSERT_OK(co_await age(gc, Type::Retry, retries->front(), 1_s));
    publishSessions(cluster.meta(), {});
    CO_ASSERT_OK(co_await transfer(gc, Type::Retry));
    CO_ASSERT_ERROR(co_await meta.stat({SUPER_USER, file->stat.id, AtFlags()}), MetaCode::kNotFound);
  }());
}

TEST_F(TestGcQueues, MemoryTransferPinsSnapshotForAdmissionAndChecks) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    configureMemory(config);
    auto engine = std::make_shared<GcSnapshotCompletionEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &meta = cluster.meta().getOperator();
    auto &gc = manual(cluster.meta().getGcManager());
    stopSessionScanner(cluster.meta());
    auto file = co_await meta.create({SUPER_USER, "file", {}, O_RDONLY, p644});
    CO_ASSERT_OK(file);
    CO_ASSERT_OK(co_await meta.remove({SUPER_USER, "file", AtFlags(), false}));
    auto waiting = co_await entries(gc, Type::EntryFile);
    CO_ASSERT_OK(waiting);
    CO_ASSERT_EQ(waiting->size(), 1);
    CO_ASSERT_OK(co_await age(gc, Type::EntryFile, waiting->front(), 1_min));
    publishSessions(cluster.meta(), {file->stat.id});
    engine->watchedPrefix = GcQueues::queuePrefix(waiting->front().queueId);
    engine->afterRead = [&]() -> CoTryTask<void> {
      publishSessions(cluster.meta(), {});
      co_return Void{};
    };
    CO_ASSERT_OK(co_await transfer(gc, Type::EntryFile));
    CO_ASSERT_OK(co_await meta.stat({SUPER_USER, file->stat.id, AtFlags()}));
    auto retries = co_await entries(gc, Type::Retry);
    CO_ASSERT_OK(retries);
    CO_ASSERT_EQ(retries->size(), 1);
    CO_ASSERT_EQ(fileIds(retries->front()), (std::vector<InodeId>{file->stat.id}));
  }());
}

TEST_F(TestGcQueues, MemoryDirectoryWaitsForSafetyDelayAndRespectsDistribution) {
  for (bool expired : {false, true}) {
    SCOPED_TRACE(expired);
    folly::coro::blockingWait([&]() -> CoTask<void> {
      MockCluster::Config config;
      configureMemory(config);
      auto engine = std::make_shared<tests::UntrackedTestMemKVEngine>();
      auto cluster = MockCluster::create(engine, config);
      auto &meta = cluster.meta().getOperator();
      auto &gc = manual(cluster.meta().getGcManager());
      stopSessionScanner(cluster.meta());
      if (expired) publishSessions(cluster.meta(), {}, UtcTime::now() - 3_min, 3_min);
      auto root = co_await meta.mkdirs({SUPER_USER, "dir", p755, false});
      CO_ASSERT_OK(root);
      CO_ASSERT_OK(co_await meta.create({SUPER_USER, "dir/file", {}, O_RDONLY, p644}));
      CO_ASSERT_OK(co_await meta.remove({SUPER_USER, "dir", AtFlags(), true}));
      CO_ASSERT_OK(co_await ageEntries(gc, Type::EntryDir, 149_s));
      CO_ASSERT_OK(co_await transfer(gc, Type::EntryDir));
      auto executing = co_await entries(gc, Type::ExecDir);
      CO_ASSERT_OK(executing);
      CO_ASSERT_TRUE(executing->empty());
      auto waiting = co_await entries(gc, Type::EntryDir);
      CO_ASSERT_OK(waiting);
      CO_ASSERT_EQ(waiting->size(), 1);

      // Admission waits for max snapshot age + grace even if this node has no usable scan.
      CO_ASSERT_OK(co_await age(gc, Type::EntryDir, waiting->front(), 151_s));
      const auto remote = flat::NodeId(nodeOf(gc).toUnderType() + 100);
      config.mock_meta().gc().set_distributed_gc(true);
      setWritableNodes(gc, {remote});
      // Only the execution node needs a local snapshot; admission may proceed without one.
      CO_ASSERT_OK(co_await transfer(gc, Type::EntryDir));
      waiting = co_await entries(gc, Type::EntryDir);
      CO_ASSERT_OK(waiting);
      CO_ASSERT_TRUE(waiting->empty());
      executing = co_await entries(gc, Type::ExecDir);
      CO_ASSERT_OK(executing);
      CO_ASSERT_TRUE(executing->empty());
      auto txn = engine->createReadonlyTransaction();
      auto remoteTasks = co_await GcQueues::list(*txn, {remote, Type::ExecDir, 0}, "", "", 10);
      CO_ASSERT_OK(remoteTasks);
      CO_ASSERT_EQ(remoteTasks->size(), 1);
      const auto &directories = remoteTasks->front().as<GcDirectory>().directories;
      CO_ASSERT_EQ(directories.size(), 1);
      CO_ASSERT_EQ(directories.front().dir, root->stat.id);
    }());
  }
}

TEST_F(TestGcQueues, FdbDirectoryAdmissionProtectsMemoryExecutor) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    configureMemory(config);  // Use the production safety window in both modes.
    config.mock_meta().gc().set_session_check_mode("fdb");
    auto engine = std::make_shared<tests::UntrackedTestMemKVEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &meta = cluster.meta().getOperator();
    auto &sourceManager = cluster.meta().getGcManager();
    auto &source = manual(sourceManager);
    auto targetConfig = config.mock_meta().clone();
    targetConfig.gc().set_session_check_mode("memory");
    const auto targetNode = flat::NodeId(nodeOf(source).toUnderType() + 100);
    auto targetManager = receivingManager(sourceManager, targetNode, &targetConfig);
    CO_ASSERT_OK(co_await targetManager->init());
    targetManager->start();
    auto &target = manual(*targetManager);

    // B's newest complete snapshot predates the write-open. A must not dispatch immediately
    // merely because A itself uses transactional checks: B would accept this empty view.
    publishSessions(*targetManager, {});
    CO_ASSERT_OK(co_await meta.mkdirs({SUPER_USER, "dir", p755, false}));
    auto file = co_await meta.create({SUPER_USER, "dir/file", MetaTestHelper::randomSession(), O_RDWR, p644});
    CO_ASSERT_OK(file);
    CO_ASSERT_OK(co_await meta.remove({SUPER_USER, "dir", AtFlags(), true}));
    config.mock_meta().gc().set_distributed_gc(true);
    setWritableNodes(source, {targetNode});
    CO_ASSERT_EQ(delayOf(source, Type::EntryDir), 150_s);
    for (auto elapsed : {0_s, 149_s}) {
      CO_ASSERT_OK(co_await ageEntries(source, Type::EntryDir, elapsed));
      CO_ASSERT_OK(co_await transfer(source, Type::EntryDir));
      auto waiting = co_await entries(source, Type::EntryDir);
      CO_ASSERT_OK(waiting);
      CO_ASSERT_EQ(waiting->size(), 1);
      auto executing = co_await entries(target, Type::ExecDir);
      CO_ASSERT_OK(executing);
      CO_ASSERT_TRUE(executing->empty());
      CO_ASSERT_OK(co_await meta.stat({SUPER_USER, file->stat.id, AtFlags()}));
    }

    // Simulate the elapsed admission window and a fresh complete scan without sleeping.
    CO_ASSERT_OK(co_await ageEntries(source, Type::EntryDir, 151_s));
    publishSessions(*targetManager, {file->stat.id});
    CO_ASSERT_OK(co_await transfer(source, Type::EntryDir));
    auto executing = co_await entries(target, Type::ExecDir);
    CO_ASSERT_OK(executing);
    CO_ASSERT_EQ(executing->size(), 1);
    targetConfig.gc().set_enable(true);
    CO_ASSERT_OK(co_await runDirectory(target, executing->front()));
    auto inode = co_await meta.stat({SUPER_USER, file->stat.id, AtFlags()});
    CO_ASSERT_OK(inode);
    CO_ASSERT_EQ(inode->stat.nlink, 0);
    auto retries = co_await entries(target, Type::Retry);
    CO_ASSERT_OK(retries);
    CO_ASSERT_EQ(retries->size(), 1);
    CO_ASSERT_EQ(fileIds(retries->front()), (std::vector<InodeId>{file->stat.id}));
    auto files = co_await countFiles(target, Type::ExecFile);
    CO_ASSERT_OK(files);
    CO_ASSERT_EQ(*files, 0);
  }());
}

TEST_F(TestGcQueues, MemoryDirectorySafetyDelaySurvivesSpacePressure) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    configureMemory(config);
    config.mock_meta().set_statfs_update_interval(10_ms);
    config.mock_meta().gc().set_gc_directory_delay(1_h);
    auto engine = std::make_shared<tests::UntrackedTestMemKVEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &meta = cluster.meta().getOperator();
    auto &gc = manual(cluster.meta().getGcManager());
    stopSessionScanner(cluster.meta());
    auto memoryStorage =
        std::dynamic_pointer_cast<storage::client::StorageClientInMem>(cluster.meta().getStorageClientSharedPtr());
    CO_ASSERT_TRUE(memoryStorage);
    {
      auto replies = memoryStorage->spaceInfoRspMap_.wlock();
      for (const auto &node : cluster.mgmtdClient()->getRoutingInfo()->getNodeBy(
               flat::selectNodeByType(flat::NodeType::STORAGE) && flat::selectActiveNode())) {
        replies->insert_or_assign(
            node.app.nodeId,
            storage::SpaceInfoRsp{.spaceInfos = {{.path = "/full", .capacity = 100, .free = 1, .available = 1}}});
      }
    }
    auto &helper = cluster.meta().getFileHelper();
    for (size_t i = 0; i < 2000; ++i) {
      const auto space = helper.gcSpaceStatus();
      if (space.complete && space.maxUsedRatio.value_or(0) >= 0.99) break;
      co_await folly::coro::sleep(1_ms);
    }
    const auto space = helper.gcSpaceStatus();
    CO_ASSERT_TRUE(space.complete);
    CO_ASSERT_LT(space.minFreeRatio.value_or(1), 0.05);
    helper.stopAndJoin();

    CO_ASSERT_OK(co_await meta.mkdirs({SUPER_USER, "dir", p755, false}));
    CO_ASSERT_OK(co_await meta.create({SUPER_USER, "dir/file", {}, O_RDONLY, p644}));
    CO_ASSERT_OK(co_await meta.remove({SUPER_USER, "dir", AtFlags(), true}));
    // Temporarily disabling file-session checks must not bypass the directory admission floor.
    config.mock_meta().gc().set_check_session(false);
    refreshDelays(gc);
    CO_ASSERT_EQ(delayOf(gc, Type::EntryDir), 150_s);
    CO_ASSERT_OK(co_await ageEntries(gc, Type::EntryDir, 149_s));
    CO_ASSERT_OK(co_await transfer(gc, Type::EntryDir));
    auto waiting = co_await entries(gc, Type::EntryDir);
    CO_ASSERT_OK(waiting);
    CO_ASSERT_EQ(waiting->size(), 1);
    auto executing = co_await entries(gc, Type::ExecDir);
    CO_ASSERT_OK(executing);
    CO_ASSERT_TRUE(executing->empty());

    config.mock_meta().gc().set_check_session(true);
    refreshDelays(gc);
    CO_ASSERT_EQ(delayOf(gc, Type::EntryDir), 150_s);

    // Pressure cancels the configured hour of retention, but cannot cancel the 150s safety floor.
    CO_ASSERT_OK(co_await age(gc, Type::EntryDir, waiting->front(), 151_s));
    CO_ASSERT_OK(co_await transfer(gc, Type::EntryDir));
    executing = co_await entries(gc, Type::ExecDir);
    CO_ASSERT_OK(executing);
    CO_ASSERT_EQ(executing->size(), 1);
  }());
}

TEST_F(TestGcQueues, MemoryDirectoryDispatchChecksViewAfterListing) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    configureMemory(config);
    auto engine = std::make_shared<GcSnapshotCompletionEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &meta = cluster.meta().getOperator();
    auto &manager = cluster.meta().getGcManager();
    auto &gc = manual(manager);
    stopSessionScanner(cluster.meta());
    CO_ASSERT_OK(co_await meta.mkdirs({SUPER_USER, "dir", p755, false}));
    auto file = co_await meta.create({SUPER_USER, "dir/file", {}, O_RDONLY, p644});
    CO_ASSERT_OK(file);
    CO_ASSERT_OK(co_await meta.remove({SUPER_USER, "dir", AtFlags(), true}));
    CO_ASSERT_OK(co_await ageEntries(gc, Type::EntryDir, 3_min));
    CO_ASSERT_OK(co_await transfer(gc, Type::EntryDir));
    auto tasks = co_await entries(gc, Type::ExecDir);
    CO_ASSERT_OK(tasks);
    CO_ASSERT_EQ(tasks->size(), 1);
    const auto task = tasks->front();
    const auto queue = queueOf(gc, task);
    engine->watchedPrefix = GcQueues::queuePrefix(task.queueId);
    config.mock_meta().gc().set_enable(true);

    for (bool check : {false, true}) {
      config.mock_meta().gc().set_check_session(check);
      for (int mode = 0; mode < 3; ++mode) {
        SCOPED_TRACE(fmt::format("check={}, mode={}", check, mode));
        stopSessionScanner(cluster.meta());
        if (mode) publishSessions(cluster.meta(), {file->stat.id});
        if (mode == 1) expireSessions(manager);
        bool changedDuringList = false;
        if (mode == 2) {
          engine->afterRead = [&]() -> CoTryTask<void> {
            expireSessions(manager);
            changedDuringList = true;
            co_return Void{};
          };
        }
        queue->nextScan = RelativeTime::zero();
        const auto reads = engine->rangeReads.load();
        CO_ASSERT_OK(co_await scanQueue(gc, queue));
        CO_ASSERT_GT(engine->rangeReads.load(), reads);
        CO_ASSERT_EQ(changedDuringList, mode == 2);
        CO_ASSERT_TRUE(queue->inflight.lock()->empty());
        tasks = co_await entries(gc, Type::ExecDir);
        CO_ASSERT_OK(tasks);
        CO_ASSERT_EQ(tasks->size(), 1);
        CO_ASSERT_EQ(tasks->front().taskKey, task.taskKey);
        auto inode = co_await meta.stat({SUPER_USER, file->stat.id, AtFlags()});
        CO_ASSERT_OK(inode);
        CO_ASSERT_EQ(inode->stat.nlink, 1);
      }
    }
  }());
}

TEST_F(TestGcQueues, MemoryDispatchedDirectoryRetainsViewWhileWaitingForWorker) {
  for (bool expire : {false, true}) {
    SCOPED_TRACE(expire);
    folly::coro::blockingWait([&]() -> CoTask<void> {
      // The batons outlive cluster teardown, including when an assertion releases the worker early.
      folly::coro::Baton entered, resume;
      MockCluster::Config config;
      configureMemory(config);
      config.mock_meta().gc().set_gc_directory_concurrent(1);
      config.mock_meta().gc().set_session_snapshot_max_age(1_s);
      auto engine = std::make_shared<tests::UntrackedTestMemKVEngine>();
      auto cluster = MockCluster::create(engine, config);
      auto &meta = cluster.meta().getOperator();
      auto &manager = cluster.meta().getGcManager();
      auto &gc = manual(manager);
      stopSessionScanner(cluster.meta());
      auto resumeOnExit = folly::makeGuard([&] { resume.post(); });
      enqueueDirectoryJob(manager, [&]() -> CoTryTask<void> {
        entered.post();
        co_await resume;
        co_return Void{};
      });
      co_await entered;
      const auto session = MetaTestHelper::randomSession();
      CO_ASSERT_OK(co_await meta.mkdirs({SUPER_USER, "dir", p755, false}));
      auto file = co_await meta.create({SUPER_USER, "dir/file", session, O_RDWR, p644});
      CO_ASSERT_OK(file);
      CO_ASSERT_OK(co_await meta.remove({SUPER_USER, "dir", AtFlags(), true}));
      CO_ASSERT_OK(co_await ageEntries(gc, Type::EntryDir, 3_min));
      CO_ASSERT_OK(co_await transfer(gc, Type::EntryDir));
      auto tasks = co_await entries(gc, Type::ExecDir);
      CO_ASSERT_OK(tasks);
      CO_ASSERT_EQ(tasks->size(), 1);
      const auto task = tasks->front();
      const auto queue = queueOf(gc, task);
      publishSessions(cluster.meta(), {file->stat.id});
      config.mock_meta().gc().set_check_session(false);
      config.mock_meta().gc().set_enable(true);
      CO_ASSERT_OK(co_await scanQueue(gc, queue));
      CO_ASSERT_TRUE(queue->inflight.lock()->contains(task.sortKey));

      if (expire) {
        // Let the same immutable view age past the admission limit while the real job is queued.
        co_await folly::coro::sleep(1100_ms);
      } else {
        stopSessionScanner(cluster.meta());
      }
      config.mock_meta().gc().set_check_session(true);
      CO_ASSERT_FALSE(directoryView(gc).ready());
      resume.post();
      resumeOnExit.dismiss();
      co_await waitForDispatched(queue);
      auto inode = co_await meta.stat({SUPER_USER, file->stat.id, AtFlags()});
      CO_ASSERT_OK(inode);
      CO_ASSERT_EQ(inode->stat.nlink, 0);
      auto retries = co_await entries(gc, Type::Retry);
      CO_ASSERT_OK(retries);
      CO_ASSERT_EQ(retries->size(), 1);
      CO_ASSERT_EQ(fileIds(retries->front()), (std::vector<InodeId>{file->stat.id}));
      tasks = co_await entries(gc, Type::ExecDir);
      CO_ASSERT_OK(tasks);
      CO_ASSERT_TRUE(tasks->empty());
    }());
  }
}

TEST_F(TestGcQueues, MemoryDirectoryMoveAndQuotaRedispatchRequireFreshLocalView) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    configureMemory(config);
    config.mock_meta().gc().set_gc_directory_quota(1);
    auto engine = std::make_shared<tests::UntrackedTestMemKVEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &meta = cluster.meta().getOperator();
    auto &source = manual(cluster.meta().getGcManager());
    stopSessionScanner(cluster.meta());
    const auto session = MetaTestHelper::randomSession();
    CO_ASSERT_OK(co_await meta.mkdirs({SUPER_USER, "dir", p755, false}));
    auto file = co_await meta.create({SUPER_USER, "dir/file", session, O_RDWR, p644});
    CO_ASSERT_OK(file);
    CO_ASSERT_OK(co_await meta.remove({SUPER_USER, "dir", AtFlags(), true}));
    CO_ASSERT_OK(co_await ageEntries(source, Type::EntryDir, 3_min));
    const auto admittedAt = UtcTime::now();
    publishSessions(cluster.meta(), {file->stat.id}, admittedAt);
    CO_ASSERT_OK(co_await transfer(source, Type::EntryDir));
    auto admitted = co_await entries(source, Type::ExecDir);
    CO_ASSERT_OK(admitted);
    CO_ASSERT_EQ(admitted->size(), 1);

    const auto targetNode = flat::NodeId(nodeOf(source).toUnderType() + 100);
    auto targetManager = receivingManager(cluster.meta().getGcManager(), targetNode);
    CO_ASSERT_OK(co_await targetManager->init());
    targetManager->start();
    auto &target = manual(*targetManager);
    addWaitingDirectoryTask(target);
    auto txn = engine->createReadWriteTransaction();
    const std::vector<flat::NodeId> targets{targetNode};
    auto moved = co_await GcQueues::move(*txn, admitted->front().queueId, targets, 1);
    CO_ASSERT_OK(moved);
    CO_ASSERT_EQ(*moved, 1);
    CO_ASSERT_OK(co_await txn->commit());
    auto executing = co_await entries(target, Type::ExecDir);
    CO_ASSERT_OK(executing);
    CO_ASSERT_EQ(executing->size(), 1);
    const auto task = executing->front();
    const auto queue = queueOf(target, task);
    config.mock_meta().gc().set_enable(true);
    for (bool expired : {false, true}) {
      if (expired) publishSessions(*targetManager, {}, admittedAt - 3_min, 3_min);
      queue->nextScan = RelativeTime::zero();
      CO_ASSERT_OK(co_await scanQueue(target, queue));
      CO_ASSERT_TRUE(queue->inflight.lock()->empty());
      executing = co_await entries(target, Type::ExecDir);
      CO_ASSERT_OK(executing);
      CO_ASSERT_EQ(executing->size(), 1);
      CO_ASSERT_EQ(executing->front().taskKey, task.taskKey);
    }

    // B may use a scan older than A's, as long as it is fresh when B dispatches the task.
    publishSessions(*targetManager, {file->stat.id}, admittedAt - 1_min, 1_min);
    queue->nextScan = RelativeTime::zero();
    CO_ASSERT_OK(co_await scanQueue(target, queue));
    co_await waitForDispatched(queue);
    auto inode = co_await meta.stat({SUPER_USER, file->stat.id, AtFlags()});
    CO_ASSERT_OK(inode);
    CO_ASSERT_EQ(inode->stat.nlink, 0);
    executing = co_await entries(target, Type::ExecDir);
    CO_ASSERT_OK(executing);
    CO_ASSERT_EQ(executing->size(), 1);
    const auto continuation = executing->front();

    // Quota hands off a new queued job: it needs a fresh view at its next dispatch.
    expireSessions(*targetManager);
    queue->nextScan = RelativeTime::zero();
    CO_ASSERT_OK(co_await scanQueue(target, queue));
    CO_ASSERT_TRUE(queue->inflight.lock()->empty());
    executing = co_await entries(target, Type::ExecDir);
    CO_ASSERT_OK(executing);
    CO_ASSERT_EQ(executing->size(), 1);
    CO_ASSERT_EQ(executing->front().taskKey, continuation.taskKey);
    publishSessions(*targetManager, {file->stat.id});
    queue->nextScan = RelativeTime::zero();
    CO_ASSERT_OK(co_await scanQueue(target, queue));
    co_await waitForDispatched(queue);
    executing = co_await entries(target, Type::ExecDir);
    CO_ASSERT_OK(executing);
    CO_ASSERT_TRUE(executing->empty());
    auto retries = co_await entries(target, Type::Retry);
    CO_ASSERT_OK(retries);
    CO_ASSERT_EQ(retries->size(), 1);
    CO_ASSERT_OK(co_await meta.close({SUPER_USER, file->stat.id, session, true, std::nullopt, std::nullopt}));
    CO_ASSERT_OK(co_await age(target, Type::Retry, retries->front(), 1_s));
    publishSessions(*targetManager, {});
    CO_ASSERT_OK(co_await transfer(target, Type::Retry));
    CO_ASSERT_ERROR(co_await meta.stat({SUPER_USER, file->stat.id, AtFlags()}), MetaCode::kNotFound);
  }());
}

TEST_F(TestGcQueues, MemoryDirectoryRefreshesSnapshotBetweenTransactions) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    configureMemory(config);
    config.mock_meta().gc().set_gc_directory_entry_batch(1);
    auto engine = std::make_shared<GcInterleaveEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &meta = cluster.meta().getOperator();
    auto &gc = manual(cluster.meta().getGcManager());
    stopSessionScanner(cluster.meta());
    CO_ASSERT_OK(co_await meta.mkdirs({SUPER_USER, "dir", p755, false}));
    auto first = co_await meta.create({SUPER_USER, "dir/a", {}, O_RDONLY, p644});
    auto second = co_await meta.create({SUPER_USER, "dir/b", {}, O_RDONLY, p644});
    CO_ASSERT_OK(first);
    CO_ASSERT_OK(second);
    CO_ASSERT_OK(co_await meta.remove({SUPER_USER, "dir", AtFlags(), true}));
    auto waiting = co_await entries(gc, Type::EntryDir);
    CO_ASSERT_OK(waiting);
    CO_ASSERT_EQ(waiting->size(), 1);
    CO_ASSERT_OK(co_await age(gc, Type::EntryDir, waiting->front(), 3_min));
    publishSessions(cluster.meta(), {});
    CO_ASSERT_OK(co_await transfer(gc, Type::EntryDir));
    auto executing = co_await entries(gc, Type::ExecDir);
    CO_ASSERT_OK(executing);
    CO_ASSERT_EQ(executing->size(), 1);
    bool refreshed = false;
    engine->setHook(GcInterleaveEngine::Point::AfterClearCommit,
                    Inode::packKey(first->stat.id),
                    [&]() -> CoTryTask<void> {
                      publishSessions(cluster.meta(), {second->stat.id});
                      refreshed = true;
                      co_return Void{};
                    });
    config.mock_meta().gc().set_enable(true);
    CO_ASSERT_OK(co_await runDirectory(gc, executing->front()));
    CO_ASSERT_TRUE(refreshed);
    CO_ASSERT_ERROR(co_await meta.stat({SUPER_USER, first->stat.id, AtFlags()}), MetaCode::kNotFound);
    auto kept = co_await meta.stat({SUPER_USER, second->stat.id, AtFlags()});
    CO_ASSERT_OK(kept);
    CO_ASSERT_EQ(kept->stat.nlink, 0);
    auto retries = co_await entries(gc, Type::Retry);
    CO_ASSERT_OK(retries);
    CO_ASSERT_EQ(retries->size(), 1);
    CO_ASSERT_EQ(fileIds(retries->front()), (std::vector<InodeId>{second->stat.id}));
  }());
}

TEST_F(TestGcQueues, MemoryDirectoryRetryKeepsOrRefreshesItsView) {
  for (bool refresh : {false, true}) {
    SCOPED_TRACE(refresh);
    folly::coro::blockingWait([&]() -> CoTask<void> {
      MockCluster::Config config;
      configureMemory(config);
      auto engine = std::make_shared<GcInterleaveEngine>();
      auto cluster = MockCluster::create(engine, config);
      auto &meta = cluster.meta().getOperator();
      auto &gc = manual(cluster.meta().getGcManager());
      stopSessionScanner(cluster.meta());
      const auto session = MetaTestHelper::randomSession();
      auto root = co_await meta.mkdirs({SUPER_USER, "dir", p755, false});
      CO_ASSERT_OK(root);
      auto file = co_await meta.create({SUPER_USER, "dir/file", session, O_RDWR, p644});
      CO_ASSERT_OK(file);
      CO_ASSERT_OK(co_await meta.remove({SUPER_USER, "dir", AtFlags(), true}));
      CO_ASSERT_OK(co_await ageEntries(gc, Type::EntryDir, 3_min));
      CO_ASSERT_OK(co_await transfer(gc, Type::EntryDir));
      auto tasks = co_await entries(gc, Type::ExecDir);
      CO_ASSERT_OK(tasks);
      CO_ASSERT_EQ(tasks->size(), 1);
      publishSessions(cluster.meta(), {file->stat.id});
      const auto initial = directoryView(gc);
      bool retried = false;
      engine->setHook(GcInterleaveEngine::Point::BeforeClear,
                      DirEntry::packKey(root->stat.id, "file"),
                      [&]() -> CoTryTask<void> {
                        retried = true;
                        if (refresh) {
                          CO_RETURN_ON_ERROR(co_await meta.close(
                              {SUPER_USER, file->stat.id, session, true, std::nullopt, std::nullopt}));
                          publishSessions(cluster.meta(), {});
                        } else {
                          stopSessionScanner(cluster.meta());
                        }
                        co_return makeError(TransactionCode::kConflict, "retry after the scan changed");
                      });
      config.mock_meta().gc().set_enable(true);
      CO_ASSERT_OK(co_await runDirectory(gc, tasks->front(), initial));
      CO_ASSERT_TRUE(retried);
      auto retries = co_await entries(gc, Type::Retry);
      CO_ASSERT_OK(retries);
      if (refresh) {
        CO_ASSERT_ERROR(co_await meta.stat({SUPER_USER, file->stat.id, AtFlags()}), MetaCode::kNotFound);
        CO_ASSERT_TRUE(retries->empty());
      } else {
        auto inode = co_await meta.stat({SUPER_USER, file->stat.id, AtFlags()});
        CO_ASSERT_OK(inode);
        CO_ASSERT_EQ(inode->stat.nlink, 0);
        CO_ASSERT_EQ(retries->size(), 1);
        CO_ASSERT_EQ(fileIds(retries->front()), (std::vector<InodeId>{file->stat.id}));
      }
    }());
  }
}

TEST_F(TestGcQueues, ReadSessionsMinimumDelayProtectsUnlinkAndRename) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    configureReadSessions(config);
    auto engine = std::make_shared<tests::UntrackedTestMemKVEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &meta = cluster.meta().getOperator();
    auto &manager = cluster.meta().getGcManager();
    auto &gc = manual(manager);
    size_t queries = 0;
    manager.setReadSessionCheck([&](std::vector<InodeId> ids) -> CoTryTask<ReadSessionManager::CheckResult> {
      ++queries;
      co_return readSessionResult(ids.size(), false);
    });
    CO_ASSERT_OK(co_await meta.create({SUPER_USER, "unlinked", {}, O_RDONLY, p644}));
    CO_ASSERT_OK(co_await meta.create({SUPER_USER, "overwritten", {}, O_RDONLY, p644}));
    CO_ASSERT_OK(co_await meta.create({SUPER_USER, "replacement", {}, O_RDONLY, p644}));
    CO_ASSERT_OK(co_await meta.remove({SUPER_USER, "unlinked", AtFlags(), false}));
    CO_ASSERT_OK(co_await meta.rename({SUPER_USER, "replacement", "overwritten"}));
    auto pending = co_await entries(gc, Type::EntryFile);
    CO_ASSERT_OK(pending);
    CO_ASSERT_EQ(pending->size(), 2);
    for (const auto &entry : *pending) {
      CO_ASSERT_OK(co_await age(gc, Type::EntryFile, entry, 9_min));
    }
    // The underlying space policy is zero, but ordinary deletion retains the hard minimum.
    CO_ASSERT_OK(co_await transfer(gc, Type::EntryFile));
    CO_ASSERT_EQ(queries, 0);
    pending = co_await entries(gc, Type::EntryFile);
    CO_ASSERT_OK(pending);
    CO_ASSERT_EQ(pending->size(), 2);
    for (const auto &entry : *pending) CO_ASSERT_OK(co_await age(gc, Type::EntryFile, entry, 11_min));
    CO_ASSERT_OK(co_await transfer(gc, Type::EntryFile));
    CO_ASSERT_GT(queries, 0);
    auto ready = co_await countFiles(gc, Type::ExecFile);
    CO_ASSERT_OK(ready);
    CO_ASSERT_EQ(*ready, 2);
    auto retries = co_await entries(gc, Type::Retry);
    CO_ASSERT_OK(retries);
    CO_ASSERT_TRUE(retries->empty());
  }());
}

TEST_F(TestGcQueues, ReadSessionsHeldFilesRetryAfterRetryDelay) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    configureReadSessions(config);
    config.mock_meta().gc().set_retry_delay(10_min);
    auto engine = std::make_shared<tests::UntrackedTestMemKVEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &meta = cluster.meta().getOperator();
    auto &manager = cluster.meta().getGcManager();
    auto &gc = manual(manager);
    bool held = true;
    size_t queries = 0;
    manager.setReadSessionCheck([&](std::vector<InodeId> ids) -> CoTryTask<ReadSessionManager::CheckResult> {
      ++queries;
      co_return readSessionResult(ids.size(), held);
    });
    auto file = co_await meta.create({SUPER_USER, "file", {}, O_RDONLY, p644});
    CO_ASSERT_OK(file);
    CO_ASSERT_OK(co_await meta.remove({SUPER_USER, "file", AtFlags(), false}));
    CO_ASSERT_OK(co_await ageEntries(gc, Type::EntryFile, 11_min));
    const auto before = UtcTime::now();
    CO_ASSERT_OK(co_await transfer(gc, Type::EntryFile));
    const auto after = UtcTime::now();
    auto retries = co_await entries(gc, Type::Retry);
    CO_ASSERT_OK(retries);
    CO_ASSERT_EQ(retries->size(), 1);
    // Readers can renew indefinitely, so the recheck waits the ordinary retry delay.
    CO_ASSERT_GE(*GcQueues::timeOf(retries->front()), before + 10_min);
    CO_ASSERT_LE(*GcQueues::timeOf(retries->front()), after + 10_min);
    auto kept = co_await meta.stat({SUPER_USER, file->stat.id, AtFlags()});
    CO_ASSERT_OK(kept);
    CO_ASSERT_EQ(kept->stat.nlink, 0);
    CO_ASSERT_OK(co_await transfer(gc, Type::Retry));
    CO_ASSERT_EQ(queries, 1);
    held = false;
    CO_ASSERT_OK(co_await age(gc, Type::Retry, retries->front(), 1_s));
    CO_ASSERT_OK(co_await transfer(gc, Type::Retry));
    CO_ASSERT_EQ(queries, 2);
    CO_ASSERT_ERROR(co_await meta.stat({SUPER_USER, file->stat.id, AtFlags()}), MetaCode::kNotFound);
  }());
}

TEST_F(TestGcQueues, ReadSessionsUnknownKeepsEntryAndRetryWithoutWriteTransactions) {
  for (auto type : {Type::EntryFile, Type::Retry}) {
    SCOPED_TRACE(GcQueues::typeName(type));
    folly::coro::blockingWait([&]() -> CoTask<void> {
      MockCluster::Config config;
      configureReadSessions(config);
      auto engine = std::make_shared<tests::UntrackedTestMemKVEngine>();
      auto cluster = MockCluster::create(engine, config);
      auto &meta = cluster.meta().getOperator();
      auto &manager = cluster.meta().getGcManager();
      auto &gc = manual(manager);
      auto file = co_await meta.create({SUPER_USER, "ordinary", {}, O_RDONLY, p644});
      CO_ASSERT_OK(file);
      CO_ASSERT_OK(co_await meta.remove({SUPER_USER, "ordinary", AtFlags(), false}));
      auto original = co_await entries(gc, Type::EntryFile);
      CO_ASSERT_OK(original);
      CO_ASSERT_EQ(original->size(), 1);
      CO_ASSERT_OK(co_await age(gc, type, original->front(), 11_min));
      original = co_await entries(gc, type);
      CO_ASSERT_OK(original);
      CO_ASSERT_EQ(original->size(), 1);
      auto counted = countTransactions(manager);

      for (int mode = 0; mode < 5; ++mode) {
        SCOPED_TRACE(mode);
        if (mode == 0) {
          manager.setReadSessionCheck({});
        } else {
          manager.setReadSessionCheck([&, mode](std::vector<InodeId>) -> CoTryTask<ReadSessionManager::CheckResult> {
            if (mode <= 2) {
              co_return makeError(mode == 1 ? MetaCode::kReadSessionNotReady : MetaCode::kInconsistent,
                                  "read-session query failure");
            }
            // Both a short and an oversized reply are unknown, never a partial free result.
            co_return readSessionResult(mode == 3 ? 0 : 2, false);
          });
        }
        for (int attempt = 0; attempt < 3; ++attempt) {
          CO_ASSERT_OK(co_await transfer(gc, type));
          CO_ASSERT_EQ(counted->writeTransactions, 0);
          auto pending = co_await entries(gc, type);
          CO_ASSERT_OK(pending);
          CO_ASSERT_EQ(pending->size(), 1);
          CO_ASSERT_EQ(pending->front().taskKey, original->front().taskKey);
          CO_ASSERT_EQ(pending->front().payload, original->front().payload);
          auto other = co_await entries(gc, type == Type::EntryFile ? Type::Retry : Type::EntryFile);
          CO_ASSERT_OK(other);
          CO_ASSERT_TRUE(other->empty());
        }
      }
      CO_ASSERT_OK(co_await meta.stat({SUPER_USER, file->stat.id, AtFlags()}));
      auto ready = co_await countFiles(gc, Type::ExecFile);
      CO_ASSERT_OK(ready);
      CO_ASSERT_EQ(*ready, 0);

      // The original due key resumes without being rewritten or artificially aged again.
      manager.setReadSessionCheck([&](std::vector<InodeId> ids) -> CoTryTask<ReadSessionManager::CheckResult> {
        co_return readSessionResult(ids.size(), false);
      });
      CO_ASSERT_OK(co_await transfer(gc, type));
      CO_ASSERT_ERROR(co_await meta.stat({SUPER_USER, file->stat.id, AtFlags()}), MetaCode::kNotFound);
      auto pending = co_await entries(gc, type);
      CO_ASSERT_OK(pending);
      CO_ASSERT_TRUE(pending->empty());
      ready = co_await countFiles(gc, Type::ExecFile);
      CO_ASSERT_OK(ready);
      CO_ASSERT_EQ(*ready, 1);
    }());
  }
}

TEST_F(TestGcQueues, ReadSessionsProtectRecursiveFilesAfterWriteSessionRetry) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    configureReadSessions(config);
    auto engine = std::make_shared<tests::UntrackedTestMemKVEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &meta = cluster.meta().getOperator();
    auto &manager = cluster.meta().getGcManager();
    auto &gc = manual(manager);
    CO_ASSERT_OK(co_await meta.mkdirs({SUPER_USER, "tree", p755, false}));
    auto session = MetaTestHelper::randomSession();
    auto recursive = co_await meta.create({SUPER_USER, "tree/file", session, O_RDWR, p644});
    auto ordinary = co_await meta.create({SUPER_USER, "ordinary", {}, O_RDONLY, p644});
    CO_ASSERT_OK(recursive);
    CO_ASSERT_OK(ordinary);
    std::vector<InodeId> queried;
    bool recovery = false;
    bool held = true;
    manager.setReadSessionCheck([&](std::vector<InodeId> ids) -> CoTryTask<ReadSessionManager::CheckResult> {
      queried.insert(queried.end(), ids.begin(), ids.end());
      if (recovery) co_return makeError(MetaCode::kReadSessionNotReady, "read-report recovery");
      co_return readSessionResult(ids.size(), held);
    });
    CO_ASSERT_OK(co_await meta.remove({SUPER_USER, "tree", AtFlags(), true}));
    CO_ASSERT_OK(co_await meta.remove({SUPER_USER, "ordinary", AtFlags(), false}));
    CO_ASSERT_OK(co_await ageEntries(gc, Type::EntryFile, 11_min));
    CO_ASSERT_OK(co_await transfer(gc, Type::EntryDir));
    auto roots = co_await entries(gc, Type::ExecDir);
    CO_ASSERT_OK(roots);
    CO_ASSERT_EQ(roots->size(), 1);
    config.mock_meta().gc().set_enable(true);
    CO_ASSERT_OK(co_await runDirectory(gc, roots->front()));
    auto retries = co_await entries(gc, Type::Retry);
    CO_ASSERT_OK(retries);
    CO_ASSERT_EQ(retries->size(), 1);
    CO_ASSERT_EQ(retries->front().as<GcPendingFile>().inode, recursive->stat.id);
    CO_ASSERT_TRUE(queried.empty());
    CO_ASSERT_OK(co_await meta.close({SUPER_USER, recursive->stat.id, session, true, std::nullopt, std::nullopt}));
    CO_ASSERT_OK(co_await transfer(gc, Type::EntryFile));
    recovery = true;
    retries = co_await entries(gc, Type::Retry);
    CO_ASSERT_OK(retries);
    for (const auto &entry : *retries) CO_ASSERT_OK(co_await age(gc, Type::Retry, entry, 1_s));
    auto beforeRecovery = co_await entries(gc, Type::Retry);
    CO_ASSERT_OK(beforeRecovery);
    CO_ASSERT_EQ(beforeRecovery->size(), 2);
    queried.clear();
    auto counted = countTransactions(manager);
    CO_ASSERT_OK(co_await transfer(gc, Type::Retry));
    CO_ASSERT_EQ(counted->writeTransactions, 0);
    CO_ASSERT_OK(co_await meta.stat({SUPER_USER, recursive->stat.id, AtFlags()}));
    CO_ASSERT_OK(co_await meta.stat({SUPER_USER, ordinary->stat.id, AtFlags()}));
    CO_ASSERT_EQ((std::set<InodeId>(queried.begin(), queried.end())),
                 (std::set<InodeId>{ordinary->stat.id, recursive->stat.id}));
    retries = co_await entries(gc, Type::Retry);
    CO_ASSERT_OK(retries);
    CO_ASSERT_EQ(retries->size(), beforeRecovery->size());
    for (size_t i = 0; i < retries->size(); ++i) {
      CO_ASSERT_EQ(retries->at(i).taskKey, beforeRecovery->at(i).taskKey);
      CO_ASSERT_EQ(retries->at(i).payload, beforeRecovery->at(i).payload);
    }

    // Once recovery ends, read holds protect both origins even after their write sessions close.
    recovery = false;
    CO_ASSERT_OK(co_await transfer(gc, Type::Retry));
    CO_ASSERT_OK(co_await meta.stat({SUPER_USER, recursive->stat.id, AtFlags()}));
    CO_ASSERT_OK(co_await meta.stat({SUPER_USER, ordinary->stat.id, AtFlags()}));
    retries = co_await entries(gc, Type::Retry);
    CO_ASSERT_OK(retries);
    CO_ASSERT_EQ(retries->size(), 2);
    for (const auto &entry : *retries) CO_ASSERT_OK(co_await age(gc, Type::Retry, entry, 1_s));
    held = false;
    CO_ASSERT_OK(co_await transfer(gc, Type::Retry));
    CO_ASSERT_ERROR(co_await meta.stat({SUPER_USER, recursive->stat.id, AtFlags()}), MetaCode::kNotFound);
    CO_ASSERT_ERROR(co_await meta.stat({SUPER_USER, ordinary->stat.id, AtFlags()}), MetaCode::kNotFound);
  }());
}

TEST_F(TestGcQueues, ReadSessionsDoNotReuseNegativeAfterTransactionRetry) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    configureReadSessions(config);
    auto engine = std::make_shared<GcInterleaveEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &meta = cluster.meta().getOperator();
    auto &manager = cluster.meta().getGcManager();
    auto &gc = manual(manager);
    size_t queries = 0;
    manager.setReadSessionCheck([&](std::vector<InodeId> ids) -> CoTryTask<ReadSessionManager::CheckResult> {
      ++queries;
      co_return readSessionResult(ids.size(), false);
    });
    auto file = co_await meta.create({SUPER_USER, "file", {}, O_RDONLY, p644});
    CO_ASSERT_OK(file);
    CO_ASSERT_OK(co_await meta.remove({SUPER_USER, "file", AtFlags(), false}));
    CO_ASSERT_OK(co_await ageEntries(gc, Type::EntryFile, 11_min));
    auto original = co_await entries(gc, Type::EntryFile);
    CO_ASSERT_OK(original);
    CO_ASSERT_EQ(original->size(), 1);
    engine->setHook(GcInterleaveEngine::Point::BeforeClear, Inode::packKey(file->stat.id), []() -> CoTryTask<void> {
      co_return makeError(TransactionCode::kConflict, "retry after a negative read-report query");
    });
    CO_ASSERT_OK(co_await transfer(gc, Type::EntryFile));
    CO_ASSERT_EQ(queries, 1);
    CO_ASSERT_OK(co_await meta.stat({SUPER_USER, file->stat.id, AtFlags()}));
    auto retries = co_await entries(gc, Type::Retry);
    CO_ASSERT_OK(retries);
    CO_ASSERT_TRUE(retries->empty());
    auto pending = co_await entries(gc, Type::EntryFile);
    CO_ASSERT_OK(pending);
    CO_ASSERT_EQ(pending->size(), 1);
    CO_ASSERT_EQ(pending->front().taskKey, original->front().taskKey);
    CO_ASSERT_OK(co_await transfer(gc, Type::EntryFile));
    CO_ASSERT_EQ(queries, 2);
    CO_ASSERT_ERROR(co_await meta.stat({SUPER_USER, file->stat.id, AtFlags()}), MetaCode::kNotFound);
  }());
}

TEST_F(TestGcQueues, ReadSessionsRevalidateCandidateAfterQuery) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    configureReadSessions(config);
    auto engine = std::make_shared<tests::UntrackedTestMemKVEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &meta = cluster.meta().getOperator();
    auto &manager = cluster.meta().getGcManager();
    auto &gc = manual(manager);
    auto file = co_await meta.create({SUPER_USER, "file", {}, O_RDONLY, p644});
    CO_ASSERT_OK(file);
    CO_ASSERT_OK(co_await meta.remove({SUPER_USER, "file", AtFlags(), false}));
    CO_ASSERT_OK(co_await ageEntries(gc, Type::EntryFile, 11_min));
    auto waiting = co_await entries(gc, Type::EntryFile);
    CO_ASSERT_OK(waiting);
    CO_ASSERT_EQ(waiting->size(), 1);
    bool consumed = false;
    manager.setReadSessionCheck([&](std::vector<InodeId> ids) -> CoTryTask<ReadSessionManager::CheckResult> {
      // Another transfer consumes the candidate while the query is in flight.
      consumed = true;
      CO_RETURN_ON_ERROR(co_await consume(gc, waiting->front()));
      co_return readSessionResult(ids.size(), false);
    });
    CO_ASSERT_OK(co_await transfer(gc, Type::EntryFile));
    CO_ASSERT_TRUE(consumed);
    // The deletion transaction lists the queue again and finds nothing to transfer.
    CO_ASSERT_OK(co_await meta.stat({SUPER_USER, file->stat.id, AtFlags()}));
    auto ready = co_await countFiles(gc, Type::ExecFile);
    CO_ASSERT_OK(ready);
    CO_ASSERT_EQ(*ready, 0);
  }());
}

TEST_F(TestGcQueues, ReadSessionsUnansweredInodesStayPendingWhileOthersProceed) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    configureReadSessions(config);
    auto engine = std::make_shared<tests::UntrackedTestMemKVEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &meta = cluster.meta().getOperator();
    auto &manager = cluster.meta().getGcManager();
    auto &gc = manual(manager);
    auto files = co_await storeGcFiles(gc, std::nullopt, false, 2);
    CO_ASSERT_OK(files);
    auto queue = firstQueue(gc, Type::Retry);
    for (auto id : *files) CO_ASSERT_OK(co_await enqueue(gc, queue, GcPendingFile{id}));
    auto original = co_await entries(gc, Type::Retry);
    CO_ASSERT_OK(original);
    CO_ASSERT_EQ(original->size(), 2);

    // The owner of one inode's directory shard cannot answer; the other inode is free.
    const auto unanswered = files->front();
    size_t queries = 0;
    manager.setReadSessionCheck([&](std::vector<InodeId> ids) -> CoTryTask<ReadSessionManager::CheckResult> {
      ++queries;
      ReadSessionManager::CheckResult result;
      for (auto id : ids)
        result.states.push_back(id == unanswered ? std::nullopt : std::optional(ReadSessionState::kIdle));
      co_return result;
    });
    CO_ASSERT_OK(co_await transfer(gc, Type::Retry));
    CO_ASSERT_EQ(queries, 1);
    CO_ASSERT_OK(co_await meta.stat({SUPER_USER, unanswered, AtFlags()}));
    CO_ASSERT_ERROR(co_await meta.stat({SUPER_USER, files->back(), AtFlags()}), MetaCode::kNotFound);
    auto retries = co_await entries(gc, Type::Retry);
    CO_ASSERT_OK(retries);
    CO_ASSERT_EQ(retries->size(), 1);
    CO_ASSERT_EQ(retries->front().as<GcPendingFile>().inode, unanswered);
    // The unanswered task keeps its original key and due time.
    const auto kept = std::find_if(original->begin(), original->end(), [&](const auto &entry) {
      return entry.template as<GcPendingFile>().inode == unanswered;
    });
    CO_ASSERT_TRUE(kept != original->end());
    CO_ASSERT_EQ(retries->front().taskKey, kept->taskKey);
  }());
}

TEST_F(TestGcQueues, ReadSessionsHotEnableAppliesMinimumDelayBeforeDelayRefresh) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    configureReadSessions(config);
    config.mock_meta().read_sessions().set_enable(false);
    auto engine = std::make_shared<tests::UntrackedTestMemKVEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &meta = cluster.meta().getOperator();
    auto &manager = cluster.meta().getGcManager();
    auto &gc = manual(manager);
    size_t queries = 0;
    manager.setReadSessionCheck([&](std::vector<InodeId> ids) -> CoTryTask<ReadSessionManager::CheckResult> {
      ++queries;
      co_return readSessionResult(ids.size(), false);
    });
    auto file = co_await meta.create({SUPER_USER, "file", {}, O_RDONLY, p644});
    CO_ASSERT_OK(file);
    CO_ASSERT_OK(co_await meta.remove({SUPER_USER, "file", AtFlags(), false}));
    CO_ASSERT_OK(co_await ageEntries(gc, Type::EntryFile, 9_min));

    // GC is paused here, so nothing republishes the delay: it still lacks the minimum.
    config.mock_meta().read_sessions().set_enable(true);
    CO_ASSERT_EQ(delayOf(gc, Type::EntryFile), 0_s);
    CO_ASSERT_OK(co_await transferWithPublishedDelays(gc, Type::EntryFile));
    CO_ASSERT_EQ(queries, 0);
    CO_ASSERT_OK(co_await meta.stat({SUPER_USER, file->stat.id, AtFlags()}));
    auto pending = co_await entries(gc, Type::EntryFile);
    CO_ASSERT_OK(pending);
    CO_ASSERT_EQ(pending->size(), 1);

    CO_ASSERT_OK(co_await ageEntries(gc, Type::EntryFile, 11_min));
    CO_ASSERT_OK(co_await transferWithPublishedDelays(gc, Type::EntryFile));
    CO_ASSERT_EQ(queries, 1);
    CO_ASSERT_ERROR(co_await meta.stat({SUPER_USER, file->stat.id, AtFlags()}), MetaCode::kNotFound);
  }());
}

}  // namespace hf3fs::meta::server
