#include <algorithm>
#include <cassert>
#include <deque>
#include <folly/ScopeGuard.h>
#include <folly/experimental/coro/AsyncScope.h>
#include <folly/experimental/coro/Baton.h>
#include <folly/experimental/coro/Collect.h>
#include <folly/experimental/coro/CurrentExecutor.h>
#include <folly/experimental/coro/Mutex.h>
#include <linux/fs.h>
#include <map>
#include <mutex>
#include <utility>

#include "GcManager.h"
#include "GcQueues.h"
#include "meta/event/Event.h"
#include "meta/store/DirEntry.h"
#include "meta/store/ops/SetAttr.h"

namespace hf3fs::meta::server {

// One queue task owns an ordered list of removed roots, removed one tree after another. The surviving
// tree is the durable progress record; units and their stacks only locate the next work. No traversal
// state is added to the queue format.
//
// The work of one tree is divided into units that own disjoint parts of the tree. The root unit owns the whole tree
// except what it hands out. Every other unit owns the names (lo, bound] of its base directory and everything it enters
// below them, but never removes the base directory itself. When lanes are idle after a commit, the unit hands out the
// names after its cursor at its shallowest level that still has some, and the owner of that directory removes it only
// after every such unit finished and a full listing finds it empty.
class GcDirectoryTask {
 public:
  GcDirectoryTask(GcQueues &queues, const GcQueues::Entry &entry, GcSessionView sessions)
      : queues_(queues),
        manager_(queues.manager_),
        entry_(entry),
        sessions_(std::move(sessions)) {
    assert(!sessions_.memory || sessions_.snapshot);
  }

  CoTryTask<void> run();
  // After a failed run: the root being reclaimed, with the progress to persist on retry.
  std::optional<GcDirectoryItem> &failedRoot() { return failedRoot_; }

 private:
  struct Frame {
    InodeId dir;
    Path path;
    std::optional<DirEntry> dentry;  // The root has a queue entry instead of a parent dentry.
    // The fields below describe the unit's own levels: the base directory and every level under it.
    std::optional<std::string> bound;  // Names above it belong to other units.
    std::string cursor;                // Last name of the handled prefix of this level.
    bool tail = true;                  // The latest listing had names after the cursor; unknown counts as true.
    size_t work = 0;                   // Entries the unit reclaimed below this level, for the split threshold.
  };
  // The part of the tree a unit owns. The base directory stack[base - 1] contributes the names
  // (lo, bound]; the root unit has no base directory and owns the root.
  struct Scope {
    size_t base = 0;
    std::string lo;
  };
  struct Unit {
    uint64_t id = 0;
    std::vector<Frame> stack;
    Scope scope;
  };
  enum class Outcome {
    Continue,
    RangeDone,  // The unit's base names are gone.
    Parked,     // The owner of a shared directory has handled its own names there.
    Replan,     // A path shared with other units changed; restart the tree from its root.
    // The root is retired, by this commit or by an earlier one whose reply was lost. Retiring the
    // last root removes the task as well.
    TreeDone,
    // The task key left this queue: the task moved to another node or was removed.
    Gone,
  };
  struct BatchResult {
    Outcome outcome = Outcome::Continue;
    std::vector<Frame> stack{};
    SessionManager::SnapshotPtr snapshot{};
    size_t processed = 0;
    GcQueues::FileCounts files{};
    std::vector<Inode> removed{};  // Publish audit records only after a confirmed commit.
  };
  // Why a run over a tree ended, in order of precedence.
  enum class End {
    Gone,  // Nothing is left for this execution: no handoff, and no further roots.
    TreeDone,
    Stopped,  // The quota rotates the task, GC was disabled, or the node stops.
    Replan,
  };

  class Attempt;
  class Tree;

  // What this execution did for the root it is reclaiming. Replans of the root keep counting;
  // earlier executions are in the root's persisted progress.
  struct Progress {
    UtcTime startedAt = UtcTime::now();
    RelativeTime lastLog = RelativeTime::now();
    bool logged = false;
    size_t processed = 0;    // Quota work: reclaimed entries and path recoveries.
    size_t files = 0;        // Files queued for chunk removal.
    size_t directories = 0;  // Directories removed.
    size_t replans = 0;
  };

  void publish(const BatchResult &batch);
  // At a spent quota: whether to requeue the task. Otherwise the quota renews.
  bool yieldAtQuota();
  // Whether to log the progress of the current root now: once per interval when `periodic`, otherwise
  // at the end of a run. Always false while the interval is 0.
  bool progressDue(bool periodic) const;
  Event progressEvent(const GcDirectoryItem &root, std::string_view phase);
  // The root with this execution added to its persisted progress.
  GcDirectoryItem withProgress(const GcDirectoryItem &root) const;

  GcQueues &queues_;
  GcManager &manager_;
  const GcQueues::Entry &entry_;
  // Shared by every tree and replan of this execution.
  GcSessionView sessions_;
  size_t spent_ = 0;  // Entries since the last quota boundary.
  // Set by a renewed quota: the next batch reads the task key, so a task moved to another node or
  // removed stops within a quota instead of running the rest of its tree.
  bool checkTask_ = false;
  Progress progress_;
  std::optional<GcDirectoryItem> failedRoot_;
};

// A fresh instance is constructed INSIDE each transaction attempt. Mutations to its stack,
// counts and file batches must never escape a failed/ambiguous attempt through references.
class GcDirectoryTask::Attempt {
 public:
  Attempt(GcDirectoryTask &task,
          const GcDirectoryItem &root,
          IReadWriteTransaction &txn,
          const Unit &unit,
          size_t limit,
          GcSessionView sessions,
          bool checkTask)
      : queues_(task.queues_),
        manager_(task.manager_),
        entry_(task.entry_),
        root_(root),
        txn_(txn),
        limit_(limit),
        checkTask_(checkTask),
        result_{.stack = unit.stack},
        sessions_(std::move(sessions)),
        scope_(unit.scope) {}

  CoTryTask<BatchResult> run();

 private:
  struct LoadedFrame {
    std::optional<Inode> inode;
    std::optional<DirEntry> dentry;
  };
  // One directory page read in this attempt, until all of it is handled. Listing a wide directory
  // again after every descent costs a full page per child; the entries are protected by that
  // range read's conflicts, so keep them for the rest of this attempt.
  struct CachedPage {
    std::vector<DirEntry> entries;
    bool more = false;           // The listing continues past this page.
    size_t next = 0;             // First entry the leaf scan has not reached.
    std::vector<size_t> dirs{};  // Directory children the scan has seen, in ascending order.
    size_t nextDir = 0;          // First directory child not entered yet.
  };

