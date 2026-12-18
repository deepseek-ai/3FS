#include <algorithm>
#include <chrono>
#include <csignal>
#include <fcntl.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/Sleep.h>
#include <gtest/gtest.h>
#include <set>
#include <unistd.h>

#include "common/utils/MagicEnum.hpp"
#include "meta/components/GcLegacyQueues.h"
#include "meta/components/GcManager.h"
#include "meta/components/GcQueues.h"
#include "tests/GtestHelpers.h"
#include "tests/meta/MetaTestBase.h"
#include "tests/meta/components/GcTestEngines.h"

namespace hf3fs::meta::server {

namespace {

template <typename F>
void runWithExpectedCorruption(F test) {
  if constexpr (folly::kIsDebug) {
    // Re-exec before constructing the MockCluster: never fork its running worker threads.
    const auto previous = ::testing::FLAGS_gtest_death_test_style;
    ::testing::FLAGS_gtest_death_test_style = "threadsafe";
    EXPECT_EXIT(
        {
          if (std::signal(SIGABRT, SIG_DFL) == SIG_ERR) _exit(1);
          folly::coro::blockingWait(test());
          _exit(1);
        },
        ::testing::KilledBySignal(SIGABRT),
        "");  // CI routes DFATAL messages to the suite log file.
    ::testing::FLAGS_gtest_death_test_style = previous;
  } else {
    // Release builds also verify the unchanged records and repair/recovery behavior.
    folly::coro::blockingWait(test());
  }
}

class LegacyReadFailureEngine : public kv::MemKVEngine {
 public:
  std::string inodeKey;
  bool failInode = false;
  bool failDiscovery = false;
  std::unique_ptr<kv::IReadWriteTransaction> createReadWriteTransaction() override {
    return std::make_unique<tests::UntrackedTestTransaction<Transaction>>(*this);
  }

 private:
  class Transaction : public kv::MemTransaction {
   public:
    explicit Transaction(LegacyReadFailureEngine &engine)
        : MemTransaction(engine.getKV()),
          engine_(engine) {}
    CoTryTask<std::optional<String>> get(std::string_view key) override {
      if (engine_.failInode && key == engine_.inodeKey)
        co_return makeError(StatusCode::kIOError, "injected inode read failure");
      co_return co_await MemTransaction::get(key);
    }
    CoTryTask<GetRangeResult> snapshotGetRange(const KeySelector &begin,
                                               const KeySelector &end,
                                               int32_t limit) override {
      if (engine_.failDiscovery && begin.key.starts_with(DirEntry::packKey(InodeId::gcRoot(), ""))) {
        co_return makeError(StatusCode::kIOError, "injected discovery read failure");
      }
      co_return co_await MemTransaction::snapshotGetRange(begin, end, limit);
    }

   private:
    LegacyReadFailureEngine &engine_;
  };
};

}  // namespace

// Keep the pre-v2 wire schema fixed independently of future changes to DirEntryData.
struct LegacyGcEntryData {
  SERDE_STRUCT_FIELD(id, InodeId());
  SERDE_STRUCT_FIELD(type, InodeType::File);
  SERDE_STRUCT_FIELD(dirAcl, std::optional<Acl>());
  SERDE_STRUCT_FIELD(uuid, Uuid::zero());
  SERDE_STRUCT_FIELD(gcInfo, std::optional<GcInfo>());
};

TEST(TestGcLegacyEntry, ParseName) {
  auto parsed = GcLegacyQueues::parseEntry("f-00000000000000123456-0x000000000000002a");
  ASSERT_OK(parsed);
  EXPECT_EQ(parsed->first, UtcTime::fromMicroseconds(123456));
  EXPECT_EQ(parsed->second, InodeId(42));
  ASSERT_ERROR(GcLegacyQueues::parseEntry("invalid"), StatusCode::kInvalidArg);
}

class TestGcLegacyQueues : public hf3fs::testing::SetupFDB {
 protected:
  using Type = GcQueueType;
  // The pre-v2 binary opened this many `GC-Node-<node>.<shard>` directories per node.
  static constexpr size_t kLegacyShards = 5;
  // A node that never existed in the test cluster.
  static constexpr std::string_view kForeignDirectory = "GC-Node-99999.3";

