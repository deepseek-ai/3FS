#pragma once

#include <atomic>
#include <cstddef>
#include <folly/Function.h>
#include <folly/Synchronized.h>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "common/app/NodeId.h"
#include "common/utils/BackgroundRunner.h"
#include "fbs/meta/Schema.h"
#include "meta/store/Inode.h"

namespace hf3fs::meta::server {

struct GcConfig;
class GcManager;
struct GcSessionView;

// Persistent GC queues, stored in their own key space (`KeyPrefix::GcQueue`) instead of directories
// under InodeId::gcRoot(). Every logical queue has its own contiguous key range:
//
//   GCQU | node(u32 BE) | type(u8) | shard(u8) | 0x00 | index(u32 BE)  padding value
//   GCQU | node         | type     | shard     | 0x01 | order           task
//
// The order suffix carries the task's identity and scheduling order:
//
//   entry-file / entry-dir / entry-blob   time(u64 BE us) | versionstamp(10) | seq(u32 BE)
//   retry                                 time(u64 BE us) | kind(u8) | versionstamp | seq
//   exec-dir                              versionstamp | seq
//   exec-file                             priority(u8) | versionstamp | seq
//
// Timed queues are scanned up to "now - delay"; the versionstamp makes every key unique, so a key
// is a task's identity. Execution payloads also store their enqueue time for metrics, without
// affecting ordering. The file execution queue is a
// priority queue: the priority byte sorts large batches ahead of small ones. Each queue type stores
// exactly one payload type (GcPendingFile, GcFileBatch, GcDirectory, GcBlob); only the retry queue
// mixes them, tagged by `kind`.
//
// A task is one unit of reclamation. Directory tasks also retain progress in the surviving tree;
// their DFS stack is not persisted. Pending files keep their inode (nlink == 0) until transfer
// to execution checks sessions and deletes the inode. FDB mode checks in the same transaction;
// memory mode uses a complete scan admitted by the entry delay. Execution only removes chunks.
// Ownership stays per node: a queue is writable while its node is active, and shard counts are
// compile-time constants.
//
// CLI-written padding helps keep manually split FDB ranges from merging again; physical FDB
// shards need not map one-to-one to queues. Meta never touches padding, and no task lives there. Storage
// removal and permission helpers come from GcManager; the pre-v2 `GC-Node-*` directories are
// handled by GcLegacyQueues.
class GcQueues {
 public:
  using Type = GcQueueType;
  using Kind = GcTaskKind;
  using Payload = std::variant<GcPendingFile, GcFileBatch, GcDirectory, GcBlob>;

  // Identifies one queue. Ordering follows the key layout.
  struct QueueId {
    flat::NodeId node;
    Type type;
    size_t shard;

    auto operator<=>(const QueueId &o) const = default;
  };

  // A persisted task: its owning queue, full FDB key and encoded ordering within that queue.
  struct Entry {
    QueueId queueId;
    std::string taskKey;  // Full FDB key, used for reads, conflict checks and deletion.
    std::string sortKey;  // Priority/time + versionstamp + sequence; unique within queueId.
    Payload payload;

    Kind kind() const { return static_cast<Kind>(payload.index()); }
    template <typename P>
    const P &as() const {
      return std::get<P>(payload);
    }
  };

  explicit GcQueues(GcManager &manager)
      : manager_(manager) {}
  void init();
  void start(CPUExecutorGroup &executor);
  void stopAndJoin();
  // Queue an inode that just lost its last link: files wait in entry-file, directories in
  // entry-dir or entry-blob.
  CoTryTask<void> add(IReadWriteTransaction &txn, const Inode &inode, GcInfo info);