  CoTryTask<void> advance();
  CoTryTask<LoadedFrame> loadFrame(size_t index);
  CoTryTask<DirEntryList> listCurrent(size_t index, size_t limit);
  // After the budget ran out on bounded names: whether they are all gone already.
  CoTryTask<void> checkDrained();
  bool hasPendingPage(size_t index) const;
  // The first stack level found missing, replaced or moved to the orphan directory, if any.
  CoTryTask<std::optional<size_t>> validatePathOrPreserveAncestor(std::vector<Result<LoadedFrame>> &loaded);
  // The root inode is gone: a lost reply may have retired it, or the task left this queue.
  CoTryTask<void> rootMissing();
  // The task key is gone: the task left this queue, or the last root retired with it.
  void taskGone(bool rootRetired);
  CoTryTask<void> processChildren(size_t index);
  CoTryTask<bool> enterDirectory(const DirEntry &child);
  // Blob directories are opaque leaves here; ordinary directories are emptied by DFS.
  CoTryTask<void> unlinkLeaf(const DirEntry &child, Inode &inode);
  CoTryTask<void> removeEmptyDirectory(const Inode &inode);
  // Advance the cursor over the handled prefix of the page. Leaves go first, so a leaf may be
  // handled before an earlier directory; the cursor must not pass that directory, or the
  // directory could never be handed out.
  void advanceCursor(size_t index);
  bool stopped() const { return result_.outcome != Outcome::Continue; }

  GcQueues &queues_;
  GcManager &manager_;
  const GcQueues::Entry &entry_;
  const GcDirectoryItem &root_;
  IReadWriteTransaction &txn_;
  flat::UserAttr user_;
  const size_t limit_;
  const bool checkTask_;  // Read the task key first: the quota has just renewed.
  const RelativeTime deadline_ = RelativeTime::now() + 1_s;
  BatchResult result_;
  GcSessionView sessions_;
  GcQueues::Batches files_;
  const Scope scope_;
  // Indexed like result_.stack; empty until listed and again once handled. A deque keeps both
  // the page and its entries stable while a descent appends one more level.
  std::deque<std::optional<CachedPage>> pages_;
  // The validated prefix of result_.stack, scoped to this transaction attempt. GC only
  // removes entries below it; moves/deletions of the prefix itself discard it immediately.
  // An empty slot is an ancestor verified by a tracked dentry read alone.
  std::vector<std::optional<Inode>> validatedPath_;
};

// One run over a root's tree, from the root as a single unit until every lane stops. A replan
// starts a new run; the tree on disk keeps the progress.
class GcDirectoryTask::Tree {
 public:
  Tree(GcDirectoryTask &task, const GcDirectoryItem &root)
      : task_(task),
        manager_(task.manager_),
        root_(root) {}

  // Fails with the first error of any lane.
  CoTryTask<End> run();

 private:
  // A directory whose names several units share. The owner handles the names up to its bound; idle
  // lanes cut the rest into units, sampling a batch of names after `frontier` at a time.
  struct Shared {
    Unit *owner = nullptr;
    std::vector<Frame> path;  // The owner's stack prefix ending at this directory.
    std::string frontier;
    bool frontierDone = false;  // Units cover every name of the latest sample; a late insertion is the owner's.
    bool extending = false;
    bool ownerParked = false;
    size_t outstanding = 0;  // Units based here that have not finished.
  };
  struct Work {
    Unit *unit;
    size_t budget;
    GcSessionView sessions;
    std::optional<GcDirectoryPermits::Permit> extra;  // Borrowed for this batch alone.
    bool checkTask = false;                           // The first batch after a renewed quota.
  };

  static constexpr size_t kMaxSharedDirectories = 16;

  CoTryTask<BatchResult> runBatch(Work &work);
  // Lane zero drives the base permit the task already owns and waits for work; the others borrow
  // one permit per batch and exit when no work is ready.
  CoTask<void> lane(bool base);
  // The coroutine boundary of every lane: an exception becomes a task error, as in other GC tasks.
  CoTask<void> guardedLane(bool base);
  // Returns nothing when the lane should exit.
  CoTask<std::optional<Work>> next(bool base, bool spawned);
  CoTask<void> extend(Shared &dir, std::unique_lock<folly::coro::Mutex> &lock);
  void complete(Unit &unit, Result<BatchResult> batch);
  void donate(Unit &unit);
  void release(Shared &dir);  // Resume a parked owner once nothing else works in its directory.
  void spawn();
  void notify();
  Unit &addUnit(std::vector<Frame> stack, Scope scope);
  Shared *frontier();
  bool stopping() const;
  void stop(End end) {
    if (!end_ || end < *end_) end_ = end;
  }
  void fail(Status status) {
    if (!error_) error_ = std::move(status);
  }
  // Read for every batch and sample, so a hot update applies to running trees too.
  size_t batchLimit() const {
    return std::clamp<size_t>(manager_.config_.gc().gc_directory_entry_batch(), 1, GcConfig::kMaxDirectoryEntryBatch);
  }

  GcDirectoryTask &task_;
  GcManager &manager_;
  const GcDirectoryItem &root_;
  folly::Executor::KeepAlive<> executor_;  // Lanes run where run() started.
  folly::coro::AsyncScope lanes_;