  static void configure(MockCluster::Config &config) {
    config.set_num_meta(1);
    auto &gc = config.mock_meta().gc();
    gc.set_enable(true);
    gc.set_gc_file_delay(0_s);
    gc.set_gc_directory_delay(0_s);
    gc.set_retry_delay(0_s);
  }
  // Stop the background runners so that a test drives migration and queues by hand.
  static GcManager &manual(GcManager &manager) {
    manager.legacy_->stopAndJoin();
    manager.queues_->stopAndJoin();
    manager.refreshGcDelays();
    return manager;
  }
  // Start the background runners again, as the real server does after init.
  static void resume(GcManager &manager) {
    manager.queues_->start(*manager.executor_);
    manager.legacy_->start(*manager.executor_);
  }
  static std::string legacyName(GcManager &gc, size_t shard) {
    return fmt::format("GC-Node-{}.{}", gc.nodeId_.toUnderType(), shard);
  }
  // Every shard of one queue type of the local node, in queue order.
  static CoTryTask<std::vector<GcQueues::Entry>> entries(GcManager &gc, Type type) {
    std::vector<GcQueues::Entry> result;
    for (size_t shard = 0; shard < GcQueues::shards(type); ++shard) {
      auto txn = gc.kvEngine_->createReadonlyTransaction();
      auto page = co_await GcQueues::list(*txn, {gc.nodeId_, type, shard}, "", "", 10000);
      CO_RETURN_ON_ERROR(page);
      result.insert(result.end(), page->begin(), page->end());
    }
    std::sort(result.begin(), result.end(), [](const auto &a, const auto &b) { return a.sortKey < b.sortKey; });
    co_return result;
  }
  static CoTryTask<bool> queuesEmpty(GcManager &gc) {
    for (auto type : magic_enum::enum_values<Type>()) {
      auto tasks = co_await entries(gc, type);
      CO_RETURN_ON_ERROR(tasks);
      if (!tasks->empty()) co_return false;
    }
    co_return true;
  }
  // Inode of every task of one queue type.
  static CoTryTask<std::set<InodeId>> inodesOf(GcManager &gc, Type type) {
    auto tasks = co_await entries(gc, type);
    CO_RETURN_ON_ERROR(tasks);
    std::set<InodeId> ids;
    for (const auto &entry : *tasks) {
      auto id = representative(entry.payload);
      if (!ids.insert(id).second) co_return makeError(MetaCode::kInconsistent, "duplicate GC task");
    }
    co_return ids;
  }
  static InodeId representative(const GcQueues::Payload &payload) {
    return std::visit(
        [](const auto &p) -> InodeId {
          using P = std::decay_t<decltype(p)>;
          if constexpr (std::is_same_v<P, GcPendingFile>)
            return p.inode;
          else if constexpr (std::is_same_v<P, GcFileBatch>)
            return p.files.front().id;
          else if constexpr (std::is_same_v<P, GcDirectory>)
            return p.directories.front().dir;
          else
            return p.dir;
        },
        payload);
  }
  static CoTryTask<void> migrate(GcManager &gc) { return gc.legacy_->migrate(); }
  static CoTryTask<bool> migratePage(GcManager &gc, const DirEntry &directory) {
    return gc.legacy_->migrateDirectory(directory);
  }
  static CoTryTask<DirEntry> cloneLegacyFiles(GcManager &gc, const DirEntry &first, size_t count, size_t pathSize = 0) {
    co_return co_await gc.runReadWrite([&](IReadWriteTransaction &txn) -> CoTryTask<DirEntry> {
      auto directory = co_await GcLegacyQueues::open(txn, legacyName(gc, 1));
      CO_RETURN_ON_ERROR(directory);
      auto inode = co_await first.loadInode(txn);
      CO_RETURN_ON_ERROR(inode);
      for (size_t i = 1; i < count; ++i) {
        auto id = co_await gc.idAlloc_->allocate();
        CO_RETURN_ON_ERROR(id);
        auto copy = *inode;
        copy.id = *id;
        CO_RETURN_ON_ERROR(co_await copy.store(txn));
        auto entry = DirEntry::newFile(first.parent, fmt::format("copy-{:04d}", i), *id);
        if (pathSize) entry.gcInfo = GcInfo{copy.acl.uid, Path(std::string(pathSize, 'x'))};
        CO_RETURN_ON_ERROR(co_await entry.store(txn));
      }
      co_return *directory;
    });
  }
  static CoTryTask<void> removeInode(GcManager &gc, InodeId id) {
    co_return co_await gc.runReadWrite(
        [&](IReadWriteTransaction &txn) -> CoTryTask<void> { co_return co_await Inode(id).remove(txn); });
  }
  static CoTryTask<std::vector<DirEntry>> legacyEntries(kv::IKVEngine &engine, std::string_view name) {
    auto txn = engine.createReadonlyTransaction();
    auto dir = co_await DirEntry::snapshotLoad(*txn, InodeId::gcRoot(), name);
    CO_RETURN_ON_ERROR(dir);
    if (!*dir) co_return std::vector<DirEntry>{};
    auto list = co_await DirEntryList::snapshotLoad(*txn, (**dir).id, "", 10000);
    CO_RETURN_ON_ERROR(list);
    co_return std::move(list->entries);
  }
  static CoTryTask<bool> inodeGone(kv::IKVEngine &engine, InodeId id) {
    auto txn = engine.createReadonlyTransaction();
    auto inode = co_await Inode::snapshotLoad(*txn, id);
    CO_RETURN_ON_ERROR(inode);
    co_return !inode->has_value();
  }
  static CoTryTask<bool> noChildren(kv::IKVEngine &engine, InodeId dir) {
    auto txn = engine.createReadonlyTransaction();
    auto list = co_await DirEntryList::snapshotLoad(*txn, dir, "", 1);
    CO_RETURN_ON_ERROR(list);
    co_return list->entries.empty();
  }
  // Poll a condition driven by the background runners.
  template <typename Pred>
  static CoTask<bool> waitUntil(Pred pred, std::chrono::seconds timeout = std::chrono::seconds(30)) {
    auto deadline = std::chrono::steady_clock::now() + timeout;
    while (true) {
      auto done = co_await pred();
      if (done.hasValue() && *done) co_return true;
      if (std::chrono::steady_clock::now() > deadline) co_return false;
      co_await folly::coro::sleep(10_ms);
    }
  }
  // Replace a queued task by the pre-v2 entry it would have come from. An empty name means the
  // local node's shard 1.
  static CoTryTask<DirEntry> makeLegacy(GcManager &gc,
                                        const GcQueues::Entry &entry,
                                        char prefix,
                                        Duration age,
                                        std::string name = "") {
    if (name.empty()) name = legacyName(gc, 1);
    co_return co_await gc.runReadWrite([&](IReadWriteTransaction &txn) -> CoTryTask<DirEntry> {
      auto dir = co_await DirEntry::load(txn, InodeId::gcRoot(), name);
      CO_RETURN_ON_ERROR(dir);
      if (!*dir) {
        auto id = co_await gc.idAlloc_->allocate();
        CO_RETURN_ON_ERROR(id);
        auto inode = Inode::newDirectory(*id, InodeId::gcRoot(), name, Acl::gcRoot(), Layout(), UtcTime::now());
        CO_RETURN_ON_ERROR(co_await inode.store(txn));
        dir->emplace(DirEntry::newDirectory(InodeId::gcRoot(), name, *id, inode.acl));
        CO_RETURN_ON_ERROR(co_await (**dir).store(txn));
      }
      CO_RETURN_ON_ERROR(co_await txn.clear(entry.taskKey));
      auto id = representative(entry.payload);
      auto inode = co_await Inode::load(txn, id);
      CO_RETURN_ON_ERROR(inode);
      if (!*inode) co_return makeError(MetaCode::kNotFound, "task inode missing");
      auto legacyName = fmt::format("{}-{:020d}-{}", prefix, (UtcTime::now() - age).toMicroseconds(), id.toHexString());
      auto old = (**inode).isDirectory() ? DirEntry::newDirectory((**dir).id, legacyName, id, (**inode).acl)
                                         : DirEntry::newFile((**dir).id, legacyName, id);
      // Older directory tasks use the inode owner's identity.
      if (prefix != 'd' && (**inode).isDirectory()) {
        old.gcInfo = (**inode).isBlobDir() ? GcInfo{(**inode).acl.uid, Path("blob")}
                                           : entry.as<GcDirectory>().directories.front().info;
      }
      auto value = LegacyGcEntryData{old.id, old.type, old.dirAcl, Uuid::zero(), old.gcInfo};
      CO_RETURN_ON_ERROR(co_await txn.set(old.packKey(), serde::serialize(value)));
      co_return old;
    });
  }
  // Create and unlink a file; the task it left in the new queues is turned into a legacy entry.
  static CoTryTask<DirEntry> legacyFile(GcManager &gc,
                                        MetaOperator &meta,
                                        std::string_view path,
                                        char prefix,
                                        Duration age,
                                        std::string name = "") {
    auto created = co_await meta.create({SUPER_USER, std::string(path), {}, O_RDONLY, p644});
    CO_RETURN_ON_ERROR(created);
    CO_RETURN_ON_ERROR(co_await meta.remove({SUPER_USER, std::string(path), AtFlags(), false}));
    auto tasks = co_await entries(gc, Type::EntryFile);
    CO_RETURN_ON_ERROR(tasks);
    auto task = std::find_if(tasks->begin(), tasks->end(), [&](const auto &entry) {
      return representative(entry.payload) == created->stat.id;
    });
    if (task == tasks->end()) co_return makeError(MetaCode::kInconsistent, "unlinked file was not queued");
    co_return co_await makeLegacy(gc, *task, prefix, age, std::move(name));
  }
};

TEST_F(TestGcLegacyQueues, MigrateEveryLegacyLaneAndRestartDelays) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    configure(config);
    auto engine = std::make_shared<GcCommitUnknownEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &meta = cluster.meta().getOperator();
    auto &gc = manual(cluster.meta().getGcManager());
    // Files spread over every legacy shard, including the historical shard 0; the third one carries
    // a timestamp two hours in the future, as a retried task of the old consumer would.
    std::vector<DirEntry> old;
    std::set<InodeId> files;
    for (size_t i = 0; i < 3; ++i) {
      auto task = co_await legacyFile(gc,
                                      meta,
                                      fmt::format("file{}", i),
                                      std::string("SfL")[i],
                                      i == 2 ? 0_s - 2_h : 2_h,
                                      legacyName(gc, i == 0 ? 0 : i + 1));
      CO_ASSERT_OK(task);
      files.insert(task->id);
      old.push_back(*task);
    }
    // Ordinary directories: a pre-gcInfo `d` task and two `b` (legacy batch) tasks, one still waiting.
    std::map<InodeId, GcInfo> dirs;
    std::optional<DirEntry> ordinary;
    for (auto name : {"ordinary", "batch", "waiting-batch"}) {
      CO_ASSERT_OK(co_await meta.mkdirs({SUPER_USER, name, p755, false}));
      CO_ASSERT_OK(co_await meta.create({SUPER_USER, fmt::format("{}/f", name), {}, O_RDONLY, p644}));
      CO_ASSERT_OK(co_await meta.remove({SUPER_USER, name, AtFlags(), true}));
      auto queued = co_await entries(gc, Type::EntryDir);
      CO_ASSERT_EQ(queued->size(), 1);
      dirs[queued->front().as<GcDirectory>().directories.front().dir] =
          queued->front().as<GcDirectory>().directories.front().info;
      auto task = co_await makeLegacy(gc,
                                      queued->front(),
                                      std::string_view(name) == "ordinary" ? 'd' : 'b',
                                      std::string_view(name) == "waiting-batch" ? 0_s : 2_h);
      CO_ASSERT_OK(task);
      if (std::string_view(name) == "ordinary") ordinary = *task;
      old.push_back(*task);
    }
    CO_ASSERT_OK(co_await meta.mkdirs({SUPER_USER, "blob", p755, false, std::nullopt, true}));
    CO_ASSERT_OK(co_await meta.remove({SUPER_USER, "blob", AtFlags(), true}));
    auto blobs = co_await entries(gc, Type::EntryBlob);
    CO_ASSERT_EQ(blobs->size(), 1);
    auto blob = co_await makeLegacy(gc, blobs->front(), 'B', 2_h, legacyName(gc, 4));
    CO_ASSERT_OK(blob);
    old.push_back(*blob);
    // A directory of a node that is not this one is never touched, whatever its content.
    auto foreign = co_await legacyFile(gc, meta, "foreign", 'S', 2_h, std::string(kForeignDirectory));
    CO_ASSERT_OK(foreign);
    // No timestamp or prefix is needed: the value and inode identify the task.
    auto change = engine->createReadWriteTransaction();
    auto value = co_await change->get(old.front().packKey());
    CO_ASSERT_OK(value);
    CO_ASSERT_OK(co_await change->clear(old.front().packKey()));
    old.front().name = "opaque-legacy-task";
    CO_ASSERT_OK(co_await change->set(old.front().packKey(), **value));
    CO_ASSERT_OK(co_await change->commit());
    // The first migrating transaction durably commits but reports an unknown result.
    engine->failClear.withWLock([&](auto &key) { key = old.front().packKey(); });
    auto migrationStart = UtcTime::now();
    CO_ASSERT_OK(co_await migrate(gc));
    CO_ASSERT_OK(co_await migrate(gc));
    for (size_t shard = 0; shard < kLegacyShards; ++shard) {
      auto remaining = co_await legacyEntries(*engine, legacyName(gc, shard));
      CO_ASSERT_OK(remaining);
      CO_ASSERT_TRUE(remaining->empty()) << shard;  // Even future and unexpired legacy tasks migrate now.
    }
    auto untouched = co_await legacyEntries(*engine, kForeignDirectory);
    CO_ASSERT_OK(untouched);
    CO_ASSERT_EQ(untouched->size(), 1);
    CO_ASSERT_EQ(untouched->front().id, foreign->id);
    // Every task arrived exactly once, in the queue of its kind, with its payload intact.
    auto pending = co_await inodesOf(gc, Type::EntryFile);
    CO_ASSERT_OK(pending);
    CO_ASSERT_EQ(*pending, files);
    auto migratedDirs = co_await entries(gc, Type::EntryDir);
    CO_ASSERT_OK(migratedDirs);
    CO_ASSERT_EQ(migratedDirs->size(), dirs.size());
    for (const auto &entry : *migratedDirs) {
      const auto &task = entry.as<GcDirectory>().directories.front();
      CO_ASSERT_TRUE(dirs.contains(task.dir));
      if (task.dir == ordinary->id) {
        // No gcInfo in the legacy record: the owner of the removed directory stands in.
        CO_ASSERT_EQ(task.info.user, ordinary->dirAcl->uid);
        CO_ASSERT_TRUE(task.info.origPath.empty());
      } else {
        CO_ASSERT_EQ(task.info, dirs.at(task.dir));
      }
    }
    auto ready = co_await entries(gc, Type::ExecDir);
    CO_ASSERT_TRUE(ready->empty());
    blobs = co_await entries(gc, Type::EntryBlob);
    CO_ASSERT_EQ(blobs->size(), 1);
    CO_ASSERT_EQ(blobs->front().as<GcBlob>().dir, blob->id);
    CO_ASSERT_FALSE(blobs->front().as<GcBlob>().sweepStarted);
    auto retries = co_await entries(gc, Type::Retry);
    CO_ASSERT_TRUE(retries->empty());
    for (auto type : {Type::EntryFile, Type::EntryDir, Type::EntryBlob}) {
      auto migrated = co_await entries(gc, type);
      CO_ASSERT_OK(migrated);
      for (const auto &entry : *migrated) CO_ASSERT_GE(*GcQueues::timeOf(entry), migrationStart);
    }
  }());
}