  // Shard count of one queue type. Fixed at compile time: changing it is a format change, because
  // existing tasks stay in the queues they were written to.
  static size_t shards(Type type);
  static std::string_view typeName(Type type);
  // Entry queues store enqueue time (plus their delay to become due); retry stores its due time.
  // Execution queues return their payload's enqueue time, absent on older records.
  // `versionstampOf` is the commit stamp of any entry, not a wall-clock timestamp.
  static std::optional<UtcTime> timeOf(const Entry &entry);
  static kv::Versionstamp versionstampOf(const Entry &entry);

  // Key helpers, shared with the admin CLI (`gc-queue-list`, `gc-queue-pad`).
  static std::string queuePrefix(QueueId id);
  static std::string paddingPrefix(QueueId id);
  static std::string paddingKey(QueueId id, uint32_t index);

  // Up to `limit` entries of one queue, continuing short FDB pages in the same snapshot. `after`
  // must be inside this queue's task range; `until` is an exclusive upper bound of the order suffix.
  static CoTryTask<std::vector<Entry>> list(IReadOnlyTransaction &txn,
                                            QueueId id,
                                            std::string_view after,
                                            std::string_view until,
                                            size_t limit);
  // Rebuild an entry from a raw key/value pair, e.g. a listing read by the admin CLI.
  static Result<Entry> decode(std::string_view key, std::string_view value);

  // One raw, conflict-reading page without decoding task values. `after` is a full task key.
  static CoTryTask<IReadOnlyTransaction::GetRangeResult> listRaw(IReadOnlyTransaction &txn,
                                                                 QueueId source,
                                                                 size_t limit,
                                                                 std::string_view after = {});

  // Move one bounded raw page to other nodes, replacing only the queue's node prefix.
  // Values and ordering suffixes are opaque. The caller commits/retries the transaction;
  // a short page is progress, and only an empty page returns zero. Stop on ambiguous
  // commits rather than retrying another page and exceeding the requested limit.
  static CoTryTask<size_t> move(IReadWriteTransaction &txn,
                                QueueId source,
                                std::span<const flat::NodeId> targets,
                                size_t limit,
                                size_t targetOffset = 0);
  static constexpr size_t kMoveBatchSize = 128;
  static constexpr size_t kMoveBatchBytes = 1024 * 1024;

  // Target serialized size of a small-file execution batch.
  static constexpr size_t kMaxBatchBytes = 48 * 1024;

 private:
  friend class GcDirectoryTask;
  friend class TestGcQueues;
  friend class TestGcDirectoryBatch;
  friend class TestFileHelperStatFs;
  struct Queue {
    QueueId id;
    // Dispatched tasks, counted as tasks rather than files. Each scan copies this set before
    // opening its transaction, so completion during that read cannot redispatch an old entry.
    folly::Synchronized<std::set<std::string>, std::mutex> inflight;
    // Only the serial scanner updates these. Empty/error scans back off; useful work resets it.
    size_t nextFileLane = 0;            // First lane to replenish on the next exec-file scan.
    bool nextFileSlotReserved = false;  // Tiny file windows alternate priority and round-robin slots.
    RelativeTime nextScan = RelativeTime::zero();
    Duration idleBackoff = 0_s;
    Duration lastDelay = 0_s;
  };
  // Files deleted from the store, grouped by priority, waiting to be packed into batches.
  using Batches = std::map<uint8_t, std::vector<GcFile>>;
  using FileCounts = std::map<uint8_t, size_t>;
  static FileCounts countFiles(const Batches &batches);
  static void recordEnqueuedFiles(const FileCounts &counts, std::string_view source);
  struct Spec;
  static const Spec &spec(Type type);

  static std::string_view kindName(Kind kind);
  static bool timed(Type type);
  static uint8_t filePriority(uint64_t length, const GcConfig &config);
  static const auto &fileLaneBounds();
  static std::string taskPrefix(QueueId id);
  static Result<Payload> decodePayload(Kind kind, std::string_view value);

