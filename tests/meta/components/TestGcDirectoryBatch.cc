#include <algorithm>
#include <fcntl.h>
#include <folly/ScopeGuard.h>
#include <folly/Synchronized.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/CurrentExecutor.h>
#include <folly/experimental/coro/GtestHelpers.h>
#include <folly/experimental/coro/Sleep.h>
#include <folly/logging/LogCategory.h>
#include <folly/logging/LogHandler.h>
#include <folly/logging/LogHandlerConfig.h>
#include <folly/logging/LogMessage.h>
#include <folly/logging/LoggerDB.h>
#include <functional>
#include <gtest/gtest.h>
#include <limits>
#include <linux/fs.h>
#include <map>
#include <memory>
#include <numeric>
#include <set>
#include <string>
#include <vector>

#include "common/monitor/Monitor.h"
#include "meta/components/GcLegacyQueues.h"
#include "meta/components/GcManager.h"
#include "meta/components/GcQueues.h"
#include "tests/GtestHelpers.h"
#include "tests/meta/MetaTestBase.h"

namespace hf3fs::meta::server {

namespace {
// gc_batch_read_concurrent used by these tests: child inodes read ahead of their mutations.
constexpr size_t kPrefetchWindow = 4;

uint64_t collectEnqueuedFiles() {
  std::vector<monitor::Sample> samples;
  monitor::Monitor::getDefaultInstance().getCollector().collectAll(0, samples, false);
  uint64_t files = 0;
  for (const auto &sample : samples) {
    if (sample.name == "meta_server.gc_files_enqueued" && sample.isNumber()) files += sample.number();
  }
  return files;
}

// Directory GC progress records, in the order they were logged.
class GcProgressLog final : public folly::LogHandler {
 public:
  void handleMessage(const folly::LogMessage &message, const folly::LogCategory *) override {
    messages_.wlock()->push_back(message.getMessage());
  }
  void flush() override {}
  folly::LogHandlerConfig getConfig() const override { return folly::LogHandlerConfig("gc_progress_test"); }
  std::vector<std::string> messages() const { return *messages_.rlock(); }

 private:
  folly::Synchronized<std::vector<std::string>> messages_;
};
}  // namespace

// Observe durable deletions, not traversal helpers: a batch must really remove multiple
// directories in one commit. Fault injection also distinguishes rolled-back attempts from
// commits whose acknowledgement was lost.
class GcDirectoryBatchEngine : public kv::MemKVEngine {
 public:
  enum class Failure { None, Conflict, MaybeCommitted };
  struct Observation {
    std::set<std::string> watched;
    std::string taskKey;
    // Every GC transaction validates the root inode; root retirement, a missing root and the first
    // batch after a renewed quota read the task key.
    std::string rootKey;
    std::vector<std::set<std::string>> commits;
    std::vector<std::map<std::string, size_t>> taskReads;
    // Task key reads per committed GC transaction, aligned with taskReads.
    std::vector<size_t> taskKeyReads;
    std::vector<std::set<std::string>> taskSnapshotReads;
    std::string changedDentryKey;
    size_t changedReadsMax = std::numeric_limits<size_t>::max();
    size_t changedReads = 0;
    std::string singleEntryPagePrefix;
    struct Listing {
      size_t requests = 0;
      size_t rows = 0;
    };
    std::map<std::string, Listing> listings;
    bool watchRanges = false;
    std::string stopRangeWatchAtClear;
    // Number of durable deletion commits before the first tracked read of each (lo, hi] range.
    std::map<std::pair<std::string, std::string>, size_t> rangeReads;
    std::set<std::string, std::less<>> yieldReadKeys;
    size_t activeReads = 0;
    size_t peakReads = 0;
    std::string slowReadKey;
    bool slowReadInjected = false;
    size_t taskCommits = 0;
    size_t attempts = 0;
    size_t failAttempt = 0;
    Failure failure = Failure::None;
    bool injected = false;
    // Lose the reply of the first commit that clears this watched key.
    std::string loseReplyOnClear;
    // Empty bounded listings from a directory's first name: an owner whose own names are gone
    // while other units still hold the rest of the directory.
    size_t parkedListings = 0;
  };
  folly::Synchronized<Observation> observation;
  std::function<void()> afterFirstRangeRead;
  std::function<CoTryTask<void>()> afterFirstDeletionCommit;
  // Called after every deletion commit with the number of such commits so far.
  std::function<CoTryTask<void>(size_t)> afterDeletionCommit;

  std::unique_ptr<kv::IReadWriteTransaction> createReadWriteTransaction() override {
    return std::make_unique<tests::UntrackedTestTransaction<Transaction>>(*this);
  }

 private:
  class Transaction : public kv::MemTransaction {
   public:
    explicit Transaction(GcDirectoryBatchEngine &engine)
        : MemTransaction(engine.getKV()),
          engine_(engine) {}

    CoTryTask<std::optional<String>> get(std::string_view key) override {
      engine_.observation.withWLock([&](const auto &o) {
        sourceRead_ |= key == o.taskKey || key == o.rootKey;
        if (sourceRead_ && o.watched.contains(std::string(key))) ++reads_[std::string(key)];
        taskKeyReads_ += key == o.taskKey;
      });
      co_await delayRead(key);
      auto result = co_await MemTransaction::get(key);
      CO_RETURN_ON_ERROR(result);
      auto changed = engine_.observation.withWLock([&](auto &o) {
        if (sourceRead_ && key == o.changedDentryKey && o.changedReads < o.changedReadsMax) {
          ++o.changedReads;
          return true;
        }
        return false;
      });
      if (changed && *result) {
        auto entry = DirEntry::newUnpacked(key, **result);
        CO_RETURN_ON_ERROR(entry);
        entry->uuid = Uuid::random();
        **result = serde::serialize(entry->data());
      }
      co_return result;
    }

    CoTryTask<std::optional<String>> snapshotGet(std::string_view key) override {
      engine_.observation.withWLock([&](const auto &o) {
        if (sourceRead_ && o.watched.contains(std::string(key))) snapshotReads_.emplace(key);
      });
      co_return co_await MemTransaction::snapshotGet(key);
    }

    CoTryTask<GetRangeResult> getRange(const KeySelector &begin, const KeySelector &end, int32_t limit) override {
      co_await delayRead(begin.key);
      if (end.inclusive && sourceRead_) {
        const bool first = engine_.observation.withWLock([&](auto &o) {
          if (!o.watchRanges) return false;
          const bool wasEmpty = o.rangeReads.empty();
          o.rangeReads.try_emplace(std::make_pair(std::string(begin.key), std::string(end.key)), o.commits.size());
          return wasEmpty;
        });
        if (first && engine_.afterFirstRangeRead) engine_.afterFirstRangeRead();
      }
      if (engine_.observation.withRLock([&](const auto &o) {
            return sourceRead_ && !o.singleEntryPagePrefix.empty() && begin.key.starts_with(o.singleEntryPagePrefix);
          })) {
        limit = 1;
      }
      auto result = co_await MemTransaction::getRange(begin, end, limit);
      observeListing(begin.key, result);
      if (end.inclusive && sourceRead_ && result && result->kvs.empty() && !result->hasMore &&
          begin.key.size() == DirEntry::packKey(InodeId(), "").size()) {
        engine_.observation.withWLock([](auto &o) { ++o.parkedListings; });
      }
      co_return result;
    }

    CoTryTask<GetRangeResult> snapshotGetRange(const KeySelector &begin,
                                               const KeySelector &end,
                                               int32_t limit) override {
      auto result = co_await MemTransaction::snapshotGetRange(begin, end, limit);
      observeListing(begin.key, result);
      co_return result;
    }

    CoTryTask<void> clear(std::string_view key) override {
      if (engine_.observation.withWLock([&](auto &o) {
            if (sourceRead_ && key == o.stopRangeWatchAtClear) o.watchRanges = false;
            return o.watched.contains(std::string(key));
          })) {
        removed_.emplace(key);
      }
      co_return co_await MemTransaction::clear(key);
    }

    CoTryTask<void> commit() override {
      auto failure = engine_.observation.withWLock([&](auto &o) {
        if (!removed_.empty() && ++o.attempts == o.failAttempt) {
          o.injected = true;
          return o.failure;
        }
        if (!o.injected && !o.loseReplyOnClear.empty() && removed_.contains(o.loseReplyOnClear)) {
          o.injected = true;
          return Failure::MaybeCommitted;
        }
        return Failure::None;
      });
      if (failure == Failure::Conflict) co_return makeError(TransactionCode::kConflict);
      CO_RETURN_ON_ERROR(co_await MemTransaction::commit());
      size_t deletions = 0;
      const bool firstDeletion = engine_.observation.withWLock([&](auto &o) {
        if (sourceRead_) {
          ++o.taskCommits;
          o.taskReads.push_back(reads_);
          o.taskKeyReads.push_back(taskKeyReads_);
          o.taskSnapshotReads.push_back(snapshotReads_);
        }
        if (removed_.empty()) return false;
        o.commits.push_back(removed_);
        deletions = o.commits.size();
        return o.commits.size() == 1;
      });
      if (firstDeletion && engine_.afterFirstDeletionCommit)
        CO_RETURN_ON_ERROR(co_await engine_.afterFirstDeletionCommit());
      if (deletions && engine_.afterDeletionCommit) CO_RETURN_ON_ERROR(co_await engine_.afterDeletionCommit(deletions));
      if (failure == Failure::MaybeCommitted) co_return makeError(TransactionCode::kMaybeCommitted);
      co_return Void{};
    }

    void reset() override {
      MemTransaction::reset();
      removed_.clear();
      reads_.clear();
      taskKeyReads_ = 0;
      snapshotReads_.clear();
      sourceRead_ = false;
    }

   private:
    void observeListing(std::string_view begin, const Result<GetRangeResult> &result) {
      engine_.observation.withWLock([&](auto &o) {
        for (auto &[prefix, listing] : o.listings) {
          if (begin.starts_with(prefix)) {
            ++listing.requests;
            if (result) listing.rows += result->kvs.size();
          }
        }
      });
    }

    CoTask<void> delayRead(std::string_view key) {
      const bool yield = engine_.observation.withWLock([&](auto &o) {
        if (!sourceRead_ || !o.yieldReadKeys.contains(key)) return false;
        o.peakReads = std::max(o.peakReads, ++o.activeReads);
        return true;
      });
      // The blockingWait executor can start other outstanding reads during one yield.
      // Serial operations can never produce a peak above one.
      if (yield) {
        co_await folly::coro::co_reschedule_on_current_executor;
        engine_.observation.withWLock([](auto &o) { --o.activeReads; });
      }
      const bool inject = engine_.observation.withWLock([&](auto &o) {
        if (!sourceRead_ || o.slowReadInjected || key != o.slowReadKey) return false;
        o.slowReadInjected = true;
        return true;
      });
      if (inject) co_await folly::coro::sleep(1100_ms);
    }

    GcDirectoryBatchEngine &engine_;
    std::set<std::string> removed_;
    std::map<std::string, size_t> reads_;
    size_t taskKeyReads_ = 0;
    std::set<std::string> snapshotReads_;
    bool sourceRead_ = false;
  };
};

class TestGcDirectoryBatch : public hf3fs::testing::SetupFDB {
 protected:
  using Type = GcQueueType;
  using Entry = GcQueues::Entry;
  struct Tree {
    std::vector<InodeId> directories;
    std::vector<InodeId> files;
  };

  static void configure(MockCluster::Config &config, size_t batch) {
    config.set_num_meta(1);
    auto &gc = config.mock_meta().gc();
    gc.set_enable(false);
    gc.set_gc_directory_delay(0_s);
    gc.set_gc_directory_entry_batch(batch);
    gc.set_gc_batch_read_concurrent(kPrefetchWindow);
    gc.set_gc_directory_split_threshold(1);  // These small trees split as soon as permits are idle.
  }

  static GcQueues &manual(GcManager &manager) {
    manager.legacy_->stopAndJoin();
    manager.queues_->stopAndJoin();
    manager.refreshGcDelays();
    return *manager.queues_;
  }

  static CoTryTask<Tree> createTree(MetaOperator &meta, size_t width, bool files = false) {
    Tree tree;
    auto root = co_await meta.mkdirs({SUPER_USER, "a", p755, false});
    CO_RETURN_ON_ERROR(root);
    tree.directories.push_back(root->stat.id);
    for (size_t i = 1; i <= width; ++i) {
      auto dir = co_await meta.mkdirs({SUPER_USER, fmt::format("a/{}", i), p755, false});
      CO_RETURN_ON_ERROR(dir);
      tree.directories.push_back(dir->stat.id);
      for (size_t j = 1; j <= width; ++j) {
        auto path = fmt::format("a/{}/{}", i, j);
        auto leaf = co_await meta.mkdirs({SUPER_USER, path, p755, false});
        CO_RETURN_ON_ERROR(leaf);
        tree.directories.push_back(leaf->stat.id);
        if (files) {
          auto file = co_await meta.create({SUPER_USER, path + "/f", {}, O_RDONLY, p644});
          CO_RETURN_ON_ERROR(file);
          tree.files.push_back(file->stat.id);
        }
      }
    }
    co_return tree;
  }

  static CoTryTask<std::vector<Entry>> entries(GcQueues &gc, Type type) {
    std::vector<Entry> result;
    for (const auto &[id, queue] : gc.local_) {
      if (id.type != type) continue;
      auto txn = gc.manager_.kvEngine_->createReadonlyTransaction();
      auto page = co_await gc.list(*txn, id, "", "", 10000);
      CO_RETURN_ON_ERROR(page);
      result.insert(result.end(), page->begin(), page->end());
    }
    co_return result;
  }

  static CoTryTask<Entry> queueTree(MetaOperator &meta, GcQueues &gc) {
    CO_RETURN_ON_ERROR(co_await meta.remove({SUPER_USER, "a", AtFlags(), true}));
    gc.manager_.refreshGcDelays();
    for (const auto &[id, queue] : gc.local_) {
      if (id.type == Type::EntryDir) CO_RETURN_ON_ERROR(co_await gc.transfer(*queue));
    }
    auto tasks = co_await entries(gc, Type::ExecDir);
    CO_RETURN_ON_ERROR(tasks);
    if (tasks->size() != 1) co_return makeError(MetaCode::kInconsistent, "expected one directory task");
    co_return tasks->front();
  }