TEST_F(TestGcLegacyQueues, RestartMigratesOwnLegacyQueue) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    configure(config);
    auto engine = std::make_shared<tests::UntrackedTestMemKVEngine>();
    InodeId file;
    DirEntry foreign;
    {
      auto cluster = MockCluster::create(engine, config);
      auto &meta = cluster.meta().getOperator();
      auto &gc = manual(cluster.meta().getGcManager());
      auto task = co_await legacyFile(gc, meta, "old", 'S', 2_h, legacyName(gc, 3));
      CO_ASSERT_OK(task);
      file = task->id;
      auto other = co_await legacyFile(gc, meta, "other", 'S', 2_h, std::string(kForeignDirectory));
      CO_ASSERT_OK(other);
      foreign = *other;
    }
    // Legacy queues are never executed directly: a restarted node migrates them in the background.
    config.mock_meta().gc().set_scan_interval(0_ms);
    {
      auto cluster = MockCluster::create(engine, config);
      CO_ASSERT_TRUE(co_await waitUntil([&]() { return inodeGone(*engine, file); }));
      auto remaining = co_await legacyEntries(*engine, legacyName(cluster.meta().getGcManager(), 3));
      CO_ASSERT_OK(remaining);
      CO_ASSERT_TRUE(remaining->empty());
      // The other node's task is still there, and so is its inode.
      auto untouched = co_await legacyEntries(*engine, kForeignDirectory);
      CO_ASSERT_OK(untouched);
      CO_ASSERT_EQ(untouched->size(), 1);
      auto kept = co_await inodeGone(*engine, foreign.id);
      CO_ASSERT_OK(kept);
      CO_ASSERT_FALSE(*kept);
    }
  }());
}