  // Every field below is guarded by the mutex.
  folly::coro::Mutex mutex_;
  std::map<uint64_t, Unit> units_;
  uint64_t nextUnit_ = 0;
  std::deque<Unit *> ready_;
  std::map<InodeId, Shared> shared_;
  std::vector<folly::coro::Baton *> waiters_;
  size_t inflight_ = 0;   // Batches and samples running outside the lock.
  size_t searching_ = 0;  // Lanes looking for work, including spawned lanes that have not started.
  bool closing_ = false;  // The base lane left; no lanes may be added.
  std::optional<End> end_;
  std::optional<Status> error_;  // Stops the other lanes; run() returns it.
};

CoTryTask<void> GcQueues::directory(const Entry &entry,
                                    GcSessionView sessions,
                                    std::optional<GcDirectoryItem> *current) {
  GcDirectoryTask task(*this, entry, std::move(sessions));
  auto result = co_await task.run();
  if (!result && current) *current = std::move(task.failedRoot());
  co_return result;
}

CoTryTask<void> GcDirectoryTask::run() {
  // Held until the task ends or requeues; borrowed permits come and go with single batches.
  auto base = co_await manager_.directoryPermits_.acquireBase();
  if (!base) co_return Void{};  // Shutdown preserves the durable task.
  const auto task = entry_.as<GcDirectory>();
  if (task.directories.empty()) co_return makeError(MetaCode::kInconsistent, "empty GC directory task");
  // Roots run one after another; only the units of one tree run in parallel. Retiring a root drops
  // it from the durable task, and the last one removes the task.
  for (const auto &root : task.directories) {
    progress_ = Progress{};
    auto end = End::Replan;
    while (end == End::Replan) {
      Tree tree(*this, root);
      auto result = co_await tree.run();
      if (!result) {
        if (progressDue(false)) progressEvent(root, "failed").addField("error", fmt::to_string(result.error())).log();
        failedRoot_ = withProgress(root);
        CO_RETURN_ERROR(result);
      }
      end = *result;
      if (end == End::Replan) ++progress_.replans;
    }
    // The task key left this queue: whoever owns the task now continues from the durable tree.
    if (end == End::Gone) co_return Void{};
    // A contended quota boundary or dynamic disable hands the task to the tail of its execution
    // shard. finish() leaves the original task intact on shutdown.
    if (end == End::Stopped) {
      if (progressDue(false)) progressEvent(root, "stopped").log();
      const auto current = withProgress(root);
      co_return co_await queues_.requeueDirectory(entry_, GcQueues::Type::ExecDir, &current);
    }
    // A root finished in one execution within one interval was never reported; its removal has an
    // audit record.
    if ((progress_.logged || root.progress.executions) && progressDue(false)) progressEvent(root, "done").log();
  }
  co_return Void{};
}

void GcDirectoryTask::publish(const BatchResult &batch) {
  if (batch.snapshot && batch.snapshot->generation > sessions_.snapshot->generation) {
    sessions_.snapshot = batch.snapshot;
  }
  GcQueues::recordEnqueuedFiles(batch.files, "directory");
  for (const auto &inode : batch.removed) manager_.logDirectoryGc(inode);
  spent_ += batch.processed;
  progress_.processed += batch.processed;
  for (const auto &[priority, count] : batch.files) progress_.files += count;
  progress_.directories += batch.removed.size();
}

bool GcDirectoryTask::progressDue(bool periodic) const {
  const auto interval = manager_.config_.gc().gc_directory_progress_interval();
  if (interval == 0_s) return false;
  return !periodic || RelativeTime::now() >= progress_.lastLog + interval;
}

GcDirectoryItem GcDirectoryTask::withProgress(const GcDirectoryItem &root) const {
  auto item = root;
  auto &total = item.progress;
  ++total.executions;
  total.elapsedMs += std::max<int64_t>(Duration(UtcTime::now() - progress_.startedAt).asMs().count(), 0);
  total.processed += progress_.processed;
  total.files += progress_.files;
  total.directories += progress_.directories;
  total.replans += progress_.replans;
  return item;
}

Event GcDirectoryTask::progressEvent(const GcDirectoryItem &root, std::string_view phase) {
  progress_.logged = true;
  progress_.lastLog = RelativeTime::now();
  // Totals over every execution of the root, this one included.
  const auto total = withProgress(root).progress;
  Event event(Event::Type::GCProgress);
  event.addField("phase", phase)
      .addField("inode", root.dir)
      .addField("user", root.info.user)
      .addField("origPath", root.info.origPath.string())
      .addField("startedAt", progress_.startedAt.serdeToReadable())
      .addField("executions", total.executions)
      .addField("elapsedMs", total.elapsedMs)
      .addField("processed", total.processed)
      .addField("files", total.files)
      .addField("directories", total.directories)
      .addField("replans", total.replans);
  // When the root entered the GC queues, and when this execution's record entered exec-dir.
  if (root.enqueuedAt) event.addField("enqueuedAt", root.enqueuedAt->serdeToReadable());
  if (const auto &queued = entry_.as<GcDirectory>().execEnqueuedAt) {
    event.addField("execEnqueuedAt", queued->serdeToReadable());
  }
  return event;
}

bool GcDirectoryTask::yieldAtQuota() {
  if (spent_ < manager_.config_.gc().gc_directory_quota()) return false;
  // Rotate when another task waits for a worker, or a hot shrink left more permits held than
  // allowed; otherwise keep the in-memory units and renew. A renewal also needs a session view
  // dispatch would accept, as the task bounds its staleness by a quota.
  const auto view = manager_.sessionView();
  const auto &permits = manager_.directoryPermits_;
  if (permits.queued() || permits.overLimit() || (view.memory && !view.snapshot)) return true;
  spent_ = 0;
  // Only root retirement reads the task key otherwise. Check it once per quota, so an execution
  // whose task moved to another node or was removed does not run the rest of a large tree.
  checkTask_ = true;
  return false;
}

CoTryTask<GcDirectoryTask::End> GcDirectoryTask::Tree::run() {
  executor_ = folly::getKeepAliveToken(co_await folly::coro::co_current_executor);
  ready_.push_back(&addUnit({{root_.dir, root_.info.origPath, std::nullopt}}, Scope{}));
  // The guard keeps join unconditional: destroying a scope with started lanes aborts the process.
  co_await guardedLane(true);
  co_await lanes_.joinAsync();
  if (error_) co_return makeError(std::move(*error_));
  co_return end_.value_or(End::Stopped);
}

CoTryTask<GcDirectoryTask::BatchResult> GcDirectoryTask::Tree::runBatch(Work &work) {
  auto sessions = work.sessions;
  auto result = co_await manager_.runReadWrite([&](IReadWriteTransaction &txn) -> CoTryTask<BatchResult> {
    // Every attempt checks sessions against the newest snapshot.
    if (sessions.memory) {
      auto latest = manager_.sessionManager_->snapshot();
      if (latest && latest->generation > sessions.snapshot->generation) sessions.snapshot = std::move(latest);
    }
    sessions.check = manager_.config_.gc().check_session();
    Attempt attempt(task_, root_, txn, *work.unit, work.budget, sessions, work.checkTask);
    co_return co_await attempt.run();
  });
  work.extra.reset();  // A waiting tree can start while other batches of this task are still running.
  if (result) result->snapshot = std::move(sessions.snapshot);
  co_return result;
}

GcDirectoryTask::Unit &GcDirectoryTask::Tree::addUnit(std::vector<Frame> stack, Scope scope) {
  const auto id = nextUnit_++;
  return units_.emplace(id, Unit{id, std::move(stack), std::move(scope)}).first->second;
}

bool GcDirectoryTask::Tree::stopping() const {
  return closing_ || error_ || end_ || manager_.stop_ || !manager_.config_.gc().enable();
}

void GcDirectoryTask::Tree::notify() {
  for (auto *waiter : std::exchange(waiters_, {})) waiter->post();
}

GcDirectoryTask::Tree::Shared *GcDirectoryTask::Tree::frontier() {
  // The shallowest directory first: its units are the largest.
  Shared *best = nullptr;
  for (auto &[id, dir] : shared_) {
    if (dir.frontierDone || dir.extending) continue;
    if (!best || dir.path.size() < best->path.size()) best = &dir;
  }
  return best;
}

void GcDirectoryTask::Tree::spawn() {
  if (stopping()) return;
  size_t demand = ready_.size();
  for (const auto &[id, dir] : shared_) demand += !dir.frontierDone && !dir.extending;
  if (demand <= searching_) return;
  // Only spare permits: a base request of another tree gets every returned permit first.
  auto lanes = std::min(demand - searching_, manager_.directoryPermits_.available());
  for (; lanes; --lanes) {
    ++searching_;
    lanes_.add(guardedLane(false).scheduleOn(executor_));
  }
}

void GcDirectoryTask::Tree::donate(Unit &unit) {
  const auto threshold = manager_.config_.gc().gc_directory_split_threshold();
  if (!threshold) return;  // Splitting is disabled: every tree runs as a single DFS.
  auto &stack = unit.stack;
  for (size_t level = unit.scope.base ? unit.scope.base - 1 : 0; level < stack.size(); ++level) {
    auto &frame = stack[level];
    // A small subtree stays with this unit: a split costs transactions for the shared directory.
    if (frame.work < threshold) continue;
    if (frame.cursor.empty() || !frame.tail || (frame.bound && frame.cursor >= *frame.bound)) continue;
    std::vector<Frame> path(stack.begin(), stack.begin() + level + 1);
    path.back().cursor.clear();
    path.back().tail = true;
    path.back().work = 0;  // The new unit counts its own names.
    if (frame.bound) {
      // Hand out (cursor, bound] directly. The directory is already shared, so its owner waits for it.
      auto it = shared_.find(frame.dir);
      if (it == shared_.end()) {
        fail(Status(MetaCode::kInconsistent, "GC unit bound outside a shared directory"));
        return;
      }
      ++it->second.outstanding;
      ready_.push_back(&addUnit(std::move(path), Scope{level + 1, frame.cursor}));
    } else {
      // Lanes cut the names after the cursor into units without another read here.
      path.back().bound.reset();
      shared_.emplace(frame.dir, Shared{.owner = &unit, .path = std::move(path), .frontier = frame.cursor});
    }
    frame.bound = frame.cursor;
    return;
  }
}

void GcDirectoryTask::Tree::release(Shared &dir) {
  if (!dir.ownerParked || !dir.frontierDone || dir.extending || dir.outstanding) return;
  auto *owner = dir.owner;
  auto &frame = owner->stack[dir.path.size() - 1];
  // The owner lists the whole directory again, covering insertions behind the frontier, then removes it.
  frame.bound.reset();
  frame.tail = true;
  shared_.erase(frame.dir);
  ready_.push_back(owner);
}

CoTask<void> GcDirectoryTask::Tree::extend(Shared &dir, std::unique_lock<folly::coro::Mutex> &lock) {
  // The map node stays: an extending directory is not released, and the tree outlives its lanes.
  dir.extending = true;
  ++inflight_;
  const auto id = dir.path.back().dir;
  const auto after = dir.frontier;
  lock.unlock();
  // Only the names define bounds. A failed or empty sample only ends the frontier: the owner's full
  // listing covers whatever is left.
  auto txn = manager_.kvEngine_->createReadonlyTransaction();
  auto page = co_await DirEntryList::snapshotLoad(*txn, id, after, static_cast<int32_t>(batchLimit()), false, 0, true);
  co_await mutex_.co_lock();
  lock = std::unique_lock<folly::coro::Mutex>(mutex_, std::adopt_lock);
  --inflight_;
  dir.extending = false;
  if (!page) XLOGF(WARN, "GC directory {} sample after the frontier failed: {}", id, page.error());
  if (!page || page->entries.empty()) {
    dir.frontierDone = true;
  } else {
    auto path = dir.path;
    path.back().bound = page->entries.back().name;
    ready_.push_back(&addUnit(std::move(path), Scope{dir.path.size(), after}));
    ++dir.outstanding;
    dir.frontier = page->entries.back().name;
    dir.frontierDone = !page->more;
  }
  release(dir);
  spawn();
  notify();
}

CoTask<std::optional<GcDirectoryTask::Tree::Work>> GcDirectoryTask::Tree::next(bool base, bool spawned) {
  auto lock = co_await mutex_.co_scoped_lock();
  if (!spawned) ++searching_;
  // Counted down under the lock at every return, not by a scope guard: extend() releases the lock,
  // and a lane that throws there fails the tree, so its count no longer matters.
  std::optional<GcDirectoryPermits::Permit> extra;
  if (!base && !(extra = manager_.directoryPermits_.tryBorrow())) {
    --searching_;
    co_return std::nullopt;
  }
  for (bool sampled = false;;) {
    auto *dir = stopping() ? nullptr : frontier();
    // Sample one more unit before taking a ready one while other lanes could run it, so a unit
    // that just handed out its names does not keep the lanes busy with itself alone.
    if (dir && (ready_.empty() || (!sampled && ready_.size() < searching_ + manager_.directoryPermits_.available()))) {
      sampled = true;
      co_await extend(*dir, lock);
      continue;
    }
    if (stopping()) {
      // Batches and samples in flight finish on their own and find nothing more: run() joins them.
      // A lane that died with its batch in flight cannot hold the base lane here.
      if (base) closing_ = true;
      break;
    } else if (!ready_.empty()) {
      auto *unit = ready_.front();
      ready_.pop_front();
      ++inflight_;
      --searching_;
      // Batches started together may pass the quota boundary; a single lane stops right at it.
      const auto quota = manager_.config_.gc().gc_directory_quota();
      const auto spent = task_.spent_;
      const auto budget = std::min(batchLimit(), quota > spent ? quota - spent : 1);
      co_return Work{unit, budget, task_.sessions_, std::move(extra), std::exchange(task_.checkTask_, false)};
    } else if (!base) {
      break;
    } else if (!inflight_) {
      // A parked owner resumes as soon as its last unit finishes, so some unit is always runnable.
      fail(Status(MetaCode::kInconsistent, "GC directory units stalled"));
      closing_ = true;
      break;
    }
    folly::coro::Baton baton;
    waiters_.push_back(&baton);
    lock.unlock();
    co_await baton;
    co_await mutex_.co_lock();
    lock = std::unique_lock<folly::coro::Mutex>(mutex_, std::adopt_lock);
  }
  --searching_;
  co_return std::nullopt;
}

void GcDirectoryTask::Tree::complete(Unit &unit, Result<BatchResult> batch) {
  --inflight_;
  SCOPE_EXIT {
    spawn();
    notify();
  };
  if (!batch) {
    fail(std::move(batch.error()));
    return;
  }
  task_.publish(*batch);
  if (task_.progressDue(true)) task_.progressEvent(root_, "progress").addField("units", units_.size()).log();
  // Checked for every outcome: a batch that invalidates shared work spends quota as well.
  if (task_.yieldAtQuota()) stop(End::Stopped);

  unit.stack = std::move(batch->stack);
  // The batch counts toward every level the unit still owns. A level entered during the batch gets
  // the whole batch, at most one batch more than it did.
  for (size_t level = unit.scope.base ? unit.scope.base - 1 : 0; level < unit.stack.size(); ++level) {
    unit.stack[level].work += batch->processed;
  }
  switch (batch->outcome) {
    case Outcome::Gone:
      stop(End::Gone);
      break;
    case Outcome::TreeDone:
      stop(End::TreeDone);
      break;
    case Outcome::Replan:
      stop(End::Replan);  // Every unit is dropped; the tree keeps the progress.
      break;
    case Outcome::RangeDone: {
      auto it = shared_.find(unit.stack[unit.scope.base - 1].dir);
      if (it == shared_.end()) {
        fail(Status(MetaCode::kInconsistent, "GC unit without a shared base directory"));
        break;
      }
      --it->second.outstanding;
      units_.erase(unit.id);
      release(it->second);
      break;
    }
    case Outcome::Parked: {
      auto it = shared_.find(unit.stack.back().dir);
      if (it == shared_.end() || it->second.owner != &unit) {
        fail(Status(MetaCode::kInconsistent, "GC unit parked outside its shared directory"));
        break;
      }
      it->second.ownerParked = true;
      release(it->second);
      break;
    }
    case Outcome::Continue: {
      // Hand out work only to lanes that would otherwise stay idle: an idle lane of this task, or a
      // spare permit. Units already available or still to be sampled are enough for them.
      const bool supplied = !ready_.empty() || std::any_of(shared_.begin(), shared_.end(), [](const auto &d) {
        return !d.second.frontierDone;
      });
      ready_.push_back(&unit);
      // Each shared directory keeps its owner's stack; the cap bounds the copies a deep chain of
      // single subdirectories could otherwise accumulate. Without it, the unit just goes deeper.
      if (!supplied && !stopping() && shared_.size() < kMaxSharedDirectories &&
          (searching_ || manager_.directoryPermits_.available()))
        donate(unit);
      break;
    }
  }
}

CoTask<void> GcDirectoryTask::Tree::lane(bool base) {
  for (bool first = true;; first = false) {
    // Let sibling lanes claim work between batches even when a transaction completes inline.
    if (!first) co_await folly::coro::co_reschedule_on_current_executor;
    auto work = co_await next(base, !base && first);
    if (!work) co_return;
    auto batch = co_await runBatch(*work);
    auto lock = co_await mutex_.co_scoped_lock();
    complete(*work->unit, std::move(batch));
  }
}

CoTask<void> GcDirectoryTask::Tree::guardedLane(bool base) {
  auto result = co_await folly::coro::co_awaitTry(lane(base));
  if (!result.hasException()) co_return;
  // The lane may have left its batch counted in flight or its unit out of the queues. Fail the task:
  // the other lanes stop instead of waiting for it, and the next attempt starts from the durable tree.
  auto lock = co_await mutex_.co_scoped_lock();
  if (base) closing_ = true;
  fail(Status(StatusCode::kUnknown,
              fmt::format("GC directory lane threw: {}", result.exception().what().toStdString())));
  notify();
}

CoTryTask<void> GcQueues::requeueDirectory(const Entry &entry, Type type, const GcDirectoryItem *root) {
  co_return co_await finish(entry, [&](IReadWriteTransaction &txn) -> CoTryTask<void> {
    auto value = co_await txn.get(entry.taskKey);
    CO_RETURN_ON_ERROR(value);
    if (!*value) co_return Void{};
    auto current = decode(entry.taskKey, **value);
    CO_RETURN_ON_ERROR(current);
    // A root retired by an ambiguous commit is no longer first; its progress has no record to update.
    auto *task = std::get_if<GcDirectory>(&current->payload);
    if (root && task && !task->directories.empty() && task->directories.front().dir == root->dir) {
      task->directories.front().progress = root->progress;
    }
    if (type == Type::Retry) co_return co_await retry(txn, current->payload);
    co_return co_await append(txn, type, current->payload, std::nullopt, entry.queueId);
  });
}

CoTryTask<GcDirectoryTask::BatchResult> GcDirectoryTask::Attempt::run() {
  if (checkTask_) {
    // A tracked read: a move committed while this batch runs makes it retry and stop here.
    auto value = co_await txn_.get(entry_.taskKey);
    CO_RETURN_ON_ERROR(value);
    if (!*value) {
      // After a lost reply that retired the last root, the root inode is gone as well.
      auto root = co_await Inode::load(txn_, root_.dir);
      CO_RETURN_ON_ERROR(root);
      taskGone(!root->has_value());
      co_return std::move(result_);
    }
  }
  auto user = co_await manager_.getGcUser(root_.info.user);
  CO_RETURN_ON_ERROR(user);
  user_ = std::move(*user);

  // One transaction continues across directories. Descents do not consume the entry budget;
  // bound navigation separately so a deep chain cannot keep a read-only transaction open.
  const auto maxSteps = 2 * limit_ + 1;
  for (size_t step = 0; step < maxSteps && result_.processed < limit_; ++step) {
    if (manager_.stop_ || !manager_.config_.gc().enable()) break;
    if (step && RelativeTime::now() >= deadline_) break;
    CO_RETURN_ON_ERROR(co_await advance());
    if (stopped()) break;
  }
  if (result_.processed >= limit_) CO_RETURN_ON_ERROR(co_await checkDrained());
  result_.files = GcQueues::countFiles(files_);
  CO_RETURN_ON_ERROR(co_await queues_.flush(txn_, files_));
  co_return std::move(result_);
}

bool GcDirectoryTask::Attempt::hasPendingPage(size_t index) const {
  if (index >= pages_.size() || !pages_[index]) return false;
  const auto &page = *pages_[index];
  return page.next < page.entries.size() || page.nextDir < page.dirs.size();
}

CoTryTask<DirEntryList> GcDirectoryTask::Attempt::listCurrent(size_t index, size_t limit) {
  const auto &frame = result_.stack[index];
  // Only the base directory has a lower bound, and it always has an upper bound.
  if (frame.bound) {
    const std::string_view lo = index + 1 == scope_.base ? std::string_view(scope_.lo) : std::string_view();
    co_return co_await DirEntryList::loadRange(txn_, frame.dir, lo, *frame.bound, static_cast<int32_t>(limit));
  }
  co_return co_await DirEntryList::load(txn_, frame.dir, "", static_cast<int32_t>(limit));
}

CoTryTask<void> GcDirectoryTask::Attempt::checkDrained() {
  // Typically a unit of one batch of names: without this read, a further transaction would
  // validate the whole path again only to find the range empty.
  const auto depth = result_.stack.size();
  if (stopped() || validatedPath_.size() != depth || hasPendingPage(depth - 1)) co_return Void{};
  if (depth != scope_.base && !result_.stack.back().bound) co_return Void{};
  auto rest = co_await listCurrent(depth - 1, 1);
  CO_RETURN_ON_ERROR(rest);
  if (!rest->entries.empty() || rest->more) co_return Void{};
  result_.outcome = depth == scope_.base ? Outcome::RangeDone : Outcome::Parked;
  co_return Void{};
}

void GcDirectoryTask::Attempt::advanceCursor(size_t index) {
  const auto &page = *pages_[index];
  // Every directory the scan has seen is in `dirs`, and they are entered in order. The handled
  // prefix ends at the first leaf not handled yet or the first directory not entered yet.
  const auto end = std::min(page.next, page.nextDir < page.dirs.size() ? page.dirs[page.nextDir] : page.entries.size());
  if (!end) return;
  auto &cursor = result_.stack[index].cursor;
  const auto &name = page.entries[end - 1].name;
  if (cursor < name) cursor = name;
}

CoTryTask<void> GcDirectoryTask::Attempt::advance() {
  const auto depth = result_.stack.size();
  pages_.resize(depth);
  if (!pages_[depth - 1]) {
    Result<DirEntryList> children = DirEntryList{};
    if (validatedPath_.size() == depth && validatedPath_.back()) {
      children = co_await listCurrent(depth - 1, limit_ - result_.processed);
    } else {
      // All concurrent operations here are reads. Orphan moves and child processing start only after they join.
      const auto first = std::min(validatedPath_.size(), depth - 1);
      std::vector<CoTryTask<LoadedFrame>> loads;
      for (size_t i = first; i < depth; ++i) loads.push_back(loadFrame(i));
      const auto window = std::max<size_t>(1, manager_.config_.gc().gc_directory_path_read_concurrent());
      auto [frames, page] = co_await folly::coro::collectAll(folly::coro::collectAllWindowed(std::move(loads), window),
                                                             listCurrent(depth - 1, limit_ - result_.processed));
      validatedPath_.resize(first);
      auto invalid = co_await validatePathOrPreserveAncestor(frames);
      CO_RETURN_ON_ERROR(invalid);
      if (stopped()) co_return Void{};  // rootMissing() ended the tree.
      if (*invalid) {
        const auto level = **invalid;
        ++result_.processed;
        pages_.clear();
        // Levels this unit alone owns are listed again from their parent. A change at or above a
        // directory shared with other units invalidates their paths too: every unit starts over.
        const bool shared = level < scope_.base || std::any_of(result_.stack.begin() + level,
                                                               result_.stack.end(),
                                                               [](const Frame &f) { return f.bound.has_value(); });
        if (shared) {
          result_.outcome = Outcome::Replan;
        } else {
          result_.stack.resize(level);
          validatedPath_.resize(level);  // Validated before the failure in this same call.
        }
        co_return Void{};
      }
      children = std::move(page);
    }
    CO_RETURN_ON_ERROR(children);
    pages_[depth - 1] = CachedPage{.entries = std::move(children->entries), .more = children->more};
  }

  // Handled pages are dropped below, so an empty page is a fresh listing: here or by enterDirectory().
  auto &page = *pages_[depth - 1];
  if (page.entries.empty()) {
    if (page.more) co_return makeError(StatusCode::kDataCorruption, "empty GC directory page with more entries");
    if (depth == scope_.base) {
      result_.outcome = Outcome::RangeDone;
    } else if (result_.stack.back().bound) {
      result_.outcome = Outcome::Parked;  // Other units still own names here; the owner removes it later.
    } else {
      CO_RETURN_ON_ERROR(co_await removeEmptyDirectory(*validatedPath_.back()));
      result_.stack.pop_back();
      validatedPath_.pop_back();
      pages_.pop_back();
    }
    co_return Void{};
  }

  CO_RETURN_ON_ERROR(co_await processChildren(depth - 1));
  advanceCursor(depth - 1);
  // A hint for handing out the rest of this level: whether names after the cursor remain.
  auto &frame = result_.stack[depth - 1];
  frame.tail = page.more || frame.cursor < page.entries.back().name;
  // List again once handled: removed entries are gone, and the rest of the directory follows.
  if (!hasPendingPage(depth - 1)) pages_[depth - 1].reset();
  co_return Void{};
}

CoTryTask<GcDirectoryTask::Attempt::LoadedFrame> GcDirectoryTask::Attempt::loadFrame(size_t index) {
  const auto &frame = result_.stack[index];
  LoadedFrame loaded;
  if (frame.dentry) {
    if (index < validatedPath_.size()) {
      loaded.dentry = frame.dentry;  // Returning to an edge already read in this attempt.
    } else {
      auto edge = co_await DirEntry::load(txn_, frame.dentry->parent, frame.dentry->name);
      CO_RETURN_ON_ERROR(edge);
      loaded.dentry = std::move(*edge);
    }
    const auto &edge = loaded.dentry;
    if (!edge || edge->id != frame.dir || edge->uuid != frame.dentry->uuid) co_return LoadedFrame{};
    if (!edge->isDirectory()) co_return makeError(MetaCode::kInconsistent, "GC path entry is not a directory");
    // Namespace operations update a directory's edge and mirrored ACL transactionally.
    // A restricted or legacy edge takes the inode path, including the empty-directory exception.
    if (index + 1 < result_.stack.size() && edge->dirAcl && GcManager::directoryAclAllowsGc(*edge->dirAcl, user_, true))
      co_return loaded;
  }
  auto inode = co_await Inode::load(txn_, frame.dir);
  CO_RETURN_ON_ERROR(inode);
  if (!*inode) {
    if (!index) co_return LoadedFrame{};  // Checked against the task by rootMissing().
    co_return makeError(MetaCode::kInconsistent, fmt::format("missing GC directory {}", frame.dir));
  }
  loaded.inode = std::move(*inode);
  co_return loaded;
}

CoTryTask<void> GcDirectoryTask::Attempt::rootMissing() {
  // Only the root unit retires the root, after every other unit finished, in a transaction that
  // reads the task key. After a lost reply the key lacks this root, or is gone with the last root;
  // a task that moved to another node is gone here as well.
  auto value = co_await txn_.get(entry_.taskKey);
  CO_RETURN_ON_ERROR(value);
  if (!*value) {
    taskGone(true);
    co_return Void{};
  }
  GcDirectory task;
  if (auto decoded = serde::deserialize(task, **value); !decoded) co_return makeError(std::move(decoded.error()));
  if (task.directories.empty() || task.directories.front().dir == root_.dir) {
    co_return makeError(MetaCode::kInconsistent, fmt::format("invalid GC directory {}", root_.dir));
  }
  result_.outcome = Outcome::TreeDone;
  co_return Void{};
}

void GcDirectoryTask::Attempt::taskGone(bool rootRetired) {
  // Retiring the last root removes the task with the root inode: a lost reply hid that commit, or
  // the new owner of a moved task retired it. Either way the root is done and nothing is left.
  // Otherwise whoever owns the task now continues from the durable tree.
  const auto &roots = entry_.as<GcDirectory>().directories;
  result_.outcome = rootRetired && roots.back().dir == root_.dir ? Outcome::TreeDone : Outcome::Gone;
}

CoTryTask<std::optional<size_t>> GcDirectoryTask::Attempt::validatePathOrPreserveAncestor(
    std::vector<Result<LoadedFrame>> &loaded) {
  const auto first = validatedPath_.size();
  for (size_t i = first; i < result_.stack.size(); ++i) {
    auto &frame = result_.stack[i];
    CO_RETURN_ON_ERROR(loaded[i - first]);
    auto &[inode, dentry] = *loaded[i - first];
    if (i == 0) {
      if (!inode) {
        CO_RETURN_ON_ERROR(co_await rootMissing());
        co_return std::nullopt;
      }
      // Root inode and task retire atomically. Preserve a dangling task for repair.
      if (!inode->isDirectory() || inode->isBlobDir() || inode->nlink || (inode->acl.iflags & FS_IMMUTABLE_FL)) {
        co_return makeError(MetaCode::kInconsistent, fmt::format("invalid GC directory {}", frame.dir));
      }
    } else {
      if (!dentry) co_return i;  // loadFrame found a missing or replaced edge.
      frame.dentry = std::move(dentry);
      if (!inode) {
        validatedPath_.emplace_back(std::nullopt);
        continue;
      }
      if (!inode->isDirectory() || inode->isBlobDir() || inode->nlink != 1 ||
          inode->asDirectory().parent != frame.dentry->parent ||
          (!inode->asDirectory().name.empty() && inode->asDirectory().name != frame.dentry->name)) {
        co_return makeError(MetaCode::kInconsistent, fmt::format("invalid GC subdirectory {}", frame.dir));
      }
      auto moved = co_await manager_.moveToOrphanIfNeeded(txn_,
                                                          *frame.dentry,
                                                          *inode,
                                                          user_,
                                                          GcInfo{user_.uid, result_.stack[i - 1].path});
      CO_RETURN_ON_ERROR(moved);
      if (*moved) co_return i;
    }
    validatedPath_.push_back(std::move(*inode));
  }
  co_return std::nullopt;
}

CoTryTask<bool> GcDirectoryTask::Attempt::enterDirectory(const DirEntry &child) {
  const auto parent = result_.stack.back().dir;
  const auto &path = result_.stack.back().path;
  // List the first page along with the inode read: a directory that stays is entered right away,
  // and an empty one is removed without another listing.
  auto [inode, page] = co_await folly::coro::collectAll(
      child.loadInode(txn_),
      DirEntryList::load(txn_, child.id, "", static_cast<int32_t>(limit_ - result_.processed)));
  CO_RETURN_ON_ERROR(inode);
  if (inode->asDirectory().parent != parent) {
    co_return makeError(MetaCode::kInconsistent, "GC child has a different parent");
  }
  auto moved = co_await manager_.moveToOrphanIfNeeded(txn_, child, *inode, user_, GcInfo{user_.uid, path});
  CO_RETURN_ON_ERROR(moved);
  if (*moved) {
    ++result_.processed;
    co_return false;
  }
  if (!inode->nlink) co_return makeError(MetaCode::kInconsistent, "GC child is already unlinked");
  if (inode->isBlobDir()) {
    CO_RETURN_ON_ERROR(co_await unlinkLeaf(child, *inode));
    co_return false;
  }
  if (inode->nlink != 1 || (!inode->asDirectory().name.empty() && inode->asDirectory().name != child.name)) {
    co_return makeError(MetaCode::kInconsistent, "invalid GC subdirectory");
  }
  if (std::any_of(result_.stack.begin(), result_.stack.end(), [&](const auto &f) { return f.dir == child.id; })) {
    co_return makeError(MetaCode::kInconsistent, "GC directory tree has a cycle");
  }
  CO_RETURN_ON_ERROR(page);
  // The tracked parent listing and inode read already protect this path edge in this attempt.
  auto childPath = path / child.name;
  result_.stack.push_back({child.id, std::move(childPath), child});
  validatedPath_.push_back(std::move(*inode));
  pages_.push_back(CachedPage{.entries = std::move(page->entries), .more = page->more});
  co_return true;
}

CoTryTask<void> GcDirectoryTask::Attempt::processChildren(size_t index) {
  const auto window = std::max<size_t>(1, manager_.config_.gc().gc_batch_read_concurrent());
  const auto shouldYield = [&] {
    return result_.processed >= limit_ || manager_.stop_ || !manager_.config_.gc().enable() ||
           (result_.processed && RelativeTime::now() >= deadline_);
  };
  // Leaves first, so an orphan move or Blob unlink keeps the parent page usable for the next
  // directory child. The scan position survives a descent: the entries it already returned stay
  // in cache instead of being listed again from the start of the directory.
  auto &page = *pages_[index];
  size_t scan = page.next;
  for (; scan < page.entries.size() && !shouldYield();) {
    std::vector<size_t> leaves;
    std::vector<CoTryTask<Inode>> loads;
    for (; scan < page.entries.size() && leaves.size() < window; ++scan) {
      const auto &child = page.entries[scan];
      if (child.isDirectory()) {
        if (page.dirs.empty() || page.dirs.back() < scan) page.dirs.push_back(scan);
        continue;
      }
      // A second link to the same inode starts a new window so its read observes the first unlink.
      if (std::any_of(leaves.begin(), leaves.end(), [&](size_t k) { return page.entries[k].id == child.id; })) break;
      leaves.push_back(scan);
      loads.push_back(child.loadInode(txn_));
    }
    if (loads.empty()) break;
    auto loaded = co_await folly::coro::collectAllRange(std::move(loads));
    for (size_t j = 0; j < loaded.size(); ++j) {
      if (shouldYield()) {
        page.next = leaves[j];
        co_return Void{};
      }
      auto &inode = loaded[j];
      CO_RETURN_ON_ERROR(inode);
      const auto &child = page.entries[leaves[j]];
      auto moved = co_await manager_.moveToOrphanIfNeeded(txn_,
                                                          child,
                                                          *inode,
                                                          user_,
                                                          GcInfo{user_.uid, result_.stack.back().path});
      CO_RETURN_ON_ERROR(moved);
      if (*moved) {
        ++result_.processed;
      } else {
        if (!inode->nlink) co_return makeError(MetaCode::kInconsistent, "GC child is already unlinked");
        CO_RETURN_ON_ERROR(co_await unlinkLeaf(child, *inode));
      }
      page.next = leaves[j] + 1;
    }
  }
  page.next = scan;

  while (page.nextDir < page.dirs.size() && !shouldYield()) {
    auto descended = co_await enterDirectory(page.entries[page.dirs[page.nextDir]]);
    CO_RETURN_ON_ERROR(descended);
    ++page.nextDir;
    if (*descended) break;
  }
  co_return Void{};
}

CoTryTask<void> GcDirectoryTask::Attempt::unlinkLeaf(const DirEntry &child, Inode &inode) {
  --inode.nlink;  // processChildren validated this link before dispatching the leaf.
  SetAttr::advanceAuto(inode.ctime, UtcTime::now().castGranularity(manager_.config_.time_granularity()));
  CO_RETURN_ON_ERROR(co_await child.remove(txn_));
  ++result_.processed;
  if (inode.nlink) {
    CO_RETURN_ON_ERROR(co_await inode.store(txn_));  // Other hardlinks still make it reachable.
  } else if (inode.isSymlink() || inode.isSpecial()) {
    CO_RETURN_ON_ERROR(co_await inode.remove(txn_));
  } else if (inode.isBlobDir()) {
    CO_RETURN_ON_ERROR(co_await inode.store(txn_));
    CO_RETURN_ON_ERROR(co_await queues_.add(txn_, inode, GcInfo{user_.uid, result_.stack.back().path / child.name}));
  } else {
    // Persist busy files unlinked; otherwise only their execution record survives this commit.
    auto reclaimed = co_await queues_.reclaim(txn_, inode, files_, sessions_);
    CO_RETURN_ON_ERROR(reclaimed);
    if (!*reclaimed) CO_RETURN_ON_ERROR(co_await inode.store(txn_));
  }
  co_return Void{};
}

CoTryTask<void> GcDirectoryTask::Attempt::removeEmptyDirectory(const Inode &inode) {
  const auto &frame = result_.stack.back();
  GcDirectory task;
  if (!frame.dentry) {
    // Only this transaction rewrites the task. Read it so a task moved to another node is not
    // written back here; the new owner retires this root, and this execution stops.
    auto value = co_await txn_.get(entry_.taskKey);
    CO_RETURN_ON_ERROR(value);
    if (!*value) {
      result_.outcome = Outcome::Gone;
      co_return Void{};
    }
    if (auto decoded = serde::deserialize(task, **value); !decoded) co_return makeError(std::move(decoded.error()));
    if (task.directories.empty() || task.directories.front().dir != frame.dir) {
      co_return makeError(MetaCode::kInconsistent, fmt::format("GC task does not start at root {}", frame.dir));
    }
  }
  // Conflict with insertion, and retire the inode and its reference atomically. Subsequent
  // steps can see these deletions and continue at the parent within this same transaction.
  auto beginKey = DirEntry::packKey(frame.dir, "");
  CO_RETURN_ON_ERROR(co_await txn_.addReadConflictRange(beginKey, kv::TransactionHelper::prefixListEndKey(beginKey)));
  CO_RETURN_ON_ERROR(co_await inode.remove(txn_));
  if (frame.dentry) {
    // validatePathOrPreserveAncestor has conflict-read this exact dentry's identity.
    CO_RETURN_ON_ERROR(co_await frame.dentry->remove(txn_));
  } else {
    task.directories.erase(task.directories.begin());
    if (task.directories.empty()) {
      CO_RETURN_ON_ERROR(co_await GcQueues::erase(txn_, entry_));
    } else {
      CO_RETURN_ON_ERROR(co_await txn_.set(entry_.taskKey, serde::serialize(task)));
    }
    result_.outcome = Outcome::TreeDone;
  }
  result_.removed.push_back(inode);
  ++result_.processed;
  co_return Void{};
}

}  // namespace hf3fs::meta::server