  static CoTryTask<void> runDirectory(GcQueues &gc, const Entry &entry) {
    return gc.directory(entry, gc.manager_.sessionView());
  }

  static GcDirectoryPermits &directoryPermits(GcQueues &gc) { return gc.manager_.directoryPermits_; }

  // Move every removed tree to the directory execution queue.
  static CoTryTask<std::vector<Entry>> transferTrees(GcQueues &gc) {
    gc.manager_.refreshGcDelays();
    for (const auto &[id, queue] : gc.local_) {
      if (id.type == Type::EntryDir) CO_RETURN_ON_ERROR(co_await gc.transfer(*queue));
    }
    co_return co_await entries(gc, Type::ExecDir);
  }

  // Every inode reachable from a directory through the namespace, the directory included.
  static CoTryTask<std::set<InodeId>> subtree(MetaOperator &meta, InodeId dir) {
    std::set<InodeId> ids{dir};
    std::vector<InodeId> pending{dir};
    while (!pending.empty()) {
      const auto id = pending.back();
      pending.pop_back();
      auto listed = co_await meta.list({SUPER_USER, PathAt(id)});
      CO_RETURN_ON_ERROR(listed);
      if (listed->more) co_return makeError(MetaCode::kInconsistent, "directory listing has more pages");
      for (const auto &entry : listed->entries) {
        ids.insert(entry.id);
        if (entry.isDirectory()) pending.push_back(entry.id);
      }
    }
    co_return ids;
  }

  // A tree whose directory "x" has `children` subdirectories, so that units split "x". "x" is
  // created in `parent`; below the root, it can be renamed out of the tree, which the removed root
  // itself does not allow.
  static CoTryTask<std::pair<Tree, InodeId>> createSplitTree(MetaOperator &meta,
                                                             size_t children,
                                                             std::string parent = "a") {
    auto tree = co_await createTree(meta, 0);
    CO_RETURN_ON_ERROR(tree);
    if (parent != "a") {
      auto dir = co_await meta.mkdirs({SUPER_USER, parent, p755, false});
      CO_RETURN_ON_ERROR(dir);
      tree->directories.push_back(dir->stat.id);
    }
    auto x = co_await meta.mkdirs({SUPER_USER, parent + "/x", p755, false});
    CO_RETURN_ON_ERROR(x);
    tree->directories.push_back(x->stat.id);
    for (size_t child = 1; child <= children; ++child) {
      auto dir = co_await meta.mkdirs({SUPER_USER, fmt::format("{}/x/{}", parent, child), p755, false});
      CO_RETURN_ON_ERROR(dir);
      tree->directories.push_back(dir->stat.id);
    }
    co_return std::make_pair(std::move(*tree), x->stat.id);
  }

  // Whether a unit based in the directory has listed its names: the directory was split.
  static bool split(GcDirectoryBatchEngine &engine, InodeId dir) {
    const auto prefix = DirEntry::packKey(dir, "");
    return engine.observation.withRLock([&](const auto &o) {
      return std::any_of(o.rangeReads.begin(), o.rangeReads.end(), [&](const auto &read) {
        return read.first.first.starts_with(prefix) && read.first.first != prefix;
      });
    });
  }

  static void watch(GcDirectoryBatchEngine &engine, const Tree &tree, const Entry &task) {
    engine.observation.withWLock([&](auto &o) {
      o.taskKey = task.taskKey;
      o.rootKey = Inode::packKey(tree.directories.front());
      for (auto id : tree.directories) o.watched.insert(Inode::packKey(id));
      for (auto id : tree.files) o.watched.insert(Inode::packKey(id));
    });
  }

  static CoTask<void> checkCompleted(GcQueues &gc, GcDirectoryBatchEngine &engine, const Tree &tree) {
    auto txn = engine.createReadonlyTransaction();
    for (auto id : tree.directories) {
      auto inode = co_await Inode::snapshotLoad(*txn, id);
      CO_ASSERT_OK(inode);
      CO_ASSERT_FALSE(inode->has_value());
    }
    auto directories = co_await entries(gc, Type::ExecDir);
    CO_ASSERT_OK(directories);
    CO_ASSERT_TRUE(directories->empty());
    auto retry = co_await entries(gc, Type::Retry);
    CO_ASSERT_OK(retry);
    CO_ASSERT_TRUE(retry->empty());
    auto tasks = co_await entries(gc, Type::ExecFile);
    CO_ASSERT_OK(tasks);
    std::vector<InodeId> queued;
    for (const auto &task : *tasks) {
      for (const auto &file : task.as<GcFileBatch>().files) queued.push_back(file.id);
    }
    auto expected = tree.files;
    std::sort(queued.begin(), queued.end());
    std::sort(expected.begin(), expected.end());
    CO_ASSERT_EQ(queued, expected);
    auto observation = engine.observation.copy();
    std::set<std::string> removed;
    size_t total = 0;
    for (const auto &commit : observation.commits) {
      removed.insert(commit.begin(), commit.end());
      total += commit.size();
    }
    CO_ASSERT_EQ(removed, observation.watched);
    CO_ASSERT_EQ(total, observation.watched.size());
  }
};

TEST_F(TestGcDirectoryBatch, SmallTreeIsDeletedInOneTransaction) {
  for (size_t width : {10ul, 22ul, 31ul}) {
    SCOPED_TRACE(width);
    for (bool loseCommitReply : {false, true}) {
      SCOPED_TRACE(loseCommitReply);
      folly::coro::blockingWait([&]() -> CoTask<void> {
        MockCluster::Config config;
        configure(config, width == 10 ? 128 : width == 22 ? 512 : 1024);
        auto engine = std::make_shared<GcDirectoryBatchEngine>();
        auto cluster = MockCluster::create(engine, config);
        auto &meta = cluster.meta().getOperator();
        auto &gc = manual(cluster.meta().getGcManager());
        auto tree = co_await createTree(meta, width);
        CO_ASSERT_OK(tree);
        CO_ASSERT_EQ(tree->directories.size(), 1 + width + width * width);
        auto task = co_await queueTree(meta, gc);
        CO_ASSERT_OK(task);
        watch(*engine, *tree, *task);
        if (loseCommitReply) {
          engine->observation.withWLock([](auto &o) {
            o.failAttempt = 1;
            o.failure = GcDirectoryBatchEngine::Failure::MaybeCommitted;
          });
        }
        config.mock_meta().gc().set_enable(true);
        CO_ASSERT_OK(co_await runDirectory(gc, *task));
        auto observed = engine->observation.copy();
        // A lost reply requires only one additional read transaction: the missing root inode leads
        // it to the task key, which vanished atomically with the entire tree. No descent-only
        // commits are allowed.
        CO_ASSERT_EQ(observed.taskCommits, loseCommitReply ? 2 : 1);
        CO_ASSERT_EQ(observed.injected, loseCommitReply);
        CO_ASSERT_EQ(observed.commits.size(), 1);
        CO_ASSERT_EQ(observed.commits.front().size(), 1 + width + width * width);
        // A child selected from a tracked listing needs just one inode read. Returning to
        // siblings must not cause speculative or repeated inode reads in this attempt.
        CO_ASSERT_EQ(observed.taskReads.size(), observed.taskCommits);
        for (const auto &key : observed.watched) {
          CO_ASSERT_TRUE(observed.taskReads.front().contains(key));
          CO_ASSERT_EQ(observed.taskReads.front().at(key), 1);
        }
        if (loseCommitReply) {
          const std::map<std::string, size_t> rootOnly = {{observed.rootKey, 1}};
          CO_ASSERT_EQ(observed.taskReads.back(), rootOnly);
        }
        co_await checkCompleted(gc, *engine, *tree);
      }());
    }
  }
}

TEST_F(TestGcDirectoryBatch, BudgetSpansDirectoriesAndBoundsEachCommit) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    configure(config, 8);
    auto engine = std::make_shared<GcDirectoryBatchEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &meta = cluster.meta().getOperator();
    auto &gc = manual(cluster.meta().getGcManager());
    auto tree = co_await createTree(meta, 10);
    CO_ASSERT_OK(tree);
    auto task = co_await queueTree(meta, gc);
    CO_ASSERT_OK(task);
    watch(*engine, *tree, *task);
    config.mock_meta().gc().set_enable(true);
    CO_ASSERT_OK(co_await runDirectory(gc, *task));
    auto observed = engine->observation.copy();
    CO_ASSERT_GT(observed.commits.size(), 1);
    CO_ASSERT_TRUE(std::any_of(observed.commits.begin(), observed.commits.end(), [](const auto &commit) {
      return commit.size() == 8;
    }));
    for (const auto &commit : observed.commits) CO_ASSERT_LE(commit.size(), 8);
    // Validation is local to an attempt: every new transaction must read the root again.
    CO_ASSERT_EQ(observed.taskReads.size(), observed.taskCommits);
    const auto rootKey = Inode::packKey(tree->directories.front());
    for (const auto &reads : observed.taskReads) {
      CO_ASSERT_TRUE(reads.contains(rootKey));
      CO_ASSERT_EQ(reads.at(rootKey), 1);
    }
    co_await checkCompleted(gc, *engine, *tree);
  }());
}

TEST_F(TestGcDirectoryBatch, FreshDescentReadsEachDirectoryInodeOnce) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    configure(config, 128);
    auto engine = std::make_shared<GcDirectoryBatchEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &meta = cluster.meta().getOperator();
    auto &gc = manual(cluster.meta().getGcManager());
    auto tree = co_await createTree(meta, 0);
    CO_ASSERT_OK(tree);
    constexpr size_t depth = 64;
    while (tree->directories.size() < depth) {
      auto child = co_await meta.mkdirs({SUPER_USER, PathAt(tree->directories.back(), "d"), p755, false});
      CO_ASSERT_OK(child);
      tree->directories.push_back(child->stat.id);
    }
    auto task = co_await queueTree(meta, gc);
    CO_ASSERT_OK(task);
    watch(*engine, *tree, *task);
    engine->observation.withWLock([&](auto &o) {
      for (size_t i = 1; i < depth; ++i) o.watched.insert(DirEntry::packKey(tree->directories[i - 1], "d"));
      const auto firstChild = tree->directories[1];
      o.yieldReadKeys = {Inode::packKey(firstChild), DirEntry::packKey(firstChild, "")};
    });
    config.mock_meta().gc().set_enable(true);
    CO_ASSERT_OK(co_await runDirectory(gc, *task));
    const auto observed = engine->observation.copy();
    CO_ASSERT_EQ(observed.taskCommits, 1);
    CO_ASSERT_EQ(observed.taskReads.size(), 1);
    const auto &reads = observed.taskReads.front();
    for (auto id : tree->directories) {
      auto key = Inode::packKey(id);
      CO_ASSERT_TRUE(reads.contains(key));
      CO_ASSERT_EQ(reads.at(key), 1);
    }
    // The selected child's first page overlapped its inode get. No dentry point get was needed.
    CO_ASSERT_EQ(observed.peakReads, 2);
    CO_ASSERT_EQ(reads.size(), depth);
    co_await checkCompleted(gc, *engine, *tree);
  }());
}

TEST_F(TestGcDirectoryBatch, ResumedDescentReadsIntermediateInodesOnlyWhenReturningToThem) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    configure(config, 3);
    config.mock_meta().gc().set_gc_directory_concurrent(1);
    auto engine = std::make_shared<GcDirectoryBatchEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &meta = cluster.meta().getOperator();
    auto &gc = manual(cluster.meta().getGcManager());
    auto tree = co_await createTree(meta, 0);
    CO_ASSERT_OK(tree);
    std::vector<std::string> edges;
    for (const auto *name : {"top", "middle", "bottom"}) {
      const auto parent = tree->directories.back();
      auto child = co_await meta.mkdirs({SUPER_USER, PathAt(parent, name), p755, false});
      CO_ASSERT_OK(child);
      tree->directories.push_back(child->stat.id);
      edges.push_back(DirEntry::packKey(parent, name));
    }
    for (size_t i = 0; i < 7; ++i) {
      auto file = co_await meta.create(
          {SUPER_USER, PathAt(tree->directories.back(), fmt::format("f{}", i)), {}, O_RDONLY, p644});
      CO_ASSERT_OK(file);
      tree->files.push_back(file->stat.id);
    }
    auto task = co_await queueTree(meta, gc);
    CO_ASSERT_OK(task);
    watch(*engine, *tree, *task);
    engine->observation.withWLock([&](auto &o) { o.watched.insert(edges.begin(), edges.end()); });
    config.mock_meta().gc().set_enable(true);
    CO_ASSERT_OK(co_await runDirectory(gc, *task));
    const auto observed = engine->observation.copy();
    CO_ASSERT_GE(observed.taskReads.size(), 3);

    // The second batch stays at bottom and deletes f3..f5. Every inherited edge is a conflict read.
    std::map<std::string, size_t> expectedReads;
    for (const auto &edge : edges) expectedReads.emplace(edge, 1);
    expectedReads.emplace(Inode::packKey(tree->directories.front()), 1);
    expectedReads.emplace(Inode::packKey(tree->directories.back()), 1);
    for (size_t i = 3; i < 6; ++i) expectedReads.emplace(Inode::packKey(tree->files[i]), 1);
    CO_ASSERT_EQ(observed.taskReads[1], expectedReads);
    const auto top = Inode::packKey(tree->directories[1]);
    const auto middle = Inode::packKey(tree->directories[2]);
    CO_ASSERT_FALSE(observed.taskSnapshotReads[1].contains(top));
    CO_ASSERT_FALSE(observed.taskSnapshotReads[1].contains(middle));

    // The third batch removes f6, bottom and middle. Returning to middle requires its full inode.
    CO_ASSERT_TRUE(observed.taskReads[2].contains(middle));
    CO_ASSERT_EQ(observed.taskReads[2].at(middle), 1);
    CO_ASSERT_FALSE(observed.taskReads[2].contains(top));
    CO_ASSERT_FALSE(observed.taskSnapshotReads[2].contains(top));
    co_await checkCompleted(gc, *engine, *tree);
  }());
}