TEST_F(TestGcLegacyQueues, CorruptLegacyDirectoryDoesNotBlockOthers) {
  runWithExpectedCorruption([&]() -> CoTask<void> {
    MockCluster::Config config;
    configure(config);
    auto engine = std::make_shared<tests::UntrackedTestMemKVEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &meta = cluster.meta().getOperator();
    auto &gc = manual(cluster.meta().getGcManager());
    auto bad = co_await legacyFile(gc, meta, "bad", 'S', 2_h, legacyName(gc, 0));
    auto good = co_await legacyFile(gc, meta, "good", 'S', 2_h, legacyName(gc, 1));
    CO_ASSERT_OK(bad);
    CO_ASSERT_OK(good);
    auto txn = engine->createReadWriteTransaction();
    CO_ASSERT_OK(co_await txn->set(bad->packKey(), "invalid-value"));
    CO_ASSERT_OK(co_await txn->commit());
    CO_ASSERT_OK(co_await migrate(gc));
    auto read = engine->createReadonlyTransaction();
    auto source = co_await DirEntry::load(*read, good->parent, good->name);
    CO_ASSERT_OK(source);
    CO_ASSERT_FALSE(source->has_value());
    auto preserved = co_await read->get(bad->packKey());
    CO_ASSERT_OK(preserved);
    CO_ASSERT_EQ(**preserved, "invalid-value");
    auto tasks = co_await entries(gc, Type::EntryFile);
    CO_ASSERT_EQ(tasks->size(), 1);
    CO_ASSERT_EQ(tasks->front().as<GcPendingFile>().inode, good->id);
  });
}