  Duration entryDelay(Type type) const;
  QueueId pick(Type type) const;
  // Write one task. `time` is required by timed queues and ignored by execution queues.
  CoTryTask<void> append(IReadWriteTransaction &txn,
                         Type type,
                         Payload payload,
                         std::optional<UtcTime> time = std::nullopt,
                         std::optional<QueueId> queue = std::nullopt);
  // Pack files into execution batches by priority, count and serialized size.
  CoTryTask<void> flush(IReadWriteTransaction &txn, Batches &batches);
  CoTryTask<void> retry(IReadWriteTransaction &txn, const Payload &payload);
  // Return true after removing the inode; busy files keep it and enter retry individually.
  CoTryTask<bool> reclaim(IReadWriteTransaction &txn,
                          const Inode &inode,
                          Batches &batches,
                          const GcSessionView &sessions);
  void refreshWritable();
  void startQueue(const std::shared_ptr<Queue> &queue);
  CoTryTask<void> scan(const std::shared_ptr<Queue> &queue);
  static CoTryTask<std::vector<Entry>> listFileWindow(IReadOnlyTransaction &txn,
                                                      Queue &queue,
                                                      const std::set<std::string> &exclude,
                                                      size_t limit);
  CoTryTask<size_t> dispatch(const std::shared_ptr<Queue> &queue);
  CoTryTask<size_t> transfer(const Queue &queue);
  // False leaves this task untouched when its expanded file descriptor exceeds the remaining budget.
  // The first task may exceed that budget so a single large descriptor can still make progress.
  CoTryTask<bool> transferOne(IReadWriteTransaction &txn,
                              const Entry &entry,
                              Batches &batches,
                              const GcSessionView &sessions,
                              size_t &bytes,
                              bool first);
  CoTryTask<void> execute(const std::shared_ptr<Queue> &queue, Entry entry, GcSessionView sessions);
  // Retire the source and optionally persist its successor in one transaction. Keep ownership
  // until the commit is confirmed, or the worker observes shutdown and leaves recovery to restart.
  CoTryTask<void> finish(const Entry &entry, folly::Function<CoTryTask<void>(IReadWriteTransaction &)> handoff);
  CoTryTask<void> files(const Entry &entry);
  // On failure, `current` receives the root being reclaimed with the progress to persist.
  CoTryTask<void> directory(const Entry &entry,
                            GcSessionView sessions,
                            std::optional<GcDirectoryItem> *current = nullptr);
  // Move the task's current durable payload. `root` replaces the progress of the first root if it
  // is still that root.
  CoTryTask<void> requeueDirectory(const Entry &entry, Type type, const GcDirectoryItem *root = nullptr);
  CoTryTask<void> blob(const Entry &entry);
  // The first task with an order suffix in [from, until) (empty `until`: to the end of the range).
  static CoTryTask<std::optional<Entry>> head(IReadOnlyTransaction &txn,
                                              QueueId id,
                                              std::string_view from,
                                              std::string_view until);
  // Report, per execution lane, how long its oldest stored task has been waiting.
  CoTask<void> reportHeadAges();
  static CoTryTask<void> erase(IReadWriteTransaction &txn, const Entry &entry) { return txn.clear(entry.taskKey); }
  static CoTryTask<bool> exists(IReadOnlyTransaction &txn, const Entry &entry) {
    // The complete versionstamped key is the task's identity.
    auto value = co_await txn.get(entry.taskKey);
    CO_RETURN_ON_ERROR(value);
    co_return value->has_value();
  }

  GcManager &manager_;
  // Queues owned by this node, one per type and shard.
  std::map<QueueId, std::shared_ptr<Queue>> local_;
  // Nodes whose queues accept new tasks, refreshed from routing info. No key is read for this.
  folly::Synchronized<std::vector<flat::NodeId>> writable_;
  // Distinguishes keys written by one transaction, which all get the same versionstamp.
  std::atomic<uint32_t> seq_{0};
  std::unique_ptr<BackgroundRunner> runner_;
};

}  // namespace hf3fs::meta::server