TEST_F(TestGcDirectoryBatch, AncestorMadeImmutableBetweenBatchesKeepsRemainingFile) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    configure(config, 1);
    config.mock_meta().gc().set_gc_directory_concurrent(1);
    auto engine = std::make_shared<GcDirectoryBatchEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &meta = cluster.meta().getOperator();
    auto &gc = manual(cluster.meta().getGcManager());
    auto tree = co_await createTree(meta, 0);
    CO_ASSERT_OK(tree);
    auto ancestor = co_await meta.mkdirs({SUPER_USER, "a/ancestor", p755, false});
    CO_ASSERT_OK(ancestor);
    auto current = co_await meta.mkdirs({SUPER_USER, "a/ancestor/current", p755, false});
    CO_ASSERT_OK(current);
    auto first = co_await meta.create({SUPER_USER, "a/ancestor/current/first", {}, O_RDONLY, p644});
    CO_ASSERT_OK(first);
    auto last = co_await meta.create({SUPER_USER, "a/ancestor/current/last", {}, O_RDONLY, p644});
    CO_ASSERT_OK(last);
    tree->directories.push_back(ancestor->stat.id);
    tree->files.push_back(first->stat.id);
    auto task = co_await queueTree(meta, gc);
    CO_ASSERT_OK(task);
    watch(*engine, *tree, *task);
    engine->afterFirstDeletionCommit = [&]() -> CoTryTask<void> {
      CO_RETURN_ON_ERROR(
          co_await meta.setAttr(SetAttrReq::setIFlags(SUPER_USER, ancestor->stat.id, IFlags(FS_IMMUTABLE_FL))));
      co_return Void{};
    };
    config.mock_meta().gc().set_enable(true);
    CO_ASSERT_OK(co_await runDirectory(gc, *task));
    const auto observed = engine->observation.copy();
    CO_ASSERT_GE(observed.taskReads.size(), 2);
    CO_ASSERT_TRUE(observed.taskReads[1].contains(Inode::packKey(ancestor->stat.id)));
    auto kept = co_await meta.stat({SUPER_USER, ancestor->stat.id, AtFlags()});
    CO_ASSERT_OK(kept);
    CO_ASSERT_NE(kept->stat.asDirectory().parent, tree->directories.front());
    auto file = co_await meta.stat({SUPER_USER, PathAt(ancestor->stat.id, "current/last"), AtFlags()});
    CO_ASSERT_OK(file);
    CO_ASSERT_EQ(file->stat.id, last->stat.id);
    auto files = co_await entries(gc, Type::ExecFile);
    CO_ASSERT_OK(files);
    CO_ASSERT_EQ(files->size(), 1);
    const auto &batch = files->front().as<GcFileBatch>();
    CO_ASSERT_EQ(batch.files.size(), 1);
    CO_ASSERT_EQ(batch.files.front().id, first->stat.id);
    auto directories = co_await entries(gc, Type::ExecDir);
    CO_ASSERT_OK(directories);
    CO_ASSERT_TRUE(directories->empty());
  }());
}

TEST_F(TestGcDirectoryBatch, ShortDirectoryPagesReuseValidatedPath) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    configure(config, 128);
    auto engine = std::make_shared<GcDirectoryBatchEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &meta = cluster.meta().getOperator();
    auto &gc = manual(cluster.meta().getGcManager());
    auto tree = co_await createTree(meta, 0);
    CO_ASSERT_OK(tree);
    for (size_t i = 0; i < 16; ++i) {
      auto file = co_await meta.create({SUPER_USER, fmt::format("a/f{}", i), {}, O_RDONLY, p644});
      CO_ASSERT_OK(file);
      tree->files.push_back(file->stat.id);
    }
    auto task = co_await queueTree(meta, gc);
    CO_ASSERT_OK(task);
    watch(*engine, *tree, *task);
    engine->observation.withWLock(
        [&](auto &o) { o.singleEntryPagePrefix = DirEntry::packKey(tree->directories.front(), ""); });
    config.mock_meta().gc().set_enable(true);
    CO_ASSERT_OK(co_await runDirectory(gc, *task));
    const auto observed = engine->observation.copy();
    CO_ASSERT_EQ(observed.taskCommits, 1);
    CO_ASSERT_EQ(observed.taskReads.size(), 1);
    const auto rootKey = Inode::packKey(tree->directories.front());
    CO_ASSERT_TRUE(observed.taskReads.front().contains(rootKey));
    CO_ASSERT_EQ(observed.taskReads.front().at(rootKey), 1);
    co_await checkCompleted(gc, *engine, *tree);
  }());
}

TEST_F(TestGcDirectoryBatch, SlowChildReadCommitsPartialPage) {
  for (auto failure : {GcDirectoryBatchEngine::Failure::None, GcDirectoryBatchEngine::Failure::MaybeCommitted}) {
    SCOPED_TRACE(static_cast<int>(failure));
    folly::coro::blockingWait([&]() -> CoTask<void> {
      MockCluster::Config config;
      configure(config, 256);
      auto engine = std::make_shared<GcDirectoryBatchEngine>();
      auto cluster = MockCluster::create(engine, config);
      auto &meta = cluster.meta().getOperator();
      auto &gc = manual(cluster.meta().getGcManager());
      auto tree = co_await createTree(meta, 0);
      CO_ASSERT_OK(tree);
      for (size_t i = 0; i < 2 * kPrefetchWindow; ++i) {
        auto file = co_await meta.create({SUPER_USER, fmt::format("a/f{}", i), {}, O_RDONLY, p644});
        CO_ASSERT_OK(file);
        tree->files.push_back(file->stat.id);
      }
      auto task = co_await queueTree(meta, gc);
      CO_ASSERT_OK(task);
      watch(*engine, *tree, *task);
      const auto firstFile = Inode::packKey(tree->files.front());
      const auto secondFile = Inode::packKey(tree->files[1]);
      engine->observation.withWLock([&](auto &o) {
        o.slowReadKey = firstFile;
        o.yieldReadKeys = {firstFile, secondFile};
        o.failAttempt = 1;
        o.failure = failure;
      });
      config.mock_meta().gc().set_enable(true);
      CO_ASSERT_OK(co_await runDirectory(gc, *task));
      const auto observed = engine->observation.copy();
      CO_ASSERT_TRUE(observed.slowReadInjected);
      CO_ASSERT_EQ(observed.peakReads, 2);
      CO_ASSERT_GE(observed.commits.size(), 2);
      CO_ASSERT_EQ(observed.commits.front(), (std::set<std::string>{firstFile}));
      // Siblings in the first prefetch window may be read, but the rest of the page must wait
      // until the first item's deletion commits.
      const auto windowEnd = std::min(tree->files.size(), kPrefetchWindow);
      CO_ASSERT_TRUE(observed.taskReads.front().contains(firstFile));
      CO_ASSERT_TRUE(observed.taskReads.front().contains(secondFile));
      for (size_t i = windowEnd; i < tree->files.size(); ++i) {
        CO_ASSERT_FALSE(observed.taskReads.front().contains(Inode::packKey(tree->files[i])));
      }
      co_await checkCompleted(gc, *engine, *tree);
    }());
  }
}

TEST_F(TestGcDirectoryBatch, SlowDirectoryListingStillDescends) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    configure(config, 256);
    auto engine = std::make_shared<GcDirectoryBatchEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &meta = cluster.meta().getOperator();
    auto &gc = manual(cluster.meta().getGcManager());
    auto tree = co_await createTree(meta, 0);
    CO_ASSERT_OK(tree);
    for (const auto *name : {"a/first", "a/second"}) {
      auto dir = co_await meta.mkdirs({SUPER_USER, name, p755, false});
      CO_ASSERT_OK(dir);
      tree->directories.push_back(dir->stat.id);
    }
    auto task = co_await queueTree(meta, gc);
    CO_ASSERT_OK(task);
    watch(*engine, *tree, *task);
    engine->observation.withWLock([&](auto &o) { o.slowReadKey = DirEntry::packKey(tree->directories.front(), ""); });
    config.mock_meta().gc().set_enable(true);
    CO_ASSERT_OK(co_await runDirectory(gc, *task));
    const auto observed = engine->observation.copy();
    CO_ASSERT_TRUE(observed.slowReadInjected);
    CO_ASSERT_GE(observed.taskReads.size(), 2);
    // A slow listing still selects one descent, then commits before selecting its sibling.
    CO_ASSERT_TRUE(observed.taskReads.front().contains(Inode::packKey(tree->directories[1])));
    CO_ASSERT_FALSE(observed.taskReads.front().contains(Inode::packKey(tree->directories[2])));
    CO_ASSERT_LT(observed.commits.size(), observed.taskCommits);
    co_await checkCompleted(gc, *engine, *tree);
  }());
}

TEST_F(TestGcDirectoryBatch, RepeatedPathChangesConsumeQuotaWhileAnotherTaskWaits) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    configure(config, 1);
    auto &gcConfig = config.mock_meta().gc();
    gcConfig.set_gc_directory_concurrent(1);
    gcConfig.set_gc_directory_quota(4);
    auto engine = std::make_shared<GcDirectoryBatchEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &meta = cluster.meta().getOperator();
    auto &gc = manual(cluster.meta().getGcManager());
    auto tree = co_await createTree(meta, 0);
    CO_ASSERT_OK(tree);
    auto child = co_await meta.mkdirs({SUPER_USER, "a/child", p755, false});
    CO_ASSERT_OK(child);
    tree->directories.push_back(child->stat.id);
    auto current = co_await meta.mkdirs({SUPER_USER, "a/child/current", p755, false});
    CO_ASSERT_OK(current);
    tree->directories.push_back(current->stat.id);
    for (size_t i = 0; i < 4; ++i) {
      auto file = co_await meta.create({SUPER_USER, fmt::format("a/child/current/f{}", i), {}, O_RDONLY, p644});
      CO_ASSERT_OK(file);
      tree->files.push_back(file->stat.id);
    }
    auto task = co_await queueTree(meta, gc);
    CO_ASSERT_OK(task);
    watch(*engine, *tree, *task);
    engine->observation.withWLock([&](auto &o) {
      // The child is an intermediate ancestor when this point read returns a different UUID.
      o.changedDentryKey = DirEntry::packKey(tree->directories.front(), "child");
    });
    // Another dispatched task waits for a worker, so the quota boundary rotates this task.
    directoryPermits(gc).queueTask();
    config.mock_meta().gc().set_enable(true);
    CO_ASSERT_OK(co_await runDirectory(gc, *task));
    directoryPermits(gc).startTask();
    auto observed = engine->observation.copy();
    CO_ASSERT_EQ(observed.changedReads, 2);
    CO_ASSERT_EQ(observed.commits.size(), 2);
    auto queued = co_await entries(gc, Type::ExecDir);
    CO_ASSERT_OK(queued);
    CO_ASSERT_EQ(queued->size(), 1);
    CO_ASSERT_NE(queued->front().taskKey, task->taskKey);
    // Two deletions and two changed paths used the quota. Finish the surviving tree.
    engine->observation.withWLock([](auto &o) { o.changedDentryKey.clear(); });
    gcConfig.set_gc_directory_quota(100);
    CO_ASSERT_OK(co_await runDirectory(gc, queued->front()));
    co_await checkCompleted(gc, *engine, *tree);
  }());
}

TEST_F(TestGcDirectoryBatch, RetryRebuildsTraversalAfterPartialTreeBatch) {
  for (auto failure : {GcDirectoryBatchEngine::Failure::Conflict, GcDirectoryBatchEngine::Failure::MaybeCommitted}) {
    SCOPED_TRACE(static_cast<int>(failure));
    folly::coro::blockingWait([&]() -> CoTask<void> {
      MockCluster::Config config;
      configure(config, 3);
      auto engine = std::make_shared<GcDirectoryBatchEngine>();
      auto cluster = MockCluster::create(engine, config);
      auto &meta = cluster.meta().getOperator();
      auto &gc = manual(cluster.meta().getGcManager());
      auto tree = co_await createTree(meta, 3, true);
      CO_ASSERT_OK(tree);
      auto task = co_await queueTree(meta, gc);
      CO_ASSERT_OK(task);
      watch(*engine, *tree, *task);
      // Fail a batch after the walker has already committed progress and retained a non-root
      // stack. MaybeCommitted can remove that stack's directory before the handler retries.
      engine->observation.withWLock([&](auto &o) {
        o.failAttempt = 2;
        o.failure = failure;
      });
      collectEnqueuedFiles();
      config.mock_meta().gc().set_enable(true);
      CO_ASSERT_OK(co_await runDirectory(gc, *task));
      const auto enqueued = collectEnqueuedFiles();
      if (failure == GcDirectoryBatchEngine::Failure::Conflict) {
        CO_ASSERT_EQ(enqueued, tree->files.size());
      } else {
        // An applied commit with a lost reply may be missed, but must not inflate the count.
        CO_ASSERT_LE(enqueued, tree->files.size());
      }
      auto observed = engine->observation.copy();
      CO_ASSERT_TRUE(observed.injected);
      for (const auto &commit : observed.commits) CO_ASSERT_LE(commit.size(), 3);
      co_await checkCompleted(gc, *engine, *tree);
    }());
  }
}