TEST_F(TestGcLegacyQueues, CorruptDirectoryEntriesPreserveTasksUntilRepaired) {
  runWithExpectedCorruption([&]() -> CoTask<void> {
    MockCluster::Config config;
    configure(config);
    config.mock_meta().gc().set_scan_batch(1);
    auto engine = std::make_shared<tests::UntrackedTestMemKVEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &meta = cluster.meta().getOperator();
    auto &gc = manual(cluster.meta().getGcManager());
    auto bad = co_await legacyFile(gc, meta, "bad", 'S', 2_h, legacyName(gc, 0));
    auto good = co_await legacyFile(gc, meta, "good", 'S', 2_h, legacyName(gc, 1));
    auto foreign = co_await legacyFile(gc, meta, "foreign", 'S', 2_h, std::string(kForeignDirectory));
    CO_ASSERT_OK(bad);
    CO_ASSERT_OK(good);
    CO_ASSERT_OK(foreign);

    // Discovery uses the normal directory listing contract: undecodable entries fail the
    // listing. Nothing is migrated from a partial listing, including otherwise healthy queues.
    auto badKey = DirEntry::packKey(InodeId::gcRoot(), legacyName(gc, 0));
    auto foreignKey = DirEntry::packKey(InodeId::gcRoot(), kForeignDirectory);
    auto txn = engine->createReadWriteTransaction();
    auto localValue = co_await txn->get(badKey);
    auto foreignValue = co_await txn->get(foreignKey);
    CO_ASSERT_OK(localValue);
    CO_ASSERT_OK(foreignValue);
    CO_ASSERT_TRUE(localValue->has_value());
    CO_ASSERT_TRUE(foreignValue->has_value());
    CO_ASSERT_OK(co_await txn->set(badKey, "invalid-local-directory"));
    CO_ASSERT_OK(co_await txn->set(foreignKey, "invalid-foreign-directory"));
    CO_ASSERT_OK(co_await txn->commit());
    CO_ASSERT_ERROR(co_await migrate(gc), StatusCode::kDataCorruption);

    auto read = engine->createReadonlyTransaction();
    for (const auto &entry : {*bad, *good, *foreign}) {
      auto source = co_await read->get(entry.packKey());
      CO_ASSERT_OK(source);
      CO_ASSERT_TRUE(source->has_value());
    }
    auto tasks = co_await entries(gc, Type::EntryFile);
    CO_ASSERT_OK(tasks);
    CO_ASSERT_TRUE(tasks->empty());

    // A malformed entry owned by another node has the same listing failure behavior.
    auto repair = engine->createReadWriteTransaction();
    CO_ASSERT_OK(co_await repair->set(badKey, **localValue));
    CO_ASSERT_OK(co_await repair->commit());
    CO_ASSERT_ERROR(co_await migrate(gc), StatusCode::kDataCorruption);
    repair = engine->createReadWriteTransaction();
    CO_ASSERT_OK(co_await repair->set(foreignKey, **foreignValue));
    CO_ASSERT_OK(co_await repair->commit());
    CO_ASSERT_OK(co_await migrate(gc));
    auto pending = co_await inodesOf(gc, Type::EntryFile);
    CO_ASSERT_OK(pending);
    CO_ASSERT_EQ(*pending, (std::set<InodeId>{bad->id, good->id}));
    auto untouched = co_await legacyEntries(*engine, kForeignDirectory);
    CO_ASSERT_OK(untouched);
    CO_ASSERT_EQ(untouched->size(), 1);
    CO_ASSERT_EQ(untouched->front().id, foreign->id);
  });
}

TEST_F(TestGcLegacyQueues, DrainedDirectoryIsRevisitedOnNextMigration) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    configure(config);
    auto engine = std::make_shared<tests::UntrackedTestMemKVEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &meta = cluster.meta().getOperator();
    auto &gc = manual(cluster.meta().getGcManager());
    auto first = co_await legacyFile(gc, meta, "first", 'S', 2_h);
    CO_ASSERT_OK(first);
    CO_ASSERT_OK(co_await migrate(gc));
    auto pending = co_await inodesOf(gc, Type::EntryFile);
    CO_ASSERT_EQ(*pending, std::set<InodeId>{first->id});
    // During a rolling upgrade a node still on the old binary keeps writing into this directory.
    auto second = co_await legacyFile(gc, meta, "second", 'S', 2_h);
    CO_ASSERT_OK(second);
    auto remaining = co_await legacyEntries(*engine, legacyName(gc, 1));
    CO_ASSERT_OK(remaining);
    CO_ASSERT_EQ(remaining->size(), 1);
    CO_ASSERT_OK(co_await migrate(gc));
    remaining = co_await legacyEntries(*engine, legacyName(gc, 1));
    CO_ASSERT_OK(remaining);
    CO_ASSERT_TRUE(remaining->empty());
    pending = co_await inodesOf(gc, Type::EntryFile);
    CO_ASSERT_EQ(*pending, (std::set<InodeId>{first->id, second->id}));
  }());
}

TEST_F(TestGcLegacyQueues, MultiPageMigrationKeepsEveryTask) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    configure(config);
    config.mock_meta().gc().set_scan_batch(2);
    auto engine = std::make_shared<tests::UntrackedTestMemKVEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &meta = cluster.meta().getOperator();
    auto &gc = manual(cluster.meta().getGcManager());
    std::set<InodeId> files;
    for (size_t i = 0; i < 7; ++i) {
      auto task =
          co_await legacyFile(gc, meta, fmt::format("f{}", i), std::string("SfL")[i % 3], 2_h, legacyName(gc, 0));
      CO_ASSERT_OK(task);
      files.insert(task->id);
    }
    // One invocation keeps moving bounded pages until the backlog is drained.
    CO_ASSERT_OK(co_await migrate(gc));
    auto remaining = co_await legacyEntries(*engine, legacyName(gc, 0));
    CO_ASSERT_OK(remaining);
    CO_ASSERT_TRUE(remaining->empty());
    auto pending = co_await inodesOf(gc, Type::EntryFile);
    CO_ASSERT_EQ(*pending, files);
  }());
}

TEST_F(TestGcLegacyQueues, FileWithoutInodeIsPreserved) {
  runWithExpectedCorruption([&]() -> CoTask<void> {
    MockCluster::Config config;
    configure(config);
    auto engine = std::make_shared<tests::UntrackedTestMemKVEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &meta = cluster.meta().getOperator();
    auto &gc = manual(cluster.meta().getGcManager());
    auto before = co_await legacyFile(gc, meta, "before", 'S', 2_h);
    CO_ASSERT_OK(before);
    auto legacy = co_await legacyFile(gc, meta, "gone", 'S', 2_h);
    CO_ASSERT_OK(legacy);
    auto healthy = co_await legacyFile(gc, meta, "healthy", 'S', 2_h);
    CO_ASSERT_OK(healthy);
    CO_ASSERT_OK(co_await removeInode(gc, legacy->id));
    CO_ASSERT_OK(co_await migrate(gc));
    auto queued = co_await entries(gc, Type::EntryFile);
    CO_ASSERT_OK(queued);
    CO_ASSERT_TRUE(queued->empty());
    auto remaining = co_await legacyEntries(*engine, legacyName(gc, 1));
    CO_ASSERT_OK(remaining);
    // Corruption aborts the entire page, including the healthy task in the same directory.
    CO_ASSERT_EQ(remaining->size(), 3);
    std::set<InodeId> preserved;
    for (const auto &entry : *remaining) preserved.insert(entry.id);
    CO_ASSERT_EQ(preserved, (std::set<InodeId>{before->id, legacy->id, healthy->id}));
  });
}