TEST_F(TestGcDirectoryBatch, FourBranchesShareOneDirectoryTask) {
  for (bool disableDuringRound : {false, true}) {
    SCOPED_TRACE(disableDuringRound);
    folly::coro::blockingWait([&]() -> CoTask<void> {
      MockCluster::Config config;
      configure(config, 4);
      auto &gcConfig = config.mock_meta().gc();
      gcConfig.set_gc_directory_concurrent(4);
      auto engine = std::make_shared<GcDirectoryBatchEngine>();
      auto cluster = MockCluster::create(engine, config);
      auto &meta = cluster.meta().getOperator();
      auto &gc = manual(cluster.meta().getGcManager());
      // Four root children, each larger than one batch. The first unit hands out the root
      // names after the first branch, and those units hand out their own remainders in turn.
      auto tree = co_await createTree(meta, 4, true);
      CO_ASSERT_OK(tree);
      auto shared = co_await meta.create({SUPER_USER, "a/2/0", {}, O_RDONLY, p644});
      CO_ASSERT_OK(shared);
      tree->files.push_back(shared->stat.id);
      CO_ASSERT_OK(co_await meta.hardLink({SUPER_USER, "a/2/0", "a/3/0", AtFlags(AT_SYMLINK_NOFOLLOW)}));
      auto protectedDir = co_await meta.mkdirs({SUPER_USER, "a/4/keep", p755, false});
      CO_ASSERT_OK(protectedDir);
      auto kept = co_await meta.create({SUPER_USER, "a/4/keep/f", {}, O_RDONLY, p644});
      CO_ASSERT_OK(kept);
      auto task = co_await queueTree(meta, gc);
      CO_ASSERT_OK(task);
      CO_ASSERT_OK(
          co_await meta.setAttr(SetAttrReq::setIFlags(SUPER_USER, protectedDir->stat.id, IFlags(FS_IMMUTABLE_FL))));
      watch(*engine, *tree, *task);
      const auto root = tree->directories.front();
      engine->observation.withWLock([&](auto &o) {
        o.watchRanges = true;
        o.yieldReadKeys = {o.rootKey};
        if (!disableDuringRound) {
          // The first deletion commit precedes any hand-out; lose one subsequent reply.
          o.failAttempt = 2;
          o.failure = GcDirectoryBatchEngine::Failure::MaybeCommitted;
        }
      });
      engine->afterFirstRangeRead = [&] {
        if (disableDuringRound)
          gcConfig.set_enable(false);
        else
          engine->observation.withWLock([&](auto &o) { o.singleEntryPagePrefix = DirEntry::packKey(root, ""); });
      };
      gcConfig.set_enable(true);
      CO_ASSERT_OK(co_await runDirectory(gc, *task));
      if (disableDuringRound) {
        CO_ASSERT_FALSE(gcConfig.enable());
        auto remaining = co_await entries(gc, Type::ExecDir);
        CO_ASSERT_OK(remaining);
        CO_ASSERT_EQ(remaining->size(), 1);
        CO_ASSERT_NE(remaining->front().taskKey, task->taskKey);
        watch(*engine, *tree, remaining->front());
        gcConfig.set_enable(true);
        CO_ASSERT_OK(co_await runDirectory(gc, remaining->front()));
      }
      const auto observed = engine->observation.copy();
      // Units ran concurrently, never beyond the permit limit.
      CO_ASSERT_GE(observed.peakReads, 2);
      CO_ASSERT_LE(observed.peakReads, 4);
      CO_ASSERT_EQ(observed.injected, !disableDuringRound);
      // Units listed name ranges of the root while the first branch was still in progress.
      if (!disableDuringRound) {
        CO_ASSERT_TRUE(std::any_of(observed.rangeReads.begin(), observed.rangeReads.end(), [&](const auto &read) {
          return read.first.first.starts_with(DirEntry::packKey(root, ""));
        }));
      }
      // Even a concurrent retry must queue the shared inode exactly once and leave the
      // protected directory's contents reachable after detaching it from its old parent.
      co_await checkCompleted(gc, *engine, *tree);
      auto protectedStat = co_await meta.stat({SUPER_USER, protectedDir->stat.id, AtFlags()});
      CO_ASSERT_OK(protectedStat);
      auto file = co_await meta.stat({SUPER_USER, PathAt(protectedDir->stat.id, "f"), AtFlags()});
      CO_ASSERT_OK(file);
      CO_ASSERT_EQ(file->stat.id, kept->stat.id);
    }());
  }
}

// The quota boundary rotates the task only when another directory task waits for a worker.
// Otherwise the task renews its quota and keeps its units, including owners parked on shared
// directories, instead of restarting from the root.
TEST_F(TestGcDirectoryBatch, QuotaRotatesOnlyWhenAnotherTaskWaits) {
  for (bool contended : {false, true}) {
    SCOPED_TRACE(contended);
    folly::coro::blockingWait([&]() -> CoTask<void> {
      MockCluster::Config config;
      configure(config, 4);
      auto &gcConfig = config.mock_meta().gc();
      gcConfig.set_gc_directory_concurrent(4);
      gcConfig.set_gc_directory_quota(10);
      auto engine = std::make_shared<GcDirectoryBatchEngine>();
      auto cluster = MockCluster::create(engine, config);
      auto &meta = cluster.meta().getOperator();
      auto &gc = manual(cluster.meta().getGcManager());
      auto tree = co_await createTree(meta, 4, true);
      CO_ASSERT_OK(tree);
      auto task = co_await queueTree(meta, gc);
      CO_ASSERT_OK(task);
      watch(*engine, *tree, *task);
      engine->observation.withWLock([&](auto &o) { o.yieldReadKeys = {o.rootKey}; });
      if (contended) directoryPermits(gc).queueTask();
      gcConfig.set_enable(true);
      CO_ASSERT_OK(co_await runDirectory(gc, *task));
      if (!contended) {
        co_await checkCompleted(gc, *engine, *tree);
        co_return;
      }
      directoryPermits(gc).startTask();

      const auto observed = engine->observation.copy();
      CO_ASSERT_GT(observed.peakReads, 1);  // Units ran concurrently before the boundary.
      size_t removed = 0;
      for (const auto &commit : observed.commits) removed += commit.size();
      CO_ASSERT_GE(removed, 10);
      CO_ASSERT_LT(removed, observed.watched.size());
      auto remaining = co_await entries(gc, Type::ExecDir);
      CO_ASSERT_OK(remaining);
      CO_ASSERT_EQ(remaining->size(), 1);
      CO_ASSERT_NE(remaining->front().taskKey, task->taskKey);
      const auto &roots = remaining->front().as<GcDirectory>().directories;
      CO_ASSERT_EQ(roots.size(), 1);
      CO_ASSERT_EQ(roots.front().dir, tree->directories.front());
      watch(*engine, *tree, remaining->front());
      CO_ASSERT_OK(co_await runDirectory(gc, remaining->front()));
      co_await checkCompleted(gc, *engine, *tree);
    }());
  }
}

// A renewed quota reads the task key. After the task moved to another node, this execution stops
// at the next renewal: it leaves the rest of the tree to the new owner and writes nothing back.
TEST_F(TestGcDirectoryBatch, MovedTaskStopsAtRenewedQuota) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    configure(config, 2);
    auto &gcConfig = config.mock_meta().gc();
    gcConfig.set_gc_directory_concurrent(1);
    gcConfig.set_gc_directory_quota(4);
    auto engine = std::make_shared<GcDirectoryBatchEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &meta = cluster.meta().getOperator();
    auto &gc = manual(cluster.meta().getGcManager());
    auto tree = co_await createTree(meta, 4, true);
    CO_ASSERT_OK(tree);
    auto task = co_await queueTree(meta, gc);
    CO_ASSERT_OK(task);
    watch(*engine, *tree, *task);
    auto target = task->queueId;
    target.node = flat::NodeId(target.node.toUnderType() + 100);
    bool moved = false;
    engine->afterDeletionCommit = [&](size_t) -> CoTryTask<void> {
      if (moved) co_return Void{};
      moved = true;  // Before the move: later commits must not move the task again.
      auto txn = engine->createReadWriteTransaction();
      const std::vector<flat::NodeId> targets{target.node};
      auto count = co_await GcQueues::move(*txn, task->queueId, targets, 1);
      CO_RETURN_ON_ERROR(count);
      if (*count != 1) co_return makeError(MetaCode::kInconsistent, "expected to move one task");
      co_return co_await txn->commit();
    };
    gcConfig.set_enable(true);
    CO_ASSERT_OK(co_await runDirectory(gc, *task));
    CO_ASSERT_TRUE(moved);

    // Without the check, the walk would run on through the whole tree.
    const auto observed = engine->observation.copy();
    size_t removed = 0;
    for (const auto &commit : observed.commits) removed += commit.size();
    CO_ASSERT_GE(removed, 4);
    CO_ASSERT_LE(removed, 8);
    auto txn = engine->createReadonlyTransaction();
    auto root = co_await Inode::snapshotLoad(*txn, tree->directories.front());
    CO_ASSERT_OK(root);
    CO_ASSERT_TRUE(root->has_value());
    // The moved task is intact at its new owner; nothing went back to this node's queues.
    auto movedTasks = co_await GcQueues::list(*txn, target, "", "", 10);
    CO_ASSERT_OK(movedTasks);
    CO_ASSERT_EQ(movedTasks->size(), 1);
    const auto &roots = movedTasks->front().as<GcDirectory>().directories;
    CO_ASSERT_EQ(roots.size(), 1);
    CO_ASSERT_EQ(roots.front().dir, tree->directories.front());
    for (auto type : {Type::ExecDir, Type::Retry}) {
      auto local = co_await entries(gc, type);
      CO_ASSERT_OK(local);
      CO_ASSERT_TRUE(local->empty());
    }
  }());
}

TEST_F(TestGcDirectoryBatch, ImmutableSiblingsConsumeOneParentPage) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    constexpr size_t width = 16;
    configure(config, 2 * width);
    config.mock_meta().gc().set_gc_directory_concurrent(1);
    auto engine = std::make_shared<GcDirectoryBatchEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &meta = cluster.meta().getOperator();
    auto &gc = manual(cluster.meta().getGcManager());
    auto tree = co_await createTree(meta, 0);
    CO_ASSERT_OK(tree);
    std::vector<InodeId> kept;
    for (size_t i = 0; i < width; ++i) {
      const auto path = fmt::format("a/{}", i);
      auto child = co_await meta.mkdirs({SUPER_USER, path, p755, false});
      CO_ASSERT_OK(child);
      CO_ASSERT_OK(co_await meta.create({SUPER_USER, path + "/f", {}, O_RDONLY, p644}));
      kept.push_back(child->stat.id);
    }
    auto task = co_await queueTree(meta, gc);
    CO_ASSERT_OK(task);
    for (auto id : kept) {
      CO_ASSERT_OK(co_await meta.setAttr(SetAttrReq::setIFlags(SUPER_USER, id, IFlags(FS_IMMUTABLE_FL))));
    }
    watch(*engine, *tree, *task);
    const auto rootPrefix = DirEntry::packKey(tree->directories.front(), "");
    engine->observation.withWLock([&](auto &o) {
      o.listings.try_emplace(rootPrefix);
      for (auto id : kept) o.listings.try_emplace(DirEntry::packKey(id, ""));
    });
    config.mock_meta().gc().set_enable(true);
    CO_ASSERT_OK(co_await runDirectory(gc, *task));
    const auto listings = engine->observation.copy().listings;
    // All siblings fit a single page. Relisting the parent after each orphan move would return 136 rows.
    CO_ASSERT_EQ(listings.at(rootPrefix).rows, width);
    // Each first page is read along with the inode and dropped once the directory moves.
    for (auto id : kept) CO_ASSERT_EQ(listings.at(DirEntry::packKey(id, "")).requests, 1);
    co_await checkCompleted(gc, *engine, *tree);
    for (auto id : kept) CO_ASSERT_OK(co_await meta.stat({SUPER_USER, PathAt(id, "f"), AtFlags()}));
  }());
}

TEST_F(TestGcDirectoryBatch, ReturnedPermitsSplitAncestorBeforeFirstChainFinishes) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    configure(config, 4);
    config.mock_meta().gc().set_gc_directory_concurrent(4);
    auto engine = std::make_shared<GcDirectoryBatchEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &meta = cluster.meta().getOperator();
    auto &gc = manual(cluster.meta().getGcManager());
    auto tree = co_await createTree(meta, 0);
    CO_ASSERT_OK(tree);
    const auto root = tree->directories.front();
    for (size_t branch = 1; branch <= 4; ++branch) {
      auto path = fmt::format("a/{}", branch);
      for (size_t depth = 0; depth < 16; ++depth) {
        auto dir = co_await meta.mkdirs({SUPER_USER, path, p755, false});
        CO_ASSERT_OK(dir);
        tree->directories.push_back(dir->stat.id);
        path += "/d";
      }
    }
    auto task = co_await queueTree(meta, gc);
    CO_ASSERT_OK(task);
    watch(*engine, *tree, *task);
    engine->observation.withWLock([&](auto &o) {
      o.watchRanges = true;
      // Clearing the top dentry of the first chain is its last mutation before DFS returns to the root.
      o.stopRangeWatchAtClear = DirEntry::packKey(root, "1");
    });
    std::vector<GcDirectoryPermits::Permit> occupied;
    for (size_t i = 0; i < 3; ++i) {
      auto permit = co_await directoryPermits(gc).acquireBase();
      CO_ASSERT_TRUE(permit);
      occupied.push_back(std::move(*permit));
    }
    // Release only after deleting nodes at the bottom of the first chain. The initial root listing
    // and at least one subsequent serial transaction occurred with no spare capacity.
    engine->afterFirstDeletionCommit = [&]() -> CoTryTask<void> {
      occupied.clear();
      co_return Void{};
    };
    config.mock_meta().gc().set_enable(true);
    CO_ASSERT_OK(co_await runDirectory(gc, *task));
    const auto observed = engine->observation.copy();
    CO_ASSERT_TRUE(occupied.empty());
    CO_ASSERT_FALSE(observed.watchRanges);
    // The first chain handed out the root names after "1" before its own top dentry was cleared.
    const auto sibling = DirEntry::packKey(root, "1");
    CO_ASSERT_TRUE(std::any_of(observed.rangeReads.begin(), observed.rangeReads.end(), [&](const auto &read) {
      return read.first.first == sibling && read.second >= 1;
    }));
    co_await checkCompleted(gc, *engine, *tree);
  }());
}

TEST_F(TestGcDirectoryBatch, HeavyChildIsSharedAgainAfterLightSiblings) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    configure(config, 4);
    config.mock_meta().gc().set_gc_directory_concurrent(4);
    auto engine = std::make_shared<GcDirectoryBatchEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &meta = cluster.meta().getOperator();
    auto &gc = manual(cluster.meta().getGcManager());
    auto tree = co_await createTree(meta, 0);
    CO_ASSERT_OK(tree);
    // The first batch removes four files of the first branch, then hands out the root names after it.
    // Two light branches finish at once, while the fourth has several batches left: its unit hands
    // out the heavy directory's names in turn.
    constexpr size_t fileCounts[] = {4, 0, 0, 32};
    for (size_t branch = 0; branch < std::size(fileCounts); ++branch) {
      auto path = fmt::format("a/{}", branch + 1);
      auto dir = co_await meta.mkdirs({SUPER_USER, path, p755, false});
      CO_ASSERT_OK(dir);
      tree->directories.push_back(dir->stat.id);
      for (size_t i = 0; i < fileCounts[branch]; ++i) {
        auto file = co_await meta.create({SUPER_USER, fmt::format("{}/f{:02}", path, i), {}, O_RDONLY, p644});
        CO_ASSERT_OK(file);
        tree->files.push_back(file->stat.id);
      }
    }
    auto task = co_await queueTree(meta, gc);
    CO_ASSERT_OK(task);
    watch(*engine, *tree, *task);
    engine->observation.withWLock([](auto &o) { o.watchRanges = true; });
    config.mock_meta().gc().set_enable(true);
    CO_ASSERT_OK(co_await runDirectory(gc, *task));
    const auto observed = engine->observation.copy();
    const auto heavyPrefix = DirEntry::packKey(tree->directories.back(), "");
    size_t deepBounds = 0;
    size_t firstDeepRead = observed.commits.size();
    for (const auto &[bounds, committed] : observed.rangeReads) {
      if (bounds.second.starts_with(heavyPrefix)) {
        ++deepBounds;
        firstDeepRead = std::min(firstDeepRead, committed);
      }
    }
    CO_ASSERT_GE(deepBounds, 4);
    for (size_t branch = 1; branch <= 3; ++branch) {
      const auto key = Inode::packKey(tree->directories[branch]);
      CO_ASSERT_TRUE(std::any_of(observed.commits.begin(),
                                 observed.commits.begin() + firstDeepRead,
                                 [&](const auto &commit) { return commit.contains(key); }));
    }
    co_await checkCompleted(gc, *engine, *tree);
  }());
}

// Prefetched inodes are read before the mutations of their own window. Every dentry of a
// hardlinked file must still observe the preceding unlink, whether the links share a prefetch
// window, sit in later windows of the same page, or live in another directory of the batch.
TEST_F(TestGcDirectoryBatch, HardlinksObservePrecedingUnlinks) {
  enum class Layout { SameWindow, LaterWindow, OtherDirectory };
  for (auto layout : {Layout::SameWindow, Layout::LaterWindow, Layout::OtherDirectory}) {
    SCOPED_TRACE(static_cast<int>(layout));
    folly::coro::blockingWait([&]() -> CoTask<void> {
      MockCluster::Config config;
      configure(config, 256);
      auto engine = std::make_shared<GcDirectoryBatchEngine>();
      auto cluster = MockCluster::create(engine, config);
      auto &meta = cluster.meta().getOperator();
      auto &gc = manual(cluster.meta().getGcManager());
      auto tree = co_await createTree(meta, 0);
      CO_ASSERT_OK(tree);
      std::string linkDir = "a";
      if (layout == Layout::OtherDirectory) {
        auto dir = co_await meta.mkdirs({SUPER_USER, "a/z", p755, false});
        CO_ASSERT_OK(dir);
        tree->directories.push_back(dir->stat.id);
        linkDir = "a/z";
      }
      auto file = co_await meta.create({SUPER_USER, "a/b0", {}, O_RDONLY, p644});
      CO_ASSERT_OK(file);
      tree->files.push_back(file->stat.id);
      // Names sort as b0, b1, b2 (same window), then c* fillers, then y1 (a later window). The
      // cross-window layouts use one extra link so only the read-your-writes path is exercised.
      const auto prefix = layout == Layout::SameWindow ? "b" : "y";
      const size_t links = layout == Layout::SameWindow ? 2 : 1;
      for (size_t i = 1; i <= links; ++i) {
        auto link = co_await meta.hardLink(
            {SUPER_USER, "a/b0", fmt::format("{}/{}{}", linkDir, prefix, i), AtFlags(AT_SYMLINK_NOFOLLOW)});
        CO_ASSERT_OK(link);
        CO_ASSERT_EQ(link->stat.nlink, i + 1);
      }
      for (size_t i = 0; i < 2 * kPrefetchWindow; ++i) {
        auto filler = co_await meta.create({SUPER_USER, fmt::format("a/c{}", i), {}, O_RDONLY, p644});
        CO_ASSERT_OK(filler);
        tree->files.push_back(filler->stat.id);
      }
      auto task = co_await queueTree(meta, gc);
      CO_ASSERT_OK(task);
      watch(*engine, *tree, *task);
      config.mock_meta().gc().set_enable(true);
      CO_ASSERT_OK(co_await runDirectory(gc, *task));
      // The shared inode is cleared exactly once and queued as a single file.
      co_await checkCompleted(gc, *engine, *tree);
      auto txn = engine->createReadonlyTransaction();
      auto inode = co_await Inode::snapshotLoad(*txn, file->stat.id);
      CO_ASSERT_OK(inode);
      CO_ASSERT_FALSE(inode->has_value());
    }());
  }
}

TEST_F(TestGcDirectoryBatch, WideParentIsListedOncePerAttempt) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    constexpr size_t width = 32;
    configure(config, 4 * width);
    config.mock_meta().gc().set_gc_directory_concurrent(1);
    auto engine = std::make_shared<GcDirectoryBatchEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &meta = cluster.meta().getOperator();
    auto &gc = manual(cluster.meta().getGcManager());
    auto tree = co_await createTree(meta, 0);
    CO_ASSERT_OK(tree);
    for (size_t i = 0; i < width; ++i) {
      const auto path = fmt::format("a/{:02}", i);
      auto child = co_await meta.mkdirs({SUPER_USER, path, p755, false});
      CO_ASSERT_OK(child);
      tree->directories.push_back(child->stat.id);
      auto file = co_await meta.create({SUPER_USER, path + "/f", {}, O_RDONLY, p644});
      CO_ASSERT_OK(file);
      tree->files.push_back(file->stat.id);
    }
    auto task = co_await queueTree(meta, gc);
    CO_ASSERT_OK(task);
    watch(*engine, *tree, *task);
    const auto rootPrefix = DirEntry::packKey(tree->directories.front(), "");
    engine->observation.withWLock([&](auto &o) { o.listings.try_emplace(rootPrefix); });
    config.mock_meta().gc().set_enable(true);
    CO_ASSERT_OK(co_await runDirectory(gc, *task));
    const auto observed = engine->observation.copy();
    CO_ASSERT_EQ(observed.commits.size(), 1);
    // Returning from each child continues the cached page. Relisting the parent from its first
    // name after every child would return 32 + 31 + ... + 1 = 528 rows.
    const auto &listing = observed.listings.at(rootPrefix);
    CO_ASSERT_EQ(listing.rows, width);
    CO_ASSERT_EQ(listing.requests, 2);  // The page, then the empty check before removal.
    co_await checkCompleted(gc, *engine, *tree);
  }());
}

TEST_F(TestGcDirectoryBatch, SplitDirectoryReadsEachNameAboutTwice) {
  for (bool directories : {false, true}) {
    SCOPED_TRACE(directories);
    folly::coro::blockingWait([&]() -> CoTask<void> {
      MockCluster::Config config;
      constexpr size_t entries = 512;
      constexpr size_t batch = 32;
      configure(config, batch);
      config.mock_meta().gc().set_gc_directory_concurrent(4);
      auto engine = std::make_shared<GcDirectoryBatchEngine>();
      auto cluster = MockCluster::create(engine, config);
      auto &meta = cluster.meta().getOperator();
      auto &gc = manual(cluster.meta().getGcManager());
      auto tree = co_await createTree(meta, 0);
      CO_ASSERT_OK(tree);
      for (size_t i = 0; i < entries; ++i) {
        const auto path = fmt::format("a/{:04}", i);
        if (directories) {
          auto child = co_await meta.mkdirs({SUPER_USER, path, p755, false});
          CO_ASSERT_OK(child);
          tree->directories.push_back(child->stat.id);
        } else {
          auto file = co_await meta.create({SUPER_USER, path, {}, O_RDONLY, p644});
          CO_ASSERT_OK(file);
          tree->files.push_back(file->stat.id);
        }
      }
      auto task = co_await queueTree(meta, gc);
      CO_ASSERT_OK(task);
      watch(*engine, *tree, *task);
      const auto rootPrefix = DirEntry::packKey(tree->directories.front(), "");
      engine->observation.withWLock([&](auto &o) {
        o.listings.try_emplace(rootPrefix);
        o.watchRanges = true;
      });
      config.mock_meta().gc().set_enable(true);
      CO_ASSERT_OK(co_await runDirectory(gc, *task));
      const auto observed = engine->observation.copy();
      const auto &listing = observed.listings.at(rootPrefix);
      CO_ASSERT_GE(observed.rangeReads.size(), 4);
      // One sample and one tracked range read per name, plus the serial passes around the split.
      CO_ASSERT_LE(listing.rows, 3 * entries);
      // A unit learns that its names are gone in its last deletion batch, not in a further
      // transaction that validates its path again. Only the owner's parking batch, which finds
      // its own part of the root empty and deletes nothing, adds one.
      CO_ASSERT_LE(observed.taskCommits, observed.commits.size() + 1);
      co_await checkCompleted(gc, *engine, *tree);
    }());
  }
}

// With every other permit taken, the task never hands out names: one unit walks the tree
// exactly like the serial DFS, commit by commit, without samples or range reads.
TEST_F(TestGcDirectoryBatch, BusyQueueRunsLikeSerialDfs) {
  struct Run {
    std::vector<size_t> commits;
    GcDirectoryBatchEngine::Observation::Listing root;
    size_t rangeReads = 0;
  };
  auto run = [&](bool busy) -> CoTryTask<Run> {
    MockCluster::Config config;
    configure(config, 4);
    config.mock_meta().gc().set_gc_directory_concurrent(busy ? 4 : 1);
    auto engine = std::make_shared<GcDirectoryBatchEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &meta = cluster.meta().getOperator();
    auto &gc = manual(cluster.meta().getGcManager());
    auto tree = co_await createTree(meta, 4, true);
    CO_RETURN_ON_ERROR(tree);
    auto task = co_await queueTree(meta, gc);
    CO_RETURN_ON_ERROR(task);
    watch(*engine, *tree, *task);
    const auto rootPrefix = DirEntry::packKey(tree->directories.front(), "");
    engine->observation.withWLock([&](auto &o) {
      o.watchRanges = true;
      o.listings.try_emplace(rootPrefix);
    });
    std::vector<GcDirectoryPermits::Permit> occupied;
    for (size_t i = 0; busy && i < 3; ++i) {
      auto permit = co_await directoryPermits(gc).acquireBase();
      if (!permit) co_return makeError(MetaCode::kInconsistent, "no permit");
      occupied.push_back(std::move(*permit));
    }
    config.mock_meta().gc().set_enable(true);
    CO_RETURN_ON_ERROR(co_await runDirectory(gc, *task));
    co_await checkCompleted(gc, *engine, *tree);
    const auto observed = engine->observation.copy();
    Run result{.root = observed.listings.at(rootPrefix), .rangeReads = observed.rangeReads.size()};
    for (const auto &commit : observed.commits) result.commits.push_back(commit.size());
    co_return result;
  };
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto serial = co_await run(false);
    CO_ASSERT_OK(serial);
    auto busy = co_await run(true);
    CO_ASSERT_OK(busy);
    CO_ASSERT_EQ(busy->rangeReads, 0);
    CO_ASSERT_EQ(busy->commits, serial->commits);
    CO_ASSERT_EQ(busy->root.requests, serial->root.requests);
    CO_ASSERT_EQ(busy->root.rows, serial->root.rows);
  }());
}

// Units hand out names of several directories at once, also below different parents.
TEST_F(TestGcDirectoryBatch, UnitsShareDirectoriesUnderDifferentParents) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    configure(config, 4);
    config.mock_meta().gc().set_gc_directory_concurrent(8);
    auto engine = std::make_shared<GcDirectoryBatchEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &meta = cluster.meta().getOperator();
    auto &gc = manual(cluster.meta().getGcManager());
    auto tree = co_await createTree(meta, 0);
    CO_ASSERT_OK(tree);
    for (size_t parent = 1; parent <= 2; ++parent) {
      auto dir = co_await meta.mkdirs({SUPER_USER, fmt::format("a/{}", parent), p755, false});
      CO_ASSERT_OK(dir);
      tree->directories.push_back(dir->stat.id);
      for (size_t child = 1; child <= 4; ++child) {
        const auto path = fmt::format("a/{}/{}", parent, child);
        auto sub = co_await meta.mkdirs({SUPER_USER, path, p755, false});
        CO_ASSERT_OK(sub);
        tree->directories.push_back(sub->stat.id);
        for (size_t i = 0; i < 16; ++i) {
          auto file = co_await meta.create({SUPER_USER, fmt::format("{}/f{:02}", path, i), {}, O_RDONLY, p644});
          CO_ASSERT_OK(file);
          tree->files.push_back(file->stat.id);
        }
      }
    }
    auto task = co_await queueTree(meta, gc);
    CO_ASSERT_OK(task);
    watch(*engine, *tree, *task);
    engine->observation.withWLock([](auto &o) {
      o.watchRanges = true;
      // Suspend every batch once, so units overlap even though MemKV completes inline.
      o.yieldReadKeys = {o.rootKey};
    });
    config.mock_meta().gc().set_enable(true);
    CO_ASSERT_OK(co_await runDirectory(gc, *task));
    const auto observed = engine->observation.copy();
    std::set<InodeId> shared;
    for (const auto &[bounds, committed] : observed.rangeReads) {
      for (auto id : tree->directories) {
        if (bounds.second.starts_with(DirEntry::packKey(id, ""))) shared.insert(id);
      }
    }
    // Ranges of the root and of directories below both parents.
    CO_ASSERT_TRUE(shared.contains(tree->directories.front()));
    bool first = false, second = false;
    for (size_t i = 0; i < 2; ++i) {
      const auto parentIndex = 1 + i * 5;
      for (size_t j = parentIndex; j < parentIndex + 5; ++j) {
        if (shared.contains(tree->directories[j])) (i ? second : first) = true;
      }
    }
    CO_ASSERT_TRUE(first);
    CO_ASSERT_TRUE(second);
    co_await checkCompleted(gc, *engine, *tree);
  }());
}