TEST_F(TestGcLegacyQueues, DirectoryWithoutInodeIsPreserved) {
  runWithExpectedCorruption([&]() -> CoTask<void> {
    MockCluster::Config config;
    configure(config);
    auto engine = std::make_shared<tests::UntrackedTestMemKVEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &meta = cluster.meta().getOperator();
    auto &gc = manual(cluster.meta().getGcManager());
    auto dir = co_await meta.mkdirs({SUPER_USER, "gone", p755, false});
    CO_ASSERT_OK(dir);
    auto file = co_await meta.create({SUPER_USER, "gone/f", {}, O_RDONLY, p644});
    CO_ASSERT_OK(file);
    CO_ASSERT_OK(co_await meta.remove({SUPER_USER, "gone", AtFlags(), true}));
    auto queued = co_await entries(gc, Type::EntryDir);
    CO_ASSERT_EQ(queued->size(), 1);
    auto legacy = co_await makeLegacy(gc, queued->front(), 'd', 2_h);
    CO_ASSERT_OK(legacy);
    // V1 removes the task and inode atomically. This is corruption, not commit ambiguity.
    CO_ASSERT_OK(co_await removeInode(gc, dir->stat.id));
    CO_ASSERT_OK(co_await migrate(gc));
    queued = co_await entries(gc, Type::EntryDir);
    CO_ASSERT_OK(queued);
    CO_ASSERT_TRUE(queued->empty());
    auto remaining = co_await legacyEntries(*engine, legacyName(gc, 1));
    CO_ASSERT_OK(remaining);
    CO_ASSERT_EQ(remaining->size(), 1);
    CO_ASSERT_EQ(remaining->front().id, dir->stat.id);
    auto children = co_await noChildren(*engine, dir->stat.id);
    CO_ASSERT_OK(children);
    CO_ASSERT_FALSE(*children);
    auto childGone = co_await inodeGone(*engine, file->stat.id);
    CO_ASSERT_OK(childGone);
    CO_ASSERT_FALSE(*childGone);
  });
}

TEST_F(TestGcLegacyQueues, LegacyBatchDirectoryIsReclaimedEndToEnd) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    configure(config);
    auto engine = std::make_shared<tests::UntrackedTestMemKVEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &meta = cluster.meta().getOperator();
    auto &storage = cluster.meta().getStorageClient();
    auto &gc = manual(cluster.meta().getGcManager());
    // A legacy batch directory: small files with data left in place, the directory unlinked.
    auto dir = co_await meta.mkdirs({SUPER_USER, "batch", p755, false});
    CO_ASSERT_OK(dir);
    std::vector<InodeId> inodes;
    for (size_t i = 0; i < 5; ++i) {
      auto file = co_await meta.create({SUPER_USER, fmt::format("batch/f{}", i), {}, O_RDONLY, p644});
      CO_ASSERT_OK(file);
      co_await randomWrite(meta, storage, file->stat, 0, 4096);
      inodes.push_back(file->stat.id);
    }
    CO_ASSERT_OK(co_await meta.remove({SUPER_USER, "batch", AtFlags(), true}));
    auto queued = co_await entries(gc, Type::EntryDir);
    CO_ASSERT_EQ(queued->size(), 1);
    CO_ASSERT_OK(co_await makeLegacy(gc, queued->front(), 'b', 2_h, legacyName(gc, 2)));
    // And a single file with data in the small-file lane.
    auto loose = co_await meta.create({SUPER_USER, "loose", {}, O_RDONLY, p644});
    CO_ASSERT_OK(loose);
    co_await randomWrite(meta, storage, loose->stat, 0, 4096);
    CO_ASSERT_OK(co_await meta.remove({SUPER_USER, "loose", AtFlags(), false}));
    auto pending = co_await entries(gc, Type::EntryFile);
    CO_ASSERT_EQ(pending->size(), 1);
    CO_ASSERT_OK(co_await makeLegacy(gc, pending->front(), 'S', 2_h, legacyName(gc, 0)));
    inodes.push_back(loose->stat.id);
    auto chunks = co_await queryTotalChunks(storage, *cluster.mgmtdClient());
    CO_ASSERT_OK(chunks);
    CO_ASSERT_GT(*chunks, 0);
    config.mock_meta().gc().set_scan_interval(0_ms);
    resume(gc);
    auto reclaimed = co_await waitUntil([&]() -> CoTryTask<bool> {
      for (auto id : inodes) {
        auto gone = co_await inodeGone(*engine, id);
        CO_RETURN_ON_ERROR(gone);
        if (!*gone) co_return false;
      }
      auto root = co_await inodeGone(*engine, dir->stat.id);
      CO_RETURN_ON_ERROR(root);
      auto queues = co_await queuesEmpty(gc);
      CO_RETURN_ON_ERROR(queues);
      auto left = co_await queryTotalChunks(storage, *cluster.mgmtdClient());
      CO_RETURN_ON_ERROR(left);
      co_return *root && *queues && *left == 0;
    });
    CO_ASSERT_TRUE(reclaimed);
    for (size_t shard = 0; shard < kLegacyShards; ++shard) {
      auto remaining = co_await legacyEntries(*engine, legacyName(gc, shard));
      CO_ASSERT_OK(remaining);
      CO_ASSERT_TRUE(remaining->empty()) << shard;
    }
  }());
}