// Many idle lanes do not shred a flat directory: sampled units hold a batch of names, and a
// remainder is handed out only after its unit committed a batch.
TEST_F(TestGcDirectoryBatch, ManyLanesKeepUnitsNearOneBatch) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    constexpr size_t entries = 1024;
    constexpr size_t batch = 32;
    configure(config, batch);
    config.mock_meta().gc().set_gc_directory_concurrent(128);
    auto engine = std::make_shared<GcDirectoryBatchEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &meta = cluster.meta().getOperator();
    auto &gc = manual(cluster.meta().getGcManager());
    auto tree = co_await createTree(meta, 0);
    CO_ASSERT_OK(tree);
    for (size_t i = 0; i < entries; ++i) {
      auto file = co_await meta.create({SUPER_USER, fmt::format("a/{:04}", i), {}, O_RDONLY, p644});
      CO_ASSERT_OK(file);
      tree->files.push_back(file->stat.id);
    }
    auto task = co_await queueTree(meta, gc);
    CO_ASSERT_OK(task);
    watch(*engine, *tree, *task);
    const auto rootPrefix = DirEntry::packKey(tree->directories.front(), "");
    engine->observation.withWLock([&](auto &o) {
      o.watchRanges = true;
      o.listings.try_emplace(rootPrefix);
      o.yieldReadKeys = {o.rootKey};
    });
    config.mock_meta().gc().set_enable(true);
    CO_ASSERT_OK(co_await runDirectory(gc, *task));
    const auto observed = engine->observation.copy();
    CO_ASSERT_GE(observed.rangeReads.size(), 4);
    CO_ASSERT_GE(observed.peakReads, 4);
    size_t removed = 0;
    for (const auto &commit : observed.commits) removed += commit.size();
    CO_ASSERT_EQ(removed, entries + 1);
    CO_ASSERT_EQ(std::accumulate(observed.taskKeyReads.begin(), observed.taskKeyReads.end(), size_t(0)), 1);
    // Units of a batch of names each, a few remainders, and the owner's final passes.
    CO_ASSERT_LE(observed.commits.size(), 2 * entries / batch);
    CO_ASSERT_LE(observed.listings.at(rootPrefix).rows, 3 * entries);
    co_await checkCompleted(gc, *engine, *tree);
  }());
}

// A deep chain whose every level has one file before its only subdirectory: with spare permits
// each level could be shared, parking its owner with a full stack. The cap on shared directories
// makes the deeper levels run serially, and the tree still finishes.
TEST_F(TestGcDirectoryBatch, DeepChainBeyondSharedCapFinishes) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    constexpr size_t depth = 40;
    configure(config, 1);
    config.mock_meta().gc().set_gc_directory_concurrent(4);
    auto engine = std::make_shared<GcDirectoryBatchEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &meta = cluster.meta().getOperator();
    auto &gc = manual(cluster.meta().getGcManager());
    auto tree = co_await createTree(meta, 0);
    CO_ASSERT_OK(tree);
    std::string path = "a";
    for (size_t i = 0; i < depth; ++i) {
      auto file = co_await meta.create({SUPER_USER, path + "/f", {}, O_RDONLY, p644});
      CO_ASSERT_OK(file);
      tree->files.push_back(file->stat.id);
      path += "/z";
      auto dir = co_await meta.mkdirs({SUPER_USER, path, p755, false});
      CO_ASSERT_OK(dir);
      tree->directories.push_back(dir->stat.id);
    }
    auto task = co_await queueTree(meta, gc);
    CO_ASSERT_OK(task);
    watch(*engine, *tree, *task);
    engine->observation.withWLock([&](auto &o) { o.yieldReadKeys = {o.rootKey}; });
    config.mock_meta().gc().set_enable(true);
    CO_ASSERT_OK(co_await runDirectory(gc, *task));
    co_await checkCompleted(gc, *engine, *tree);
  }());
}

// Names inserted into a shared directory after its names were handed out, both before and
// behind the frontier, are removed: the owner lists the directory in full before removing it.
TEST_F(TestGcDirectoryBatch, InsertionIntoSharedDirectoryIsRemoved) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    configure(config, 4);
    config.mock_meta().gc().set_gc_directory_concurrent(4);
    auto engine = std::make_shared<GcDirectoryBatchEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &meta = cluster.meta().getOperator();
    auto &gc = manual(cluster.meta().getGcManager());
    auto tree = co_await createTree(meta, 0);
    CO_ASSERT_OK(tree);
    auto dir = co_await meta.mkdirs({SUPER_USER, "a/d", p755, false});
    CO_ASSERT_OK(dir);
    tree->directories.push_back(dir->stat.id);
    for (size_t i = 0; i < 64; ++i) {
      auto file = co_await meta.create({SUPER_USER, fmt::format("a/d/m{:02}", i), {}, O_RDONLY, p644});
      CO_ASSERT_OK(file);
      tree->files.push_back(file->stat.id);
    }
    auto task = co_await queueTree(meta, gc);
    CO_ASSERT_OK(task);
    watch(*engine, *tree, *task);
    engine->observation.withWLock([](auto &o) { o.watchRanges = true; });
    std::vector<InodeId> inserted;
    const auto prefix = DirEntry::packKey(dir->stat.id, "");
    engine->afterDeletionCommit = [&](size_t) -> CoTryTask<void> {
      // Insert once "d" is shared: a unit has listed a name range of it.
      const bool shared = engine->observation.withRLock([&](const auto &o) {
        return std::any_of(o.rangeReads.begin(), o.rangeReads.end(), [&](const auto &read) {
          return read.first.first.starts_with(prefix) && read.first.first != prefix;
        });
      });
      if (!shared || !inserted.empty()) co_return Void{};
      for (const auto *name : {"a00", "z99"}) {
        auto file = co_await meta.create({SUPER_USER, PathAt(dir->stat.id, name), {}, O_RDONLY, p644});
        CO_RETURN_ON_ERROR(file);
        inserted.push_back(file->stat.id);
        engine->observation.withWLock([&](auto &o) { o.watched.insert(Inode::packKey(file->stat.id)); });
      }
      co_return Void{};
    };
    config.mock_meta().gc().set_enable(true);
    CO_ASSERT_OK(co_await runDirectory(gc, *task));
    CO_ASSERT_EQ(inserted.size(), 2);
    tree->files.insert(tree->files.end(), inserted.begin(), inserted.end());
    co_await checkCompleted(gc, *engine, *tree);
  }());
}

// A path change while several units run either relists the level from its parent or, above a
// shared directory, restarts every unit from the root. Both finish the tree.
TEST_F(TestGcDirectoryBatch, PathChangeWhileUnitsRunFinishesTree) {
  std::map<bool, size_t> rootListings;
  for (bool shared : {false, true}) {
    SCOPED_TRACE(shared);
    folly::coro::blockingWait([&]() -> CoTask<void> {
      MockCluster::Config config;
      configure(config, 4);
      config.mock_meta().gc().set_gc_directory_concurrent(4);
      auto engine = std::make_shared<GcDirectoryBatchEngine>();
      auto cluster = MockCluster::create(engine, config);
      auto &meta = cluster.meta().getOperator();
      auto &gc = manual(cluster.meta().getGcManager());
      auto tree = co_await createTree(meta, 0);
      CO_ASSERT_OK(tree);
      auto mid = co_await meta.mkdirs({SUPER_USER, "a/x", p755, false});
      CO_ASSERT_OK(mid);
      tree->directories.push_back(mid->stat.id);
      for (size_t child = 1; child <= 4; ++child) {
        auto sub = co_await meta.mkdirs({SUPER_USER, fmt::format("a/x/{}", child), p755, false});
        CO_ASSERT_OK(sub);
        tree->directories.push_back(sub->stat.id);
        for (size_t i = 0; i < 8; ++i) {
          auto file = co_await meta.create({SUPER_USER, fmt::format("a/x/{}/f{}", child, i), {}, O_RDONLY, p644});
          CO_ASSERT_OK(file);
          tree->files.push_back(file->stat.id);
        }
      }
      auto task = co_await queueTree(meta, gc);
      CO_ASSERT_OK(task);
      watch(*engine, *tree, *task);
      // "x" is shared once its children are handed out; "x/1" is never shared by another unit.
      const auto key =
          shared ? DirEntry::packKey(tree->directories.front(), "x") : DirEntry::packKey(mid->stat.id, "1");
      const auto rootPrefix = DirEntry::packKey(tree->directories.front(), "");
      engine->observation.withWLock([&](auto &o) {
        o.yieldReadKeys = {o.rootKey};
        o.listings.try_emplace(rootPrefix);
      });
      engine->afterDeletionCommit = [&](size_t commits) -> CoTryTask<void> {
        if (commits == 3) {
          engine->observation.withWLock([&](auto &o) {
            o.changedDentryKey = key;
            o.changedReadsMax = o.changedReads + 1;
          });
        }
        co_return Void{};
      };
      config.mock_meta().gc().set_enable(true);
      CO_ASSERT_OK(co_await runDirectory(gc, *task));
      const auto observed = engine->observation.copy();
      CO_ASSERT_EQ(observed.changedReads, 1);
      rootListings[shared] = observed.listings.at(rootPrefix).requests;
      co_await checkCompleted(gc, *engine, *tree);
    }());
  }
  // Only the shared change restarts from the root, which lists the root once more.
  ASSERT_GT(rootListings[true], rootListings[false]);
}

// Shrinking the permits while units run, or parked owners wait, neither deadlocks nor leaks.
TEST_F(TestGcDirectoryBatch, PermitShrinkWhileUnitsRun) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    configure(config, 4);
    config.mock_meta().gc().set_gc_directory_concurrent(4);
    auto engine = std::make_shared<GcDirectoryBatchEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &meta = cluster.meta().getOperator();
    auto &gc = manual(cluster.meta().getGcManager());
    auto tree = co_await createTree(meta, 4, true);
    CO_ASSERT_OK(tree);
    auto task = co_await queueTree(meta, gc);
    CO_ASSERT_OK(task);
    watch(*engine, *tree, *task);
    engine->afterDeletionCommit = [&](size_t commits) -> CoTryTask<void> {
      if (commits == 4) directoryPermits(gc).resize(1);
      co_return Void{};
    };
    config.mock_meta().gc().set_enable(true);
    CO_ASSERT_OK(co_await runDirectory(gc, *task));
    co_await checkCompleted(gc, *engine, *tree);
    directoryPermits(gc).resize(4);
    CO_ASSERT_EQ(directoryPermits(gc).available(), 4);
  }());
}

// The root is retired only after every other unit finished. If that commit's reply is lost,
// the retry finds the root inode gone, reads the task key once and finishes.
TEST_F(TestGcDirectoryBatch, LostRootRetirementReplyAfterParallelUnits) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    configure(config, 4);
    config.mock_meta().gc().set_gc_directory_concurrent(4);
    auto engine = std::make_shared<GcDirectoryBatchEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &meta = cluster.meta().getOperator();
    auto &gc = manual(cluster.meta().getGcManager());
    auto tree = co_await createTree(meta, 4, true);
    CO_ASSERT_OK(tree);
    auto task = co_await queueTree(meta, gc);
    CO_ASSERT_OK(task);
    watch(*engine, *tree, *task);
    engine->observation.withWLock([&](auto &o) {
      o.watchRanges = true;
      o.yieldReadKeys = {o.rootKey};
      o.loseReplyOnClear = o.rootKey;
    });
    config.mock_meta().gc().set_enable(true);
    CO_ASSERT_OK(co_await runDirectory(gc, *task));
    const auto observed = engine->observation.copy();
    CO_ASSERT_TRUE(observed.injected);
    CO_ASSERT_FALSE(observed.rangeReads.empty());  // Units ran in parallel before the retirement.
    CO_ASSERT_GT(observed.peakReads, 1);
    // The retry read only the missing root inode among the watched keys, then the task key.
    const std::map<std::string, size_t> rootOnly = {{observed.rootKey, 1}};
    CO_ASSERT_EQ(observed.taskReads.back(), rootOnly);
    // Ordinary batches never read the task key; the retirement and its retry read it once each.
    CO_ASSERT_GE(observed.taskKeyReads.size(), 3);
    for (size_t i = 0; i + 2 < observed.taskKeyReads.size(); ++i) CO_ASSERT_EQ(observed.taskKeyReads[i], 0);
    CO_ASSERT_EQ(observed.taskKeyReads[observed.taskKeyReads.size() - 2], 1);
    CO_ASSERT_EQ(observed.taskKeyReads.back(), 1);
    co_await checkCompleted(gc, *engine, *tree);
  }());
}