TEST_F(TestGcLegacyQueues, OpenRejectsMismatchedInodeTypes) {
  for (bool symlink : {false, true}) {
    SCOPED_TRACE(symlink);
    runWithExpectedCorruption([&]() -> CoTask<void> {
      MockCluster::Config config;
      configure(config);
      auto engine = std::make_shared<tests::UntrackedTestMemKVEngine>();
      auto cluster = MockCluster::create(engine, config);
      auto &meta = cluster.meta().getOperator();
      auto &gc = manual(cluster.meta().getGcManager());
      auto task = co_await legacyFile(gc, meta, "file", 'S', 2_h);
      CO_ASSERT_OK(task);
      auto txn = engine->createReadWriteTransaction();
      auto directory = co_await DirEntry::load(*txn, InodeId::gcRoot(), legacyName(gc, 1));
      CO_ASSERT_OK(directory);
      CO_ASSERT_TRUE(directory->has_value());
      auto file = co_await task->loadInode(*txn);
      CO_ASSERT_OK(file);
      auto corrupt = symlink ? Inode::newSymlink((**directory).id, Path("file"), Uid(0), Gid(0), UtcTime::now())
                             : Inode::newFile((**directory).id, file->acl, file->asFile().layout, UtcTime::now());
      CO_ASSERT_OK(co_await corrupt.store(*txn));
      CO_ASSERT_OK(co_await txn->commit());
      auto read = engine->createReadWriteTransaction();
      // loadInode checks the type before open can access asDirectory().
      CO_ASSERT_ERROR(co_await GcLegacyQueues::open(*read, legacyName(gc, 1)), MetaCode::kInconsistent);
      CO_ASSERT_ERROR(co_await migratePage(gc, **directory), MetaCode::kInconsistent);
      auto preserved = co_await read->get(task->packKey());
      CO_ASSERT_OK(preserved);
      CO_ASSERT_TRUE(preserved->has_value());
    });
  }
}

TEST_F(TestGcLegacyQueues, MigrationRechecksDiscoveredDirectory) {
  for (int mutation = 0; mutation < 3; ++mutation) {
    SCOPED_TRACE(mutation);
    auto test = [&]() -> CoTask<void> {
      MockCluster::Config config;
      configure(config);
      auto engine = std::make_shared<tests::UntrackedTestMemKVEngine>();
      auto cluster = MockCluster::create(engine, config);
      auto &meta = cluster.meta().getOperator();
      auto &gc = manual(cluster.meta().getGcManager());
      auto task = co_await legacyFile(gc, meta, "file", 'S', 2_h);
      CO_ASSERT_OK(task);
      auto txn = engine->createReadWriteTransaction();
      auto directory = co_await GcLegacyQueues::open(*txn, legacyName(gc, 1));
      CO_ASSERT_OK(directory);
      if (mutation == 0) {
        CO_ASSERT_OK(co_await directory->remove(*txn));
      } else if (mutation == 1) {
        // Recreate the same queue name with a different live directory inode.
        auto replacement = *directory;
        replacement.id = InodeId(directory->id.u64() + 1000000);
        auto inode = Inode::newDirectory(replacement.id,
                                         InodeId::gcRoot(),
                                         replacement.name,
                                         Acl::gcRoot(),
                                         Layout(),
                                         UtcTime::now());
        CO_ASSERT_OK(co_await inode.store(*txn));
        CO_ASSERT_OK(co_await replacement.store(*txn));
      } else {
        auto inode = co_await directory->loadInode(*txn);
        CO_ASSERT_OK(inode);
        inode->nlink = 0;
        CO_ASSERT_OK(co_await inode->store(*txn));
      }
      CO_ASSERT_OK(co_await txn->commit());
      auto result = co_await migratePage(gc, *directory);
      CO_ASSERT_ERROR(result, mutation == 0 ? MetaCode::kNotFound : MetaCode::kInconsistent);
      auto read = engine->createReadonlyTransaction();
      auto preserved = co_await read->get(task->packKey());
      CO_ASSERT_OK(preserved);
      CO_ASSERT_TRUE(preserved->has_value());
      auto pending = co_await entries(gc, Type::EntryFile);
      CO_ASSERT_OK(pending);
      CO_ASSERT_TRUE(pending->empty());
    };
    if (mutation == 0) {
      folly::coro::blockingWait(test());
    } else {
      runWithExpectedCorruption(test);
    }
  }
}

TEST_F(TestGcLegacyQueues, DirectoryRemovalDuringMigrationConflicts) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    configure(config);
    auto engine = std::make_shared<GcInterleaveEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &meta = cluster.meta().getOperator();
    auto &gc = manual(cluster.meta().getGcManager());
    auto task = co_await legacyFile(gc, meta, "file", 'S', 2_h);
    CO_ASSERT_OK(task);
    auto txn = engine->createReadWriteTransaction();
    auto directory = co_await GcLegacyQueues::open(*txn, legacyName(gc, 1));
    CO_ASSERT_OK(directory);
    engine->setHook(GcInterleaveEngine::Point::BeforeClear, task->packKey(), [&]() -> CoTryTask<void> {
      auto replace = engine->createReadWriteTransaction();
      CO_RETURN_ON_ERROR(co_await directory->remove(*replace));
      co_return co_await replace->commit();
    });
    CO_ASSERT_ERROR(co_await migratePage(gc, *directory), MetaCode::kNotFound);
    auto read = engine->createReadonlyTransaction();
    auto preserved = co_await read->get(task->packKey());
    CO_ASSERT_OK(preserved);
    CO_ASSERT_TRUE(preserved->has_value());
    auto pending = co_await entries(gc, Type::EntryFile);
    CO_ASSERT_OK(pending);
    CO_ASSERT_TRUE(pending->empty());
  }());
}

TEST_F(TestGcLegacyQueues, ConfigurableTransferBatchMigratesMoreThan128) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    configure(config);
    config.mock_meta().gc().set_scan_batch(512);
    config.mock_meta().gc().set_transfer_batch_size(256);
    auto engine = std::make_shared<tests::UntrackedTestMemKVEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &meta = cluster.meta().getOperator();
    auto &gc = manual(cluster.meta().getGcManager());
    auto task = co_await legacyFile(gc, meta, "file", 'S', 2_h);
    CO_ASSERT_OK(task);
    auto directory = co_await cloneLegacyFiles(gc, *task, 200);
    CO_ASSERT_OK(directory);
    auto drained = co_await migratePage(gc, *directory);
    CO_ASSERT_OK(drained);
    CO_ASSERT_TRUE(*drained);
    auto pending = co_await entries(gc, Type::EntryFile);
    CO_ASSERT_OK(pending);
    CO_ASSERT_EQ(pending->size(), 200);
  }());
}