// A root that reported progress reports its end even when the reply of the commit that retired it,
// the last root of the task, is lost: the retry finds the task key and the root inode both gone.
// After a renewed quota, the retry reads the task key before the root.
TEST_F(TestGcDirectoryBatch, LostLastRootRetirementReplyLogsDone) {
  for (bool renewed : {false, true}) {
    SCOPED_TRACE(renewed);
    auto *category = folly::LoggerDB::get().getCategory("eventlog.GCProgress");
    const auto level = category->getLevelInfo();
    auto handlers = category->getHandlers();
    SCOPE_EXIT {
      category->replaceHandlers(std::move(handlers));
      category->setLevel(level.first, level.second);
    };
    category->setLevel(folly::LogLevel::INFO, false);
    auto logs = std::make_shared<GcProgressLog>();
    category->addHandler(logs);
    InodeId root;
    folly::coro::blockingWait([&]() -> CoTask<void> {
      MockCluster::Config config;
      configure(config, 4);
      auto &gcConfig = config.mock_meta().gc();
      gcConfig.set_gc_directory_concurrent(1);
      gcConfig.set_gc_directory_progress_interval(1_us);  // Every batch reports progress.
      if (renewed) gcConfig.set_gc_directory_quota(1);    // Every later batch reads the task key first.
      auto engine = std::make_shared<GcDirectoryBatchEngine>();
      auto cluster = MockCluster::create(engine, config);
      auto &meta = cluster.meta().getOperator();
      auto &gc = manual(cluster.meta().getGcManager());
      auto tree = co_await createTree(meta, 2);
      CO_ASSERT_OK(tree);
      root = tree->directories.front();
      auto task = co_await queueTree(meta, gc);
      CO_ASSERT_OK(task);
      watch(*engine, *tree, *task);
      engine->observation.withWLock([](auto &o) { o.loseReplyOnClear = o.rootKey; });
      gcConfig.set_enable(true);
      CO_ASSERT_OK(co_await runDirectory(gc, *task));
      const auto observed = engine->observation.copy();
      CO_ASSERT_TRUE(observed.injected);
      // The retirement read the task key again after the renewal check; its retry read it once.
      CO_ASSERT_GE(observed.taskKeyReads.size(), 2);
      CO_ASSERT_EQ(observed.taskKeyReads[observed.taskKeyReads.size() - 2], renewed ? 2 : 1);
      CO_ASSERT_EQ(observed.taskKeyReads.back(), 1);
      co_await checkCompleted(gc, *engine, *tree);
    }());
    const auto messages = logs->messages();
    ASSERT_GE(messages.size(), 2);
    const auto inode = fmt::format("\"inode\":\"{}\"", root.toHexString());
    size_t done = 0;
    for (const auto &message : messages) {
      EXPECT_NE(message.find(inode), std::string::npos) << message;
      done += message.find("\"phase\":\"done\"") != std::string::npos;
    }
    EXPECT_EQ(done, 1);
    EXPECT_NE(messages.back().find("\"phase\":\"done\""), std::string::npos) << messages.back();
  }
}

// A contended quota boundary drops every unit, including owners parked on shared directories
// while their other units still run. The requeued task restarts from the surviving tree.
TEST_F(TestGcDirectoryBatch, ContendedQuotaDropsParkedOwners) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    configure(config, 4);
    auto &gcConfig = config.mock_meta().gc();
    gcConfig.set_gc_directory_concurrent(4);
    gcConfig.set_gc_directory_quota(40);
    auto engine = std::make_shared<GcDirectoryBatchEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &meta = cluster.meta().getOperator();
    auto &gc = manual(cluster.meta().getGcManager());
    auto tree = co_await createTree(meta, 0);
    CO_ASSERT_OK(tree);
    auto dir = co_await meta.mkdirs({SUPER_USER, "a/d", p755, false});
    CO_ASSERT_OK(dir);
    tree->directories.push_back(dir->stat.id);
    for (size_t i = 0; i < 128; ++i) {
      auto file = co_await meta.create({SUPER_USER, fmt::format("a/d/f{:03}", i), {}, O_RDONLY, p644});
      CO_ASSERT_OK(file);
      tree->files.push_back(file->stat.id);
    }
    auto task = co_await queueTree(meta, gc);
    CO_ASSERT_OK(task);
    watch(*engine, *tree, *task);
    engine->observation.withWLock([&](auto &o) { o.yieldReadKeys = {o.rootKey}; });
    directoryPermits(gc).queueTask();
    gcConfig.set_enable(true);
    CO_ASSERT_OK(co_await runDirectory(gc, *task));
    directoryPermits(gc).startTask();
    const auto observed = engine->observation.copy();
    CO_ASSERT_GE(observed.parkedListings, 1);  // An owner parked before the boundary.
    size_t removed = 0;
    for (const auto &commit : observed.commits) removed += commit.size();
    CO_ASSERT_GE(removed, 40);
    CO_ASSERT_LT(removed, observed.watched.size());
    auto remaining = co_await entries(gc, Type::ExecDir);
    CO_ASSERT_OK(remaining);
    CO_ASSERT_EQ(remaining->size(), 1);
    CO_ASSERT_NE(remaining->front().taskKey, task->taskKey);
    watch(*engine, *tree, remaining->front());
    CO_ASSERT_OK(co_await runDirectory(gc, remaining->front()));
    co_await checkCompleted(gc, *engine, *tree);
  }());
}

// A leaf handled ahead of earlier directories of the same page does not move the cursor past
// them, so those sibling subtrees can still be handed out.
TEST_F(TestGcDirectoryBatch, TrailingLeafKeepsSiblingDirectoriesShareable) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    configure(config, 4);
    config.mock_meta().gc().set_gc_directory_concurrent(4);
    auto engine = std::make_shared<GcDirectoryBatchEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &meta = cluster.meta().getOperator();
    auto &gc = manual(cluster.meta().getGcManager());
    auto tree = co_await createTree(meta, 0);
    CO_ASSERT_OK(tree);
    const auto root = tree->directories.front();
    for (size_t branch = 1; branch <= 4; ++branch) {
      auto path = fmt::format("a/{}", branch);
      for (size_t depth = 0; depth < 24; ++depth) {
        auto dir = co_await meta.mkdirs({SUPER_USER, path, p755, false});
        CO_ASSERT_OK(dir);
        tree->directories.push_back(dir->stat.id);
        path += "/d";
      }
    }
    auto leaf = co_await meta.create({SUPER_USER, "a/z", {}, O_RDONLY, p644});
    CO_ASSERT_OK(leaf);
    tree->files.push_back(leaf->stat.id);
    auto task = co_await queueTree(meta, gc);
    CO_ASSERT_OK(task);
    watch(*engine, *tree, *task);
    engine->observation.withWLock([](auto &o) {
      o.watchRanges = true;
      o.yieldReadKeys = {o.rootKey};
    });
    config.mock_meta().gc().set_enable(true);
    CO_ASSERT_OK(co_await runDirectory(gc, *task));
    const auto observed = engine->observation.copy();
    // Root names after a sibling were handed out repeatedly, not just once before the leaf.
    const auto prefix = DirEntry::packKey(root, "");
    const auto handedOut = std::count_if(observed.rangeReads.begin(), observed.rangeReads.end(), [&](const auto &read) {
      return read.first.first.starts_with(prefix) && read.first.first != prefix;
    });
    CO_ASSERT_GE(handedOut, 3);
    CO_ASSERT_GT(observed.peakReads, 1);
    co_await checkCompleted(gc, *engine, *tree);
  }());
}

// An empty first page read while entering a directory is enough: removal needs no second listing.
TEST_F(TestGcDirectoryBatch, EmptySubdirectoriesAreListedOnce) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    constexpr size_t width = 32;
    configure(config, 4 * width);
    config.mock_meta().gc().set_gc_directory_concurrent(1);
    auto engine = std::make_shared<GcDirectoryBatchEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &meta = cluster.meta().getOperator();
    auto &gc = manual(cluster.meta().getGcManager());
    auto tree = co_await createTree(meta, 0);
    CO_ASSERT_OK(tree);
    for (size_t i = 0; i < width; ++i) {
      auto child = co_await meta.mkdirs({SUPER_USER, fmt::format("a/{:02}", i), p755, false});
      CO_ASSERT_OK(child);
      tree->directories.push_back(child->stat.id);
    }
    auto task = co_await queueTree(meta, gc);
    CO_ASSERT_OK(task);
    watch(*engine, *tree, *task);
    engine->observation.withWLock([&](auto &o) {
      for (size_t i = 1; i < tree->directories.size(); ++i)
        o.listings.try_emplace(DirEntry::packKey(tree->directories[i], ""));
    });
    config.mock_meta().gc().set_enable(true);
    CO_ASSERT_OK(co_await runDirectory(gc, *task));
    const auto observed = engine->observation.copy();
    CO_ASSERT_EQ(observed.commits.size(), 1);
    for (size_t i = 1; i < tree->directories.size(); ++i) {
      CO_ASSERT_EQ(observed.listings.at(DirEntry::packKey(tree->directories[i], "")).requests, 1);
    }
    co_await checkCompleted(gc, *engine, *tree);
  }());
}

// A hot update of the batch size applies to the next transaction of a running tree.
TEST_F(TestGcDirectoryBatch, BatchSizeHotUpdateAppliesToRunningTree) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    configure(config, 8);
    auto &gcConfig = config.mock_meta().gc();
    gcConfig.set_gc_directory_concurrent(1);
    auto engine = std::make_shared<GcDirectoryBatchEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &meta = cluster.meta().getOperator();
    auto &gc = manual(cluster.meta().getGcManager());
    auto tree = co_await createTree(meta, 0);
    CO_ASSERT_OK(tree);
    for (size_t i = 0; i < 32; ++i) {
      auto file = co_await meta.create({SUPER_USER, fmt::format("a/f{:02}", i), {}, O_RDONLY, p644});
      CO_ASSERT_OK(file);
      tree->files.push_back(file->stat.id);
    }
    auto task = co_await queueTree(meta, gc);
    CO_ASSERT_OK(task);
    watch(*engine, *tree, *task);
    engine->afterFirstDeletionCommit = [&]() -> CoTryTask<void> {
      gcConfig.set_gc_directory_entry_batch(1);
      co_return Void{};
    };
    gcConfig.set_enable(true);
    CO_ASSERT_OK(co_await runDirectory(gc, *task));
    const auto observed = engine->observation.copy();
    CO_ASSERT_EQ(observed.commits.front().size(), 8);
    for (size_t i = 1; i < observed.commits.size(); ++i) CO_ASSERT_EQ(observed.commits[i].size(), 1);
    co_await checkCompleted(gc, *engine, *tree);
  }());
}

// Moving a directory out of the tree while units run keeps the whole moved subtree: the shared
// directory the units are based in, or a subdirectory inside some unit's names. Every unit
// validates its path in each transaction; the rest of the tree is still removed. "x" sits below
// "p", as nothing can be renamed out of the removed root itself.
TEST_F(TestGcDirectoryBatch, SubtreeMovedOutWhileUnitsRunIsKept) {
  for (bool sharedDirectory : {true, false}) {
    SCOPED_TRACE(sharedDirectory);
    folly::coro::blockingWait([&]() -> CoTask<void> {
      MockCluster::Config config;
      configure(config, 4);
      config.mock_meta().gc().set_gc_directory_concurrent(4);
      auto engine = std::make_shared<GcDirectoryBatchEngine>();
      auto cluster = MockCluster::create(engine, config);
      auto &meta = cluster.meta().getOperator();
      auto &gc = manual(cluster.meta().getGcManager());
      auto created = co_await createSplitTree(meta, 8, "a/p");
      CO_ASSERT_OK(created);
      auto &[tree, x] = *created;
      for (size_t child = 1; child <= 8; ++child) {
        // The last child takes the unit that owns it several batches, so the move below, at the
        // first commit after "x" is split, still finds it.
        const size_t files = child == 8 ? 32 : 4;
        for (size_t i = 0; i < files; ++i) {
          auto file = co_await meta.create({SUPER_USER, fmt::format("a/p/x/{}/f{}", child, i), {}, O_RDONLY, p644});
          CO_ASSERT_OK(file);
          tree.files.push_back(file->stat.id);
        }
      }
      auto sibling = co_await meta.mkdirs({SUPER_USER, "a/y", p755, false});
      CO_ASSERT_OK(sibling);
      tree.directories.push_back(sibling->stat.id);
      for (size_t i = 0; i < 8; ++i) {
        auto file = co_await meta.create({SUPER_USER, fmt::format("a/y/f{}", i), {}, O_RDONLY, p644});
        CO_ASSERT_OK(file);
        tree.files.push_back(file->stat.id);
      }
      auto task = co_await queueTree(meta, gc);
      CO_ASSERT_OK(task);
      watch(*engine, tree, *task);
      engine->observation.withWLock([&](auto &o) {
        o.watchRanges = true;
        o.yieldReadKeys = {o.rootKey};
      });
      std::optional<InodeId> rescued;
      std::set<InodeId> kept;
      bool moving = false;
      engine->afterDeletionCommit = [&](size_t) -> CoTryTask<void> {
        // Commits of other lanes call this again while the rename below is in flight.
        if (moving || !split(*engine, x)) co_return Void{};
        moving = true;
        // The last child's names belong to a unit other than the owner of "x".
        const auto p = tree.directories[1];
        const auto source = sharedDirectory ? PathAt(p, "x") : PathAt(x, "8");
        CO_RETURN_ON_ERROR(co_await meta.rename({SUPER_USER, source, "rescued"}));
        auto moved = co_await meta.stat({SUPER_USER, "rescued", AtFlags()});
        CO_RETURN_ON_ERROR(moved);
        rescued = moved->stat.id;
        auto ids = co_await subtree(meta, *rescued);
        CO_RETURN_ON_ERROR(ids);
        kept = std::move(*ids);
        co_return Void{};
      };
      config.mock_meta().gc().set_enable(true);
      CO_ASSERT_OK(co_await runDirectory(gc, *task));
      CO_ASSERT_TRUE(rescued.has_value());
      if (sharedDirectory) CO_ASSERT_EQ(*rescued, x);

      // Nothing under the moved directory was touched after the move.
      auto after = co_await subtree(meta, *rescued);
      CO_ASSERT_OK(after);
      CO_ASSERT_EQ(*after, kept);
      auto txn = engine->createReadonlyTransaction();
      for (auto id : kept) {
        auto inode = co_await Inode::snapshotLoad(*txn, id);
        CO_ASSERT_OK(inode);
        CO_ASSERT_TRUE(inode->has_value());
        CO_ASSERT_EQ((**inode).nlink, 1);
      }
      // Everything else is gone, and the task finished.
      for (const auto *ids : {&tree.directories, &tree.files}) {
        for (auto id : *ids) {
          if (kept.contains(id)) continue;
          auto inode = co_await Inode::snapshotLoad(*txn, id);
          CO_ASSERT_OK(inode);
          CO_ASSERT_FALSE(inode->has_value());
        }
      }
      auto left = co_await entries(gc, Type::ExecDir);
      CO_ASSERT_OK(left);
      CO_ASSERT_TRUE(left->empty());
    }());
  }
}