TEST_F(TestGcLegacyQueues, TransferByteBudgetPreservesRemainingTasks) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    configure(config);
    config.mock_meta().gc().set_scan_batch(512);
    config.mock_meta().gc().set_transfer_batch_size(256);
    auto engine = std::make_shared<tests::UntrackedTestMemKVEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &meta = cluster.meta().getOperator();
    auto &gc = manual(cluster.meta().getGcManager());
    auto task = co_await legacyFile(gc, meta, "file", 'S', 2_h);
    CO_ASSERT_OK(task);
    auto directory = co_await cloneLegacyFiles(gc, *task, 40, 32 * 1024);
    CO_ASSERT_OK(directory);
    auto drained = co_await migratePage(gc, *directory);
    CO_ASSERT_OK(drained);
    CO_ASSERT_FALSE(*drained);
    auto pending = co_await entries(gc, Type::EntryFile);
    auto remaining = co_await legacyEntries(*engine, directory->name);
    CO_ASSERT_OK(pending);
    CO_ASSERT_OK(remaining);
    CO_ASSERT_GT(pending->size(), 0);
    CO_ASSERT_GT(remaining->size(), 0);
    CO_ASSERT_EQ(pending->size() + remaining->size(), 40);
    CO_ASSERT_OK(co_await migrate(gc));
    pending = co_await entries(gc, Type::EntryFile);
    remaining = co_await legacyEntries(*engine, directory->name);
    CO_ASSERT_OK(pending);
    CO_ASSERT_OK(remaining);
    CO_ASSERT_EQ(pending->size(), 40);
    CO_ASSERT_TRUE(remaining->empty());
  }());
}

TEST_F(TestGcLegacyQueues, StorageReadFailuresDoNotReportCorruption) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    configure(config);
    auto engine = std::make_shared<LegacyReadFailureEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &meta = cluster.meta().getOperator();
    auto &gc = manual(cluster.meta().getGcManager());
    auto task = co_await legacyFile(gc, meta, "file", 'S', 2_h);
    CO_ASSERT_OK(task);
    auto txn = engine->createReadWriteTransaction();
    auto directory = co_await GcLegacyQueues::open(*txn, legacyName(gc, 1));
    CO_ASSERT_OK(directory);
    engine->failDiscovery = true;
    CO_ASSERT_ERROR(co_await migrate(gc), StatusCode::kIOError);
    engine->failDiscovery = false;
    engine->inodeKey = Inode::packKey(task->id);
    engine->failInode = true;
    CO_ASSERT_ERROR(co_await migratePage(gc, *directory), StatusCode::kIOError);
    engine->failInode = false;
    auto remaining = co_await legacyEntries(*engine, directory->name);
    CO_ASSERT_OK(remaining);
    CO_ASSERT_EQ(remaining->size(), 1);
    CO_ASSERT_EQ(remaining->front().id, task->id);
    CO_ASSERT_OK(co_await migratePage(gc, *directory));
    remaining = co_await legacyEntries(*engine, directory->name);
    CO_ASSERT_OK(remaining);
    CO_ASSERT_TRUE(remaining->empty());
    auto pending = co_await entries(gc, Type::EntryFile);
    CO_ASSERT_OK(pending);
    CO_ASSERT_EQ(pending->size(), 1);
    CO_ASSERT_EQ(pending->front().as<GcPendingFile>().inode, task->id);
  }());
}

TEST_F(TestGcLegacyQueues, InvalidPersistedDirectoryAclIsCorruption) {
  for (bool corruptDirectory : {false, true}) {
    SCOPED_TRACE(corruptDirectory);
    runWithExpectedCorruption([&]() -> CoTask<void> {
      MockCluster::Config config;
      configure(config);
      auto engine = std::make_shared<tests::UntrackedTestMemKVEngine>();
      auto cluster = MockCluster::create(engine, config);
      auto &meta = cluster.meta().getOperator();
      auto &gc = manual(cluster.meta().getGcManager());
      auto task = co_await legacyFile(gc, meta, "file", 'S', 2_h);
      CO_ASSERT_OK(task);
      auto txn = engine->createReadWriteTransaction();
      auto directory = co_await GcLegacyQueues::open(*txn, legacyName(gc, 1));
      CO_ASSERT_OK(directory);
      auto broken = corruptDirectory ? *directory : *task;
      if (corruptDirectory)
        broken.dirAcl.reset();
      else
        broken.dirAcl = Acl::gcRoot();
      // The bytes decode successfully, but type and dirAcl disagree.
      auto value = serde::serialize(broken.data());
      CO_ASSERT_OK(co_await txn->set(broken.packKey(), value));
      CO_ASSERT_OK(co_await txn->commit());
      if (corruptDirectory) {
        auto read = engine->createReadWriteTransaction();
        CO_ASSERT_ERROR(co_await GcLegacyQueues::open(*read, directory->name), MetaCode::kInconsistent);
      }
      CO_ASSERT_ERROR(co_await migratePage(gc, corruptDirectory ? broken : *directory), MetaCode::kInconsistent);
      auto read = engine->createReadonlyTransaction();
      auto persisted = co_await read->get(broken.packKey());
      CO_ASSERT_OK(persisted);
      CO_ASSERT_TRUE(persisted->has_value());
      CO_ASSERT_EQ(**persisted, value);
      auto remaining = co_await read->get(task->packKey());
      CO_ASSERT_OK(remaining);
      CO_ASSERT_TRUE(remaining->has_value());
      auto pending = co_await entries(gc, Type::EntryFile);
      CO_ASSERT_OK(pending);
      CO_ASSERT_TRUE(pending->empty());
    });
  }
}

}  // namespace hf3fs::meta::server