// Blob directories in a split tree are unlinked and handed to the blob queue as opaque leaves,
// whichever unit meets them; none is entered or moved to the orphan directory.
TEST_F(TestGcDirectoryBatch, BlobDirectoriesInSplitTreeAreQueued) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    configure(config, 4);
    config.mock_meta().set_enable_blob_dir(true);
    config.mock_meta().gc().set_gc_directory_concurrent(4);
    auto engine = std::make_shared<GcDirectoryBatchEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &meta = cluster.meta().getOperator();
    auto &gc = manual(cluster.meta().getGcManager());
    auto created = co_await createSplitTree(meta, 8);
    CO_ASSERT_OK(created);
    auto &[tree, x] = *created;
    std::map<InodeId, InodeId> blobs;  // Blob directory -> its parent.
    auto addBlob = [&](std::string path, InodeId parent) -> CoTask<void> {
      auto blob = co_await meta.mkdirs(MkdirsReq(SUPER_USER, path, p755, false, std::nullopt, true));
      CO_ASSERT_OK(blob);
      CO_ASSERT_TRUE(blob->stat.isBlobDir());
      blobs.emplace(blob->stat.id, parent);
    };
    co_await addBlob("a/x/0-blob", x);
    for (size_t child = 1; child <= 8; ++child) {
      const auto dir = tree.directories[1 + child];
      for (size_t i = 0; i < 4; ++i) {
        auto file = co_await meta.create({SUPER_USER, fmt::format("a/x/{}/f{}", child, i), {}, O_RDONLY, p644});
        CO_ASSERT_OK(file);
        tree.files.push_back(file->stat.id);
      }
      co_await addBlob(fmt::format("a/x/{}/blob", child), dir);
    }
    auto task = co_await queueTree(meta, gc);
    CO_ASSERT_OK(task);
    watch(*engine, tree, *task);
    engine->observation.withWLock([&](auto &o) {
      o.watchRanges = true;
      o.yieldReadKeys = {o.rootKey};
    });
    config.mock_meta().gc().set_enable(true);
    CO_ASSERT_OK(co_await runDirectory(gc, *task));
    CO_ASSERT_TRUE(split(*engine, x));
    co_await checkCompleted(gc, *engine, tree);

    auto txn = engine->createReadonlyTransaction();
    for (const auto &[blob, parent] : blobs) {
      auto inode = co_await Inode::snapshotLoad(*txn, blob);
      CO_ASSERT_OK(inode);
      CO_ASSERT_TRUE(inode->has_value());
      CO_ASSERT_TRUE((**inode).isBlobDir());
      CO_ASSERT_EQ((**inode).nlink, 0);
      CO_ASSERT_EQ((**inode).asDirectory().parent, parent);  // Not moved to the orphan directory.
    }
    auto queued = co_await entries(gc, Type::EntryBlob);
    CO_ASSERT_OK(queued);
    std::set<InodeId> queuedBlobs;
    for (const auto &entry : *queued) queuedBlobs.insert(entry.as<GcBlob>().dir);
    CO_ASSERT_EQ(queued->size(), blobs.size());
    std::set<InodeId> expected;
    for (const auto &[blob, parent] : blobs) expected.insert(blob);
    CO_ASSERT_EQ(queuedBlobs, expected);
  }());
}

// Files also linked from outside a split tree keep their inode and the outside link. A file
// linked from directories that different units handle loses only its links inside the tree.
TEST_F(TestGcDirectoryBatch, OutsideHardlinksSurviveSplitTree) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    configure(config, 4);
    config.mock_meta().gc().set_gc_directory_concurrent(4);
    auto engine = std::make_shared<GcDirectoryBatchEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &meta = cluster.meta().getOperator();
    auto &gc = manual(cluster.meta().getGcManager());
    CO_ASSERT_OK(co_await meta.mkdirs({SUPER_USER, "outside", p755, false}));
    auto created = co_await createSplitTree(meta, 8);
    CO_ASSERT_OK(created);
    auto &[tree, x] = *created;
    std::map<std::string, InodeId> linked;  // Outside path -> inode.
    for (size_t child = 1; child <= 8; ++child) {
      for (size_t i = 0; i < 4; ++i) {
        const auto path = fmt::format("a/x/{}/f{}", child, i);
        auto file = co_await meta.create({SUPER_USER, path, {}, O_RDONLY, p644});
        CO_ASSERT_OK(file);
        if (i) {
          tree.files.push_back(file->stat.id);
          continue;
        }
        const auto outside = fmt::format("outside/l{}", child);
        CO_ASSERT_OK(co_await meta.hardLink({SUPER_USER, path, outside, AtFlags(AT_SYMLINK_NOFOLLOW)}));
        linked.emplace(outside, file->stat.id);
      }
    }
    auto shared = co_await meta.create({SUPER_USER, "a/x/1/s", {}, O_RDONLY, p644});
    CO_ASSERT_OK(shared);
    CO_ASSERT_OK(co_await meta.hardLink({SUPER_USER, "a/x/1/s", "a/x/8/s", AtFlags(AT_SYMLINK_NOFOLLOW)}));
    CO_ASSERT_OK(co_await meta.hardLink({SUPER_USER, "a/x/1/s", "outside/s", AtFlags(AT_SYMLINK_NOFOLLOW)}));
    linked.emplace("outside/s", shared->stat.id);
    auto task = co_await queueTree(meta, gc);
    CO_ASSERT_OK(task);
    watch(*engine, tree, *task);
    engine->observation.withWLock([&](auto &o) {
      o.watchRanges = true;
      o.yieldReadKeys = {o.rootKey};
    });
    config.mock_meta().gc().set_enable(true);
    CO_ASSERT_OK(co_await runDirectory(gc, *task));
    CO_ASSERT_TRUE(split(*engine, x));
    // Linked inodes are neither removed nor queued as files.
    co_await checkCompleted(gc, *engine, tree);
    for (const auto &[path, id] : linked) {
      auto stat = co_await meta.stat({SUPER_USER, path, AtFlags()});
      CO_ASSERT_OK(stat);
      CO_ASSERT_EQ(stat->stat.id, id);
      CO_ASSERT_EQ(stat->stat.nlink, 1);
    }
  }());
}

// A directory splits only after its unit reclaimed gc_directory_split_threshold entries below it; a
// smaller tree runs as a single DFS even when permits are idle. 0 disables splitting.
TEST_F(TestGcDirectoryBatch, SplitWaitsForThreshold) {
  for (size_t threshold : {8ul, 1000ul, 0ul}) {
    SCOPED_TRACE(threshold);
    folly::coro::blockingWait([&]() -> CoTask<void> {
      MockCluster::Config config;
      configure(config, 4);
      config.mock_meta().gc().set_gc_directory_concurrent(4);
      config.mock_meta().gc().set_gc_directory_split_threshold(threshold);
      auto engine = std::make_shared<GcDirectoryBatchEngine>();
      auto cluster = MockCluster::create(engine, config);
      auto &meta = cluster.meta().getOperator();
      auto &gc = manual(cluster.meta().getGcManager());
      auto tree = co_await createTree(meta, 4, true);
      CO_ASSERT_OK(tree);
      auto task = co_await queueTree(meta, gc);
      CO_ASSERT_OK(task);
      watch(*engine, *tree, *task);
      engine->observation.withWLock([](auto &o) { o.watchRanges = true; });
      config.mock_meta().gc().set_enable(true);
      CO_ASSERT_OK(co_await runDirectory(gc, *task));
      const auto observed = engine->observation.copy();
      if (!threshold || threshold > observed.watched.size()) {
        CO_ASSERT_TRUE(observed.rangeReads.empty());  // Never split: no unit ever read a name range.
      } else {
        // Units read their name ranges only after the first two batches of four reached the threshold.
        CO_ASSERT_FALSE(observed.rangeReads.empty());
        for (const auto &[range, commits] : observed.rangeReads) CO_ASSERT_GE(commits, threshold / 4);
      }
      co_await checkCompleted(gc, *engine, *tree);
    }());
  }
}

// Subtrees below the split threshold stay whole inside a tree that splits: only the root, below
// which the threshold was reached, is shared.
TEST_F(TestGcDirectoryBatch, SmallSubtreesAreNotSplit) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    configure(config, 4);
    config.mock_meta().gc().set_gc_directory_concurrent(4);
    config.mock_meta().gc().set_gc_directory_split_threshold(12);
    auto engine = std::make_shared<GcDirectoryBatchEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &meta = cluster.meta().getOperator();
    auto &gc = manual(cluster.meta().getGcManager());
    auto tree = co_await createTree(meta, 0);
    CO_ASSERT_OK(tree);
    // Each child holds 5 entries with itself. Even counted with one extra batch of 4, that stays
    // below the threshold of three batches.
    for (size_t child = 1; child <= 8; ++child) {
      auto dir = co_await meta.mkdirs({SUPER_USER, fmt::format("a/{}", child), p755, false});
      CO_ASSERT_OK(dir);
      tree->directories.push_back(dir->stat.id);
      for (size_t i = 0; i < 4; ++i) {
        auto file = co_await meta.create({SUPER_USER, fmt::format("a/{}/f{}", child, i), {}, O_RDONLY, p644});
        CO_ASSERT_OK(file);
        tree->files.push_back(file->stat.id);
      }
    }
    auto task = co_await queueTree(meta, gc);
    CO_ASSERT_OK(task);
    watch(*engine, *tree, *task);
    engine->observation.withWLock([](auto &o) { o.watchRanges = true; });
    config.mock_meta().gc().set_enable(true);
    CO_ASSERT_OK(co_await runDirectory(gc, *task));
    const auto observed = engine->observation.copy();
    CO_ASSERT_FALSE(observed.rangeReads.empty());
    const auto rootPrefix = DirEntry::packKey(tree->directories.front(), "");
    for (const auto &[range, commits] : observed.rangeReads) CO_ASSERT_TRUE(range.first.starts_with(rootPrefix));
    co_await checkCompleted(gc, *engine, *tree);
  }());
}

// A hot shrink applies to running trees at their quota boundary: trees holding permits beyond the
// new limit requeue there, and the permits settle at the new limit.
TEST_F(TestGcDirectoryBatch, HotShrinkRotatesRunningTreesAtQuota) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    configure(config, 4);
    auto &gcConfig = config.mock_meta().gc();
    gcConfig.set_gc_directory_concurrent(4);
    gcConfig.set_gc_directory_quota(8);
    auto engine = std::make_shared<GcDirectoryBatchEngine>();
    auto cluster = MockCluster::create(engine, config);
    auto &meta = cluster.meta().getOperator();
    auto &gc = manual(cluster.meta().getGcManager());
    std::vector<InodeId> roots;
    std::set<std::string> watched;
    for (size_t t = 0; t < 4; ++t) {
      auto root = co_await meta.mkdirs({SUPER_USER, fmt::format("t{}", t), p755, false});
      CO_ASSERT_OK(root);
      roots.push_back(root->stat.id);
      watched.insert(Inode::packKey(root->stat.id));
      for (size_t i = 0; i < 24; ++i) {
        auto file = co_await meta.create({SUPER_USER, fmt::format("t{}/f{:02}", t, i), {}, O_RDONLY, p644});
        CO_ASSERT_OK(file);
        watched.insert(Inode::packKey(file->stat.id));
      }
      CO_ASSERT_OK(co_await meta.remove({SUPER_USER, fmt::format("t{}", t), AtFlags(), true}));
    }
    auto tasks = co_await transferTrees(gc);
    CO_ASSERT_OK(tasks);
    CO_ASSERT_EQ(tasks->size(), 4);
    engine->observation.withWLock([&](auto &o) { o.watched = watched; });
    size_t shrunkAt = 0;
    engine->afterDeletionCommit = [&](size_t commits) -> CoTryTask<void> {
      if (commits == 4) {
        // Through the config entry, like an operator: the GcManager callback resizes the permits.
        CO_RETURN_ON_ERROR(gcConfig.update(toml::parse("gc_directory_concurrent = 1"), true));
        shrunkAt = commits;
      }
      co_return Void{};
    };
    gcConfig.set_enable(true);
    std::vector<CoTryTask<void>> runs;
    for (const auto &task : *tasks) runs.push_back(runDirectory(gc, task));
    auto results = co_await folly::coro::collectAllRange(std::move(runs));
    for (auto &result : results) CO_ASSERT_OK(result);
    CO_ASSERT_EQ(shrunkAt, 4);
    CO_ASSERT_EQ(directoryPermits(gc).available(), 1);

    // Every tree either finished or requeued its root; no tree reaches its end before a boundary,
    // and the first boundary after the shrink still sees all four permits held.
    auto requeued = co_await entries(gc, Type::ExecDir);
    CO_ASSERT_OK(requeued);
    CO_ASSERT_GE(requeued->size(), 1);
    std::set<InodeId> requeuedRoots;
    for (const auto &entry : *requeued) requeuedRoots.insert(entry.as<GcDirectory>().directories.front().dir);
    CO_ASSERT_EQ(requeuedRoots.size(), requeued->size());
    auto txn = engine->createReadonlyTransaction();
    for (auto id : roots) {
      auto inode = co_await Inode::snapshotLoad(*txn, id);
      CO_ASSERT_OK(inode);
      CO_ASSERT_EQ(inode->has_value(), requeuedRoots.contains(id));
    }

    // Under the new limit a single tree renews its quota and finishes.
    for (const auto &entry : *requeued) CO_ASSERT_OK(co_await runDirectory(gc, entry));
    auto left = co_await entries(gc, Type::ExecDir);
    CO_ASSERT_OK(left);
    CO_ASSERT_TRUE(left->empty());
    auto after = engine->createReadonlyTransaction();
    for (auto id : roots) {
      auto inode = co_await Inode::snapshotLoad(*after, id);
      CO_ASSERT_OK(inode);
      CO_ASSERT_FALSE(inode->has_value());
    }
    CO_ASSERT_EQ(directoryPermits(gc).available(), 1);
    CO_ASSERT_OK(gcConfig.update(toml::parse("gc_directory_concurrent = 4"), true));
  }());
}

}  // namespace hf3fs::meta::server
