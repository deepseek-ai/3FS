#include "GcQueues.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <deque>
#include <folly/Random.h>
#include <folly/ScopeGuard.h>
#include <folly/String.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/Collect.h>
#include <folly/experimental/coro/Sleep.h>
#include <folly/lang/Bits.h>
#include <limits>
#include <linux/fs.h>

#include "common/kv/KeyPrefix.h"
#include "common/serde/Serde.h"
#include "common/utils/SerDeser.h"
#include "meta/components/FileHelper.h"
#include "meta/components/GcManager.h"
#include "meta/store/FileSession.h"
#include "meta/store/Inode.h"

namespace hf3fs::meta::server {
namespace {

monitor::CountRecorder gcEnqueue("meta_server.gc_enqueue");
monitor::CountRecorder gcFilesEnqueued("meta_server.gc_files_enqueued");
monitor::CountRecorder gcFilesCompleted("meta_server.gc_files_completed");
monitor::CountRecorder gcBusy("meta_server.gc_busy");
monitor::CountRecorder gcSkipSessionCheck("meta_server.gc_skip_session_check");
// Age of the oldest task still stored in each execution lane; 0 when the lane is empty.
monitor::ValueRecorder gcQueueHeadAgeMs("meta_server.gc_queue_head_age_ms", std::nullopt, false, true);

// Read-session state per pending inode whose directory owner answered.
struct ReadHolds {
  std::map<InodeId, ReadSessionState> states;
  UtcTime checkedAt;
  SteadyTime validUntil;
};

// Idle small/medium files whose dynamic stripe has not reached its maximum may skip the
// session range read. Large files and a zero threshold always retain the check.
bool gcNeedsSessionCheck(const Inode &inode, const GcConfig &config) {
  const auto &file = inode.asFile();
  if (!file.dynStripe || file.dynStripe >= file.layout.stripeSize || file.length >= config.large_file_size()) {
    return true;
  }
  auto threshold = file.length < config.small_file_size() ? config.skip_session_check_small_file_mtime()
                                                          : config.skip_session_check_medium_file_mtime();
  if (threshold == 0_s || inode.mtime + threshold >= UtcTime::now()) return true;
  gcSkipSessionCheck.addSample(1);
  XLOGF(DBG, "Skip session check for idle partial-stripe file {}", inode.id);
  return false;
}

constexpr Duration kHeadAgeInterval = 5_s;
constexpr size_t kNumTypes = magic_enum::enum_count<GcQueueType>();
constexpr char kPaddingSpace = '\x00';
constexpr char kTaskSpace = '\x01';
constexpr size_t kTimeSize = sizeof(uint64_t);
constexpr size_t kVersionstampSize = 10;
constexpr size_t kSeqSize = sizeof(uint32_t);

template <typename T>
void putBigEndian(std::string &out, T value) {
  auto big = folly::Endian::big(value);
  out.append(reinterpret_cast<const char *>(&big), sizeof(big));
}

template <typename T>
bool getBigEndian(std::string_view &in, T &value) {
  if (in.size() < sizeof(T)) return false;
  std::memcpy(&value, in.data(), sizeof(T));
  value = folly::Endian::big(value);
  in.remove_prefix(sizeof(T));
  return true;
}

std::string timeOrder(UtcTime time) {
  std::string out;
  putBigEndian(out, static_cast<uint64_t>(std::max<int64_t>(0, time.toMicroseconds())));
  return out;
}

}  // namespace

// Static description of one queue type. `versionstamped` queues have no wall-clock eligibility;
// exec-file also sorts by priority before commit order. The other queues sort by time first.
// `executes` says whether the queue's own tasks run on the
// workers or are only handed over to another queue. The blob entry queue has both: tombstones wait
// and are then swept straight from it. `shards` is the number of logical queues of this type per
// node, each with a separate key range that can be split and padded to spread FDB writes.
struct GcQueues::Spec {
  std::string_view name;
  size_t shards;
  bool versionstamped;
  bool executes;
  std::optional<Kind> kind;
};

const GcQueues::Spec &GcQueues::spec(Type type) {
  // Ordered like GcQueueType; the assert forces a new entry when the enum grows.
  static const std::array<Spec, kNumTypes> specs{{
      {"entry-file", 4, false, false, Kind::PendingFile},
      {"entry-dir", 1, false, false, Kind::Directory},
      {"entry-blob", 1, false, true, Kind::Blob},
      {"exec-dir", 1, true, true, Kind::Directory},
      {"exec-file", 4, true, true, Kind::FileBatch},
      {"retry", 1, false, false, std::nullopt},
  }};
  static_assert(kNumTypes == 6, "add the new GcQueueType to the spec table");
  auto index = magic_enum::enum_index(type);
  XLOGF_IF(FATAL, !index, "invalid GC queue type {}", (int)type);
  return specs[*index];
}

size_t GcQueues::shards(Type type) { return spec(type).shards; }

std::string_view GcQueues::typeName(Type type) { return spec(type).name; }

std::string_view GcQueues::kindName(Kind kind) {
  switch (kind) {
    case Kind::PendingFile:
      return "pending-file";
    case Kind::FileBatch:
      return "file-batch";
    case Kind::Directory:
      return "directory";
    case Kind::Blob:
      return "blob";
  }
  return "unknown";
}

bool GcQueues::timed(Type type) { return !spec(type).versionstamped; }

std::string GcQueues::queuePrefix(QueueId id) {
  std::string key = Serializer::serRawArgs(kv::KeyPrefix::GcQueue);
  putBigEndian(key, id.node.toUnderType());
  key.push_back(static_cast<char>(id.type));
  key.push_back(static_cast<char>(id.shard));
  return key;
}

std::string GcQueues::taskPrefix(QueueId id) { return queuePrefix(id) + kTaskSpace; }

std::string GcQueues::paddingPrefix(QueueId id) { return queuePrefix(id) + kPaddingSpace; }

std::string GcQueues::paddingKey(QueueId id, uint32_t index) {
  auto key = paddingPrefix(id);
  putBigEndian(key, index);
  return key;
}

std::optional<UtcTime> GcQueues::timeOf(const Entry &entry) {
  if (entry.queueId.type == Type::ExecFile) return entry.as<GcFileBatch>().execEnqueuedAt;
  if (entry.queueId.type == Type::ExecDir) return entry.as<GcDirectory>().execEnqueuedAt;
  if (!timed(entry.queueId.type)) return std::nullopt;
  auto rest = std::string_view(entry.sortKey);
  uint64_t micros = 0;
  if (!getBigEndian(rest, micros)) return std::nullopt;
  return UtcTime::fromMicroseconds(micros);
}

kv::Versionstamp GcQueues::versionstampOf(const Entry &entry) {
  kv::Versionstamp stamp{};
  if (entry.sortKey.size() >= kVersionstampSize + kSeqSize) {
    std::memcpy(stamp.data(), entry.sortKey.data() + entry.sortKey.size() - kVersionstampSize - kSeqSize, stamp.size());
  }
  return stamp;
}

Result<GcQueues::Payload> GcQueues::decodePayload(Kind kind, std::string_view value) {
  auto load = [&](auto payload) -> Result<Payload> {
    if (auto result = serde::deserialize(payload, value); !result) return makeError(std::move(result.error()));
    return Payload{std::move(payload)};
  };
  switch (kind) {
    case Kind::PendingFile:
      return load(GcPendingFile{});
    case Kind::FileBatch:
      return load(GcFileBatch{});
    case Kind::Directory:
      return load(GcDirectory{});
    case Kind::Blob:
      return load(GcBlob{});
  }
  return makeError(MetaCode::kInconsistent, fmt::format("invalid GC task kind {}", (int)kind));
}

Result<GcQueues::Entry> GcQueues::decode(std::string_view key, std::string_view value) {
  Entry entry;
  entry.taskKey = std::string(key);
  auto rest = key;
  static const auto prefix = Serializer::serRawArgs(kv::KeyPrefix::GcQueue);
  uint32_t node;
  auto invalid = [&](std::string_view what) {
    return makeError(MetaCode::kInconsistent, fmt::format("invalid GC queue key {}: {}", folly::hexlify(key), what));
  };
  if (!rest.starts_with(prefix)) return invalid("prefix");
  rest.remove_prefix(prefix.size());
  if (!getBigEndian(rest, node) || rest.size() < 3 || rest[2] != kTaskSpace) return invalid("layout");
  auto type = magic_enum::enum_cast<Type>(static_cast<uint8_t>(rest[0]));
  if (!type) return invalid("type");
  entry.queueId = QueueId{flat::NodeId(node), *type, static_cast<uint8_t>(rest[1])};
  entry.sortKey = std::string(rest.substr(3));
  auto kind = spec(*type).kind;
  size_t expected = kVersionstampSize + kSeqSize;
  if (timed(*type)) expected += kTimeSize;
  if (*type == Type::Retry) {
    expected += 1;
    if (entry.sortKey.size() == expected)
      kind = magic_enum::enum_cast<Kind>(static_cast<uint8_t>(entry.sortKey[kTimeSize]));
    if (!kind) return invalid("retry kind");
  } else if (*type == Type::ExecFile) {
    expected += 1;
  }
  if (entry.sortKey.size() != expected) return invalid("order length");
  auto payload = decodePayload(*kind, value);
  if (!payload) {
    return makeError(MetaCode::kInconsistent,
                     fmt::format("invalid GC task {}: {}", folly::hexlify(key), payload.error()));
  }
  entry.payload = std::move(*payload);
  if (*type == Type::ExecFile && static_cast<uint8_t>(entry.sortKey.front()) != entry.as<GcFileBatch>().priority) {
    return invalid("priority");
  }
  return entry;
}

uint8_t GcQueues::filePriority(uint64_t length, const GcConfig &config) {
  switch (GcManager::fileLane(length, config)) {
    case GcManager::GcLane::FILE_SMALL:
      return GcFilePriority::kSmall;
    case GcManager::GcLane::FILE_LARGE:
      return GcFilePriority::kLarge;
    case GcManager::GcLane::FILE_XLARGE:
      return GcFilePriority::kXLarge;
    default:
      return GcFilePriority::kMedium;
  }
}

Duration GcQueues::entryDelay(Type type) const {
  switch (type) {
    case Type::EntryFile:
      return Duration(std::chrono::nanoseconds(manager_.gcFileDelayNs_.load(std::memory_order_relaxed)));
    case Type::EntryDir:
      return Duration(std::chrono::nanoseconds(manager_.gcDirectoryDelayNs_.load(std::memory_order_relaxed)));
    case Type::EntryBlob:
      return Duration(std::chrono::nanoseconds(manager_.gcBlobDelayNs_.load(std::memory_order_relaxed)));
    default:
      return 0_s;
  }
}

GcQueues::QueueId GcQueues::pick(Type type) const {
  auto node = manager_.nodeId_;
  if (manager_.config_.gc().distributed_gc()) {
    auto nodes = writable_.rlock();
    if (!nodes->empty()) node = (*nodes)[folly::Random::rand64(nodes->size())];
  }
  return QueueId{node, type, folly::Random::rand64(shards(type))};
}

CoTryTask<void> GcQueues::append(IReadWriteTransaction &txn,
                                 Type type,
                                 Payload payload,
                                 std::optional<UtcTime> time,
                                 std::optional<QueueId> queue) {
  auto kind = static_cast<Kind>(payload.index());
  auto expected = spec(type).kind;
  if ((expected && *expected != kind) || (timed(type) && !time)) {
    XLOGF(DFATAL, "GC {} task appended to {} (time {})", kindName(kind), typeName(type), time.has_value());
    co_return makeError(MetaCode::kFoundBug, "GC task does not fit its queue");
  }
  gcEnqueue.addSample(1, {{monitor::TagKey::kInstance, std::string(typeName(type))}});
  auto id = queue ? *queue : pick(type);
  XLOGF_IF(DFATAL, id.type != type, "GC task for {} written into {}", typeName(type), typeName(id.type));
  auto key = taskPrefix(id);
  if (timed(type)) key += timeOrder(*time);
  if (type == Type::Retry) key.push_back(static_cast<char>(kind));
  // The file queue is a priority queue: the priority byte sorts large batches ahead of small
  // ones, and the versionstamp keeps commit order inside one priority.
  if (type == Type::ExecFile) key.push_back(static_cast<char>(std::get<GcFileBatch>(payload).priority));
  auto offset = key.size();
  key.append(kVersionstampSize, '\xff');
  putBigEndian(key, seq_.fetch_add(1, std::memory_order_relaxed));
  // Sample inside this transaction attempt. Retries and directory continuations start a new
  // execution-queue wait; timed entry/retry delays are deliberately excluded.
  if (type == Type::ExecFile) std::get<GcFileBatch>(payload).execEnqueuedAt = UtcTime::now();
  if (type == Type::ExecDir) std::get<GcDirectory>(payload).execEnqueuedAt = UtcTime::now();
  auto value = std::visit([](const auto &p) { return serde::serialize(p); }, payload);
  co_return co_await txn.setVersionstampedKey(key, offset, value);
}

namespace {
CoTryTask<std::vector<GcQueues::Entry>> listRange(IReadOnlyTransaction &txn,
                                                  IReadOnlyTransaction::KeySelector begin,
                                                  std::string_view end,
                                                  size_t limit) {
  std::vector<GcQueues::Entry> entries;
  while (entries.size() < limit) {
    auto count = static_cast<int32_t>(std::min<size_t>(limit - entries.size(), std::numeric_limits<int32_t>::max()));
    auto result = co_await txn.snapshotGetRange(begin, {end, false}, count);
    CO_RETURN_ON_ERROR(result);
    if ((result->kvs.empty() && result->hasMore) || result->kvs.size() > size_t(count)) {
      co_return makeError(MetaCode::kInconsistent, "invalid GC queue scan page");
    }
    for (const auto &kv : result->kvs) {
      auto entry = GcQueues::decode(kv.key, kv.value);
      if (!entry) {
        XLOGF(DFATAL, "GC queue record {} cannot be decoded: {}", folly::hexlify(kv.key), entry.error());
        CO_RETURN_ERROR(entry);
      }
      entries.push_back(std::move(*entry));
    }
    if (!result->hasMore) break;
    // FDB may return a short page before reaching the requested row limit. Continue within this
    // same snapshot; otherwise an in-flight short page can hide undispatched work behind it.
    begin = {entries.back().taskKey, false};
  }
  co_return entries;
}
}  // namespace

CoTryTask<std::vector<GcQueues::Entry>> GcQueues::list(IReadOnlyTransaction &txn,
                                                       QueueId id,
                                                       std::string_view after,
                                                       std::string_view until,
                                                       size_t limit) {
  auto prefix = taskPrefix(id);
  if (!after.empty() && !after.starts_with(prefix)) {
    co_return makeError(StatusCode::kInvalidArg, "GC cursor does not belong to the selected queue's task range");
  }
  auto end = until.empty() ? kv::TransactionHelper::prefixListEndKey(prefix) : prefix + std::string(until);
  auto begin = after.empty() ? std::move(prefix) : std::string(after);
  co_return co_await listRange(txn, {begin, after.empty()}, end, limit);
}

CoTryTask<std::optional<GcQueues::Entry>> GcQueues::head(IReadOnlyTransaction &txn,
                                                         QueueId id,
                                                         std::string_view from,
                                                         std::string_view until) {
  const auto prefix = taskPrefix(id);
  const auto begin = prefix + std::string(from);
  const auto end = until.empty() ? kv::TransactionHelper::prefixListEndKey(prefix) : prefix + std::string(until);
  auto page = co_await txn.snapshotGetRange({begin, true}, {end, false}, 1);
  CO_RETURN_ON_ERROR(page);
  if (page->kvs.empty()) {
    if (page->hasMore) co_return makeError(MetaCode::kInconsistent, "invalid GC queue head page");
    co_return std::nullopt;
  }
  auto entry = decode(page->kvs.front().key, page->kvs.front().value);
  CO_RETURN_ON_ERROR(entry);
  co_return std::move(*entry);
}

const auto &GcQueues::fileLaneBounds() {
  static const auto bounds = [] {
    // Empty outer bounds extend the first and last ranges to the ends of the queue.
    std::array<std::string, GcManager::kFileLanes.size() + 1> bounds;
    for (size_t i = 1; i < GcManager::kFileLanes.size(); ++i) {
      bounds[i] = static_cast<char>(GcManager::kFileLanes[i].priority);
    }
    return bounds;
  }();
  return bounds;
}

CoTask<void> GcQueues::reportHeadAges() {
  auto txn = manager_.kvEngine_->createReadonlyTransaction();
  const auto now = UtcTime::now();
  auto report = [&](Type type, GcManager::GcLane lane, std::string_view from, std::string_view until) -> CoTask<void> {
    Duration oldest = 0_s;
    for (const auto &[id, queue] : local_) {
      if (id.type != type) continue;
      auto entry = co_await head(*txn, id, from, until);
      if (!entry) {
        // Keep the previous value rather than reporting a misleading empty lane.
        XLOGF_EVERY_MS(WARN,
                       60000,
                       "GC queue head age of {} shard {} lane {} unavailable: {}",
                       typeName(id.type),
                       id.shard,
                       GcManager::instanceOf(lane),
                       entry.error());
        co_return;
      }
      // Every execution-queue append records the time; clamp negative ages from cross-node clock skew.
      if (auto enqueuedAt = *entry ? timeOf(**entry) : std::nullopt) {
        oldest = std::max(oldest, Duration(now - *enqueuedAt));
      }
    }
    gcQueueHeadAgeMs.set(oldest.asMs().count(), {{monitor::TagKey::kInstance, GcManager::instanceOf(lane)}});
  };
  const auto &bounds = fileLaneBounds();
  for (size_t i = 0; i < GcManager::kFileLanes.size(); ++i) {
    co_await report(Type::ExecFile, GcManager::kFileLanes[i].lane, bounds[i], bounds[i + 1]);
  }
  co_await report(Type::ExecDir, GcManager::GcLane::DIRECTORY, {}, {});
}

CoTryTask<IReadOnlyTransaction::GetRangeResult> GcQueues::listRaw(IReadOnlyTransaction &txn,
                                                                  QueueId source,
                                                                  size_t limit,
                                                                  std::string_view after) {
  if (!source.node || !magic_enum::enum_contains(source.type) || source.shard >= shards(source.type) || !limit) {
    co_return makeError(StatusCode::kInvalidArg, "invalid GC queue source or scan limit");
  }
  const auto prefix = taskPrefix(source);
  if (!after.empty() && !after.starts_with(prefix)) {
    co_return makeError(StatusCode::kInvalidArg, "GC cursor does not belong to the selected task range");
  }
  const auto end = kv::TransactionHelper::prefixListEndKey(prefix);
  const auto count = static_cast<int32_t>(std::min<size_t>(limit, std::numeric_limits<int32_t>::max()));
  auto page =
      co_await txn.getRange({after.empty() ? std::string_view(prefix) : after, after.empty()}, {end, false}, count);
  CO_RETURN_ON_ERROR(page);
  if ((page->kvs.empty() && page->hasMore) || page->kvs.size() > size_t(count)) {
    co_return makeError(MetaCode::kInconsistent, "invalid GC queue scan page");
  }
  co_return std::move(*page);
}

CoTryTask<size_t> GcQueues::move(IReadWriteTransaction &txn,
                                 QueueId source,
                                 std::span<const flat::NodeId> targets,
                                 size_t limit,
                                 size_t targetOffset) {
  if (!source.node || !magic_enum::enum_contains(source.type) || source.shard >= shards(source.type) ||
      targets.empty() || !limit) {
    co_return makeError(StatusCode::kInvalidArg, "invalid GC move source, targets or limit");
  }
  std::set<flat::NodeId> nodes{source.node};
  for (auto target : targets) {
    if (!target || !nodes.insert(target).second) {
      co_return makeError(StatusCode::kInvalidArg, "GC move targets must be distinct nodes other than the source");
    }
  }

  const auto prefix = taskPrefix(source);
  auto page = co_await listRaw(txn, source, std::min(limit, kMoveBatchSize));
  CO_RETURN_ON_ERROR(page);
  size_t moved = 0, bytes = 0, targetIndex = targetOffset % targets.size();
  for (const auto &record : page->kvs) {
    if (!record.key.starts_with(prefix)) co_return makeError(MetaCode::kInconsistent, "invalid GC move task prefix");
    const auto size = 2 * record.key.size() + record.value.size() + 128;
    if (size > kMoveBatchBytes - bytes) {
      if (!moved) co_return makeError(StatusCode::kInvalidArg, "GC task exceeds move batch byte limit");
      break;
    }
    auto target = source;
    target.node = targets[targetIndex];
    const auto key = taskPrefix(target) + record.key.substr(prefix.size());
    auto existing = co_await txn.get(key);
    CO_RETURN_ON_ERROR(existing);
    if (*existing) {
      co_return makeError(MetaCode::kExists, fmt::format("GC destination key {} already exists", folly::hexlify(key)));
    }
    CO_RETURN_ON_ERROR(co_await txn.set(key, record.value));
    CO_RETURN_ON_ERROR(co_await txn.clear(record.key));
    bytes += size;
    ++moved;
    if (++targetIndex == targets.size()) targetIndex = 0;
  }
  co_return moved;
}

GcQueues::FileCounts GcQueues::countFiles(const Batches &batches) {
  FileCounts counts;
  for (const auto &[priority, files] : batches) {
    if (!files.empty()) counts.emplace(priority, files.size());
  }
  return counts;
}

void GcQueues::recordEnqueuedFiles(const FileCounts &counts, std::string_view source) {
  for (const auto &[priority, count] : counts) {
    if (count)
      gcFilesEnqueued.addSample(count,
                                {{monitor::TagKey::kInstance, GcManager::instanceOf(GcManager::fileLaneOf(priority))},
                                 {monitor::TagKey::kTag, std::string(source)}});
  }
}

CoTryTask<void> GcQueues::flush(IReadWriteTransaction &txn, Batches &batches) {
  for (auto &[priority, files] : batches) {
    // Only small files share a worker task; larger files run independently across the pool.
    const size_t count = GcManager::fileLaneOf(priority) == GcManager::GcLane::FILE_SMALL
                             ? manager_.config_.gc().gc_file_batch_size()
                             : 1;
    GcFileBatch current;
    current.priority = priority;
    size_t bytes = 0;
    auto emit = [&]() -> CoTryTask<void> {
      if (current.files.empty()) co_return Void{};
      CO_RETURN_ON_ERROR(co_await append(txn, Type::ExecFile, Payload{std::move(current)}));
      current = GcFileBatch{};
      current.priority = priority;
      bytes = 0;
      co_return Void{};
    };
    for (auto &file : files) {
      auto size = serde::serialize(file).size();
      if (!current.files.empty() && (current.files.size() >= count || bytes + size > kMaxBatchBytes)) {
        CO_RETURN_ON_ERROR(co_await emit());
      }
      current.files.push_back(std::move(file));
      bytes += size;
    }
    CO_RETURN_ON_ERROR(co_await emit());
  }
  batches.clear();
  co_return Void{};
}

CoTryTask<void> GcQueues::retry(IReadWriteTransaction &txn, const Payload &payload) {
  co_return co_await append(txn, Type::Retry, payload, UtcTime::now() + manager_.config_.gc().retry_delay());
}

CoTryTask<void> GcQueues::add(IReadWriteTransaction &txn, const Inode &inode, GcInfo info) {
  if (inode.isFile()) {
    GcPendingFile pending;
    pending.inode = inode.id;
    co_return co_await append(txn, Type::EntryFile, pending, UtcTime::now());
  }
  if (!inode.isDirectory()) {
    co_return makeError(MetaCode::kInconsistent, fmt::format("inode {} cannot enter the GC queues", inode.id));
  }
  // A blob directory always keeps its full extra wait: it protects clients still writing through a
  // cached layout.
  if (inode.isBlobDir()) {
    GcBlob blob;
    blob.dir = inode.id;
    co_return co_await append(txn, Type::EntryBlob, blob, UtcTime::now());
  }
  GcDirectory dir;
  const auto now = UtcTime::now();
  dir.directories.push_back(GcDirectoryItem{inode.id, std::move(info), now});
  co_return co_await append(txn, Type::EntryDir, dir, now);
}

void GcQueues::init() {
  for (auto type : magic_enum::enum_values<Type>()) {
    for (size_t shard = 0; shard < shards(type); ++shard) {
      auto queue = std::make_shared<Queue>();
      queue->id = QueueId{manager_.nodeId_, type, shard};
      local_.emplace(queue->id, queue);
    }
  }
  refreshWritable();
}

void GcQueues::refreshWritable() {
  std::vector<flat::NodeId> nodes{manager_.nodeId_};
  if (auto routing = manager_.mgmtd_->getRoutingInfo()) {
    for (const auto &node :
         routing->getNodeBy(flat::selectNodeByType(flat::NodeType::META) && flat::selectActiveNode())) {
      if (node.app.nodeId != manager_.nodeId_) nodes.push_back(node.app.nodeId);
    }
  }
  writable_.withWLock([&](auto &value) { value = std::move(nodes); });
}

void GcQueues::start(CPUExecutorGroup &executor) {
  runner_ = std::make_unique<BackgroundRunner>(executor);
  for (const auto &[id, queue] : local_) startQueue(queue);
  runner_->start(
      "GcQueueNodes",
      [this]() -> CoTask<void> {
        if (manager_.config_.gc().enable()) refreshWritable();
        co_return;
      },
      [] { return 5_s; });
  // Report even while GC is disabled: a stopped GC still has a backlog worth observing.
  runner_->start(
      "GcQueueHeadAge",
      [this]() -> CoTask<void> { co_await reportHeadAges(); },
      [] { return kHeadAgeInterval; });
}

void GcQueues::stopAndJoin() {
  if (runner_) folly::coro::blockingWait(runner_->stopAll());
  runner_.reset();
}

void GcQueues::startQueue(const std::shared_ptr<Queue> &queue) {
  runner_->start(
      fmt::format("GcQueue-{}-{}", typeName(queue->id.type), queue->id.shard),
      [this, queue]() -> CoTask<void> {
        if (!manager_.config_.gc().enable()) {
          queue->idleBackoff = 0_s;
          queue->nextScan = RelativeTime::zero();
          co_return;
        }
        auto result = co_await scan(queue);
        XLOGF_IF(ERR,
                 !result,
                 "GC {} shard {} scan failed: {}",
                 typeName(queue->id.type),
                 queue->id.shard,
                 result.error());
      },
      [this] { return std::max(manager_.config_.gc().scan_interval(), 1_ms); });
}

CoTryTask<bool> GcQueues::reclaim(IReadWriteTransaction &txn,
                                  const Inode &inode,
                                  Batches &batches,
                                  const GcSessionView &sessions) {
  if (!inode.isFile() || inode.nlink || (inode.acl.iflags & FS_IMMUTABLE_FL)) {
    co_return makeError(MetaCode::kInconsistent, fmt::format("invalid GC file {}", inode.id));
  }
  const auto &file = inode.asFile();
  if (file.secondaryLayoutStatus != SecondaryLayoutStatus::INVALID && !file.secondaryLayout) {
    co_return makeError(MetaCode::kInconsistent, fmt::format("GC file {} has no active secondary layout", inode.id));
  }
  auto priority = filePriority(file.length, manager_.config_.gc());
  // Memory mode relies on the entry grace period rather than a transactional session read.
  // Its inexpensive membership test also replaces the optional mtime skipping heuristic.
  if (sessions.check && (sessions.memory || gcNeedsSessionCheck(inode, manager_.config_.gc()))) {
    bool busy;
    if (sessions.memory) {
      XLOGF_IF(FATAL, !sessions.snapshot, "GC memory session view was not admitted");
      busy = sessions.snapshot->writingInodes.contains(inode.id);
    } else {
      auto session = co_await FileSession::checkExists(txn, inode.id);
      CO_RETURN_ON_ERROR(session);
      busy = session->has_value();
    }
    if (busy) {
      gcBusy.addSample(1, {{monitor::TagKey::kInstance, GcManager::instanceOf(GcManager::fileLaneOf(priority))}});
      CO_RETURN_ON_ERROR(co_await retry(txn, GcPendingFile{inode.id}));
      co_return false;
    }
  }
  CO_RETURN_ON_ERROR(co_await inode.remove(txn));
  batches[priority].push_back(GcFile::fromInode(inode));
  co_return true;
}

CoTryTask<size_t> GcQueues::transfer(const Queue &queue) {
  // Entry-file and retry queues hold pending files. Directory entry only waits on time;
  // the chosen executor checks its own scan.
  const bool files = queue.id.type != Type::EntryDir;
  const bool readProtected = files && manager_.config_.read_sessions().enable();
  const auto limit = std::min<size_t>(manager_.config_.gc().scan_batch(), manager_.config_.gc().transfer_batch_size());
  auto listDue = [&](IReadOnlyTransaction &txn, const GcSessionView &sessions) -> CoTryTask<std::vector<Entry>> {
    auto delay = entryDelay(queue.id.type);
    // The switch is hot-updatable, while the published delay gains the floor only at its next
    // refresh, which pauses with GC. Checking earlier would miss readers that have not reported.
    if (readProtected && queue.id.type == Type::EntryFile) {
      delay = std::max(delay, manager_.config_.gc().normal_gc_min_delay());
    }
    auto cutoff = UtcTime::now() - delay;
    if (sessions.usesMemory() && files) {
      // Retry keys contain due times, not deletion times. A scan newer than the due time
      // already follows the original admission; do not apply the grace period again.
      const auto grace = queue.id.type == Type::Retry ? 0_s : manager_.config_.gc().session_check_grace();
      cutoff = std::min(cutoff, sessions.snapshot->startedAt - grace);
    }
    co_return co_await list(txn, queue.id, "", timeOrder(cutoff + 1_us), limit);
  };

  // Avoid opening an empty write transaction while the file-session scan is unavailable.
  const auto initial = manager_.sessionView();
  if (files && !initial.ready()) co_return 0;
  std::optional<ReadHolds> holds;
  if (readProtected) {
    // Query outside any FDB transaction. The deletion transaction below lists the queue
    // again and uses these answers only for pending inodes that were queried.
    std::vector<InodeId> inodes;
    size_t candidates = 0;
    {
      auto txn = manager_.kvEngine_->createReadonlyTransaction();
      auto entries = co_await listDue(*txn, initial);
      CO_RETURN_ON_ERROR(entries);
      if (entries->empty()) co_return 0;
      candidates = entries->size();
      for (const auto &entry : *entries) {
        if (entry.kind() == Kind::PendingFile) inodes.push_back(entry.as<GcPendingFile>().inode);
      }
    }
    if (!inodes.empty()) {
      // The query must finish quickly enough that a reader whose reports move to a new directory
      // instance keeps a live record on the queried one; the TTL covers this bound and the gap.
      const auto started = SteadyClock::now();
      auto result = manager_.readSessionCheck_
                        ? co_await manager_.readSessionCheck_(inodes)
                        : Result<ReadSessionManager::CheckResult>(
                              makeError(StatusCode::kNotSupported, "GC read-session checker is not installed"));
      if (result && result->states.size() != inodes.size()) {
        result = makeError(
            MetaCode::kInconsistent,
            fmt::format("GC read-session reply has {} entries for {} inodes", result->states.size(), inodes.size()));
      }
      if (result) {
        holds = ReadHolds{{}, UtcTime::now(), started + 10_s};
        for (size_t i = 0; i < inodes.size(); ++i) {
          // Unanswered inodes stay pending, exactly like a failed query.
          if (result->states[i]) holds->states[inodes[i]] = *result->states[i];
        }
      } else {
        XLOGF_EVERY_MS(WARN,
                       60000,
                       "GC read-session query failed: queue={}, inodes={}, error={}",
                       typeName(queue.id.type),
                       inodes.size(),
                       result.error());
        // Recovery can last minutes. Leave protected batches in place without opening a
        // write transaction; the scanner backs off until the check is ready again.
        if (inodes.size() == candidates) co_return 0;
      }
    }
  }

  struct TransferResult {
    size_t transferred = 0;
    FileCounts files;
  };
  bool firstAttempt = true;
  auto result = co_await manager_.runReadWrite([&](IReadWriteTransaction &txn) -> CoTryTask<TransferResult> {
    // Answers are not reused across transaction retries, and expire 10s after the query started.
    const bool useHolds = std::exchange(firstAttempt, false) && holds && SteadyClock::now() < holds->validUntil;
    const auto sessions = manager_.sessionView();
    if (files && !sessions.ready()) co_return TransferResult{};
    auto entries = co_await listDue(txn, sessions);
    CO_RETURN_ON_ERROR(entries);
    Batches batches;
    size_t transferred = 0, bytes = 0;
    bool usedAnswer = false;
    for (const auto &entry : *entries) {
      std::optional<ReadSessionState> readHold;
      if (readProtected && entry.kind() == Kind::PendingFile) {
        if (useHolds) {
          auto found = holds->states.find(entry.as<GcPendingFile>().inode);
          if (found != holds->states.end()) readHold = found->second;
        }
        // Without a current answer, keep the durable key unchanged while other tasks progress.
        if (!readHold) continue;
      }
      // Budget the source/destination keys, payload and mutation overhead. Pending files also
      // charge their expanded descriptor below; a single large record can always make progress.
      auto size = 2 * entry.taskKey.size() + 128 +
                  std::visit([](const auto &payload) { return serde::serialize(payload).size(); }, entry.payload);
      if (transferred && bytes + size > GcConfig::kMaxTransferBatchBytes) break;
      bytes += size;
      CO_RETURN_ON_ERROR(co_await txn.addReadConflict(entry.taskKey));
      if (readHold) {
        if (*readHold == ReadSessionState::kHeld) {
          gcBusy.addSample(1, {{monitor::TagKey::kTag, "read"}});
          // A reader renews its reports for as long as it keeps the file open, so the hold
          // has no predictable end. Recheck after the ordinary retry delay rather than at
          // report expiry, which would query long-lived readers every TTL.
          auto due = std::max(UtcTime::now() + 1_s, holds->checkedAt + manager_.config_.gc().retry_delay());
          CO_RETURN_ON_ERROR(co_await append(txn, Type::Retry, entry.payload, due));
          CO_RETURN_ON_ERROR(co_await erase(txn, entry));
          ++transferred;
          continue;
        }
        // Each owner answered from a full collection window. Pending files have no links, so
        // no reader can start before commit; the answer only has to stay fresh until then.
        usedAnswer = true;
      }
      auto result = co_await transferOne(txn, entry, batches, sessions, bytes, transferred == 0);
      if (result && !*result) break;
      if (!result) {
        auto error = result.error();
        if (kv::TransactionHelper::isTransactionError(error)) co_return makeError(std::move(error));
        // A missing/non-file inode, a surviving link or an immutable flag can violate the GC
        // invariants after corruption or manual changes. Keep the task in retry for inspection;
        // an unknown commit alone cannot create these states. Validation precedes all mutations.
        XLOGF(ERR, "GC cannot transfer task {}: {}", folly::hexlify(entry.taskKey), error);
        CO_RETURN_ON_ERROR(co_await retry(txn, entry.payload));
      }
      CO_RETURN_ON_ERROR(co_await erase(txn, entry));
      ++transferred;
    }
    auto admitted = countFiles(batches);
    CO_RETURN_ON_ERROR(co_await flush(txn, batches));
    if (usedAnswer && SteadyClock::now() >= holds->validUntil) {
      co_return makeError(TransactionCode::kTooOld, "GC read-report check expired before commit");
    }
    co_return TransferResult{transferred, std::move(admitted)};
  });
  CO_RETURN_ON_ERROR(result);
  recordEnqueuedFiles(result->files, typeName(queue.id.type));
  co_return result->transferred;
}

CoTryTask<bool> GcQueues::transferOne(IReadWriteTransaction &txn,
                                      const Entry &entry,
                                      Batches &batches,
                                      const GcSessionView &sessions,
                                      size_t &bytes,
                                      bool first) {
  switch (entry.kind()) {
    case Kind::PendingFile: {
      auto id = entry.as<GcPendingFile>().inode;
      auto inode = co_await Inode::load(txn, id);
      CO_RETURN_ON_ERROR(inode);
      if (!*inode) co_return makeError(MetaCode::kInconsistent, fmt::format("missing pending GC inode {}", id));
      if ((**inode).isFile()) {
        auto size = serde::serialize(GcFile::fromInode(**inode)).size();
        if (!first && bytes + size > GcConfig::kMaxTransferBatchBytes) co_return false;
        bytes += size;
      }
      CO_RETURN_ON_ERROR(co_await reclaim(txn, **inode, batches, sessions));
      co_return true;
    }
    case Kind::FileBatch:
      // Chunk removal failed earlier; the inodes are gone, so the batch goes straight back.
      CO_RETURN_ON_ERROR(co_await append(txn, Type::ExecFile, entry.payload));
      co_return true;
    case Kind::Directory:
      CO_RETURN_ON_ERROR(co_await append(txn, Type::ExecDir, entry.payload));
      co_return true;
    case Kind::Blob:
      CO_RETURN_ON_ERROR(co_await append(txn, Type::EntryBlob, entry.payload, UtcTime::now()));
      co_return true;
  }
  co_return makeError(MetaCode::kInconsistent, "invalid GC task kind");
}

CoTryTask<void> GcQueues::scan(const std::shared_ptr<Queue> &queue) {
  auto currentDelay = entryDelay(queue->id.type);
  if (currentDelay < queue->lastDelay) {
    // A new space-pressure tier can make work due immediately, despite an earlier empty scan.
    queue->idleBackoff = 0_s;
    queue->nextScan = RelativeTime::zero();
  }
  queue->lastDelay = currentDelay;
  if (RelativeTime::now() < queue->nextScan) co_return Void{};

  const auto &spec = GcQueues::spec(queue->id.type);
  if (spec.executes) {
    size_t limit = manager_.config_.gc().scan_batch();
    auto workers = queue->id.type == Type::ExecDir ? manager_.config_.gc().gc_directory_concurrent()
                                                   : manager_.config_.gc().gc_file_concurrent();
    // Refill in batches, while keeping enough queued work for the pool. With a small window or
    // increased worker count, refill sooner rather than leaving workers idle behind a slow task.
    auto lowWater = std::max(limit / 2, std::min<size_t>(limit - 1, workers));
    if (queue->inflight.lock()->size() > lowWater) co_return Void{};
  }

  auto result = spec.executes ? co_await dispatch(queue) : co_await transfer(*queue);
  if (result && *result) {
    queue->idleBackoff = 0_s;
    queue->nextScan = RelativeTime::zero();
  } else {
    // Remote nodes can enqueue here, so empty queues still need bounded polling. Apply the same
    // policy to entry/retry queues and errors; neither should repeatedly read an unchanged head.
    auto base = std::max(manager_.config_.gc().scan_interval(), 1_ms);
    auto cap = std::max(base, 5_s);
    queue->idleBackoff = std::clamp(queue->idleBackoff * 2, base, cap);
    queue->nextScan = RelativeTime::now() + queue->idleBackoff;
  }
  CO_RETURN_ON_ERROR(result);
  co_return Void{};
}

CoTryTask<std::vector<GcQueues::Entry>> GcQueues::listFileWindow(IReadOnlyTransaction &txn,
                                                                 Queue &queue,
                                                                 const std::set<std::string> &exclude,
                                                                 size_t limit) {
  std::vector<Entry> entries;
  if (exclude.size() >= limit) co_return entries;
  const size_t slots = limit - exclude.size();
  const auto &bounds = fileLaneBounds();
  struct Lane {
    std::string begin, end;
    bool inclusive = true;
    size_t inflight = 0;
    size_t unreadInflight = 0;
    bool exhausted = false;
    std::deque<Entry> ready;
  };
  std::array<Lane, GcManager::kFileLanes.size()> lanes;
  const auto prefix = taskPrefix(queue.id);
  auto begin = exclude.begin();
  for (size_t i = 0; i < lanes.size(); ++i) {
    const auto &until = bounds[i + 1];
    lanes[i].begin = prefix + bounds[i];
    lanes[i].end = until.empty() ? kv::TransactionHelper::prefixListEndKey(prefix) : prefix + until;
    auto end = until.empty() ? exclude.end() : exclude.lower_bound(until);
    lanes[i].inflight = lanes[i].unreadInflight = std::distance(begin, end);
    begin = end;
  }
  auto take = [&](size_t i, size_t count) -> CoTryTask<void> {
    auto &lane = lanes[i];
    count = std::min(count, slots - entries.size());
    if (!lane.exhausted && lane.ready.size() < count) {
      // Read past keys already sent to workers. A concurrent completion can make one absent
      // in this snapshot, so keep any extra candidate for borrowing without rereading it.
      const auto requested = count - lane.ready.size() + lane.unreadInflight;
      auto page = co_await listRange(txn, {lane.begin, lane.inclusive}, lane.end, requested);
      CO_RETURN_ON_ERROR(page);
      lane.exhausted = page->size() < requested;
      if (!page->empty()) {
        lane.begin = page->back().taskKey;
        lane.inclusive = false;
      }
      for (auto &entry : *page) {
        if (exclude.contains(entry.sortKey)) {
          --lane.unreadInflight;
        } else {
          lane.ready.push_back(std::move(entry));
        }
      }
    }
    for (size_t n = 0; n < count && !lane.ready.empty(); ++n) {
      entries.push_back(std::move(lane.ready.front()));
      lane.ready.pop_front();
    }
    co_return Void{};
  };

  auto next = queue.nextFileLane;
  if (limit < lanes.size()) {
    // Too few slots for simultaneous reservations. Alternate priority and round-robin claims
    // across refills, so a single slot still serves all lanes and favors larger files.
    auto reserved = queue.nextFileSlotReserved;
    while (entries.size() < slots) {
      const auto before = entries.size();
      const auto first = reserved ? next : 0;
      for (size_t n = 0; n < lanes.size(); ++n) {
        const auto i = (first + n) % lanes.size();
        CO_RETURN_ON_ERROR(co_await take(i, 1));
        if (entries.size() == before) continue;
        if (reserved) next = (i + 1) % lanes.size();
        reserved = !reserved;
        break;
      }
      if (entries.size() == before) break;
    }
    queue.nextFileLane = next;
    queue.nextFileSlotReserved = reserved;
    co_return entries;
  }

  // Reserve one eighth of the shard window per lane. Rotate first claim across scans when
  // the free slots cannot cover all deficits.
  const auto reserve = std::max<size_t>(1, limit / (2 * lanes.size()));
  for (size_t n = 0; n < lanes.size() && entries.size() < slots; ++n) {
    const auto i = (queue.nextFileLane + n) % lanes.size();
    if (lanes[i].inflight >= reserve) continue;
    auto before = entries.size();
    CO_RETURN_ON_ERROR(co_await take(i, reserve - lanes[i].inflight));
    if (entries.size() > before) next = (i + 1) % lanes.size();
  }
  // Give surplus and unused reservations to the largest available files first.
  for (size_t i = 0; i < lanes.size() && entries.size() < slots; ++i) {
    CO_RETURN_ON_ERROR(co_await take(i, slots - entries.size()));
  }
  queue.nextFileLane = next;
  co_return entries;
}

CoTryTask<size_t> GcQueues::dispatch(const std::shared_ptr<Queue> &queue) {
  // Copy before opening the read transaction. A worker can now retire its key immediately,
  // while this scan still excludes it if its older snapshot contains the removed record.
  auto exclude = queue->inflight.copy();
  size_t limit = manager_.config_.gc().scan_batch();
  auto txn = manager_.kvEngine_->createReadonlyTransaction();
  // A timed queue that runs its own tasks (blob tombstones) only dispatches the due ones.
  auto until = timed(queue->id.type) ? timeOrder(UtcTime::now() - entryDelay(queue->id.type) + 1_us) : std::string();
  auto entries = queue->id.type == Type::ExecFile ? co_await listFileWindow(*txn, *queue, exclude, limit)
                                                  : co_await list(*txn, queue->id, "", until, limit);
  CO_RETURN_ON_ERROR(entries);
  GcSessionView sessions;
  if (queue->id.type == Type::ExecDir) {
    // Validate after listing: tasks admitted while the read was in flight must also
    // be covered. Hold this complete scan across worker-queue and transaction waits.
    sessions = manager_.sessionView();
    if (sessions.memory && !sessions.snapshot) co_return 0;
  }
  size_t dispatched = 0;
  for (auto &entry : *entries) {
    if (manager_.stop_ || !manager_.config_.gc().enable()) break;
    if (exclude.contains(entry.sortKey)) continue;
    bool inserted =
        queue->inflight.withLock([&](auto &set) { return set.size() < limit && set.insert(entry.sortKey).second; });
    if (!inserted) continue;
    ++dispatched;
    GcManager::GcJob job;
    job.name = fmt::format("{}/{}", typeName(queue->id.type), folly::hexlify(entry.sortKey));
    auto priority = GcWorkerPriority::kBlob;
    if (entry.kind() == Kind::FileBatch) {
      // Queue key ranges select the worker scheduling lane.
      job.lane = GcManager::fileLaneOf(entry.as<GcFileBatch>().priority);
      priority = GcManager::workerPriorityOf(entry.as<GcFileBatch>().priority);
    } else {
      job.lane = entry.kind() == Kind::Blob ? GcManager::GcLane::BLOB_DIRECTORY : GcManager::GcLane::DIRECTORY;
    }
    job.job = [this, queue, entry = std::move(entry), sessions]() mutable -> CoTryTask<void> {
      if (queue->id.type == Type::ExecDir) manager_.directoryPermits_.startTask();
      co_return co_await execute(queue, std::move(entry), std::move(sessions));
    };
    if (queue->id.type == Type::ExecDir) {
      manager_.directoryPermits_.queueTask();
      manager_.gcDirWorkers_->enqueue(std::move(job), 0);
    } else {
      manager_.gcWorkers_->enqueue(std::move(job), priority);
    }
  }
  co_return dispatched;
}

CoTryTask<void> GcQueues::execute(const std::shared_ptr<Queue> &queue, Entry entry, GcSessionView sessions) {
  SCOPE_EXIT { queue->inflight.lock()->erase(entry.sortKey); };
  if (manager_.stop_) co_return Void{};
  auto type = queue->id.type;
  if (!manager_.config_.gc().enable()) {
    // Tasks already disabled when picked up are handed off without starting reclamation.
    co_return co_await finish(entry, [&](IReadWriteTransaction &txn) -> CoTryTask<void> {
      if (type == Type::ExecDir || type == Type::ExecFile) {
        co_return co_await append(txn, type, entry.payload, std::nullopt, entry.queueId);
      }
      co_return co_await retry(txn, entry.payload);
    });
  }
  // File batches persist their failed subset and retire the source themselves, including on
  // failure. Return their result for metrics without issuing a second handoff transaction.
  if (type == Type::ExecFile) co_return co_await files(entry);
  std::optional<GcDirectoryItem> current;
  auto result = type == Type::ExecDir ? co_await directory(entry, std::move(sessions), &current) : co_await blob(entry);
  if (result) co_return Void{};
  XLOGF(ERR, "GC {} task {} failed: {}", typeName(type), folly::hexlify(entry.sortKey), result.error());
  // Shutting down: leave the task where it is. A restart resumes it immediately, while moving it to
  // the retry queue would delay every interrupted task by retry_delay.
  if (manager_.stop_) co_return result;
  if (type == Type::ExecDir) {
    CO_RETURN_ON_ERROR(co_await requeueDirectory(entry, Type::Retry, current ? &*current : nullptr));
  } else {
    CO_RETURN_ON_ERROR(co_await finish(entry, [&](IReadWriteTransaction &txn) { return retry(txn, entry.payload); }));
  }
  co_return result;
}

CoTryTask<void> GcQueues::finish(const Entry &entry,
                                 folly::Function<CoTryTask<void>(IReadWriteTransaction &)> handoff) {
  auto backoff = 10_ms;
  while (!manager_.stop_) {
    auto result = co_await manager_.runReadWrite([&](IReadWriteTransaction &txn) -> CoTryTask<void> {
      auto present = co_await exists(txn, entry);
      CO_RETURN_ON_ERROR(present);
      // An ambiguous commit is safe to replay: the handoff and deletion of this unique key share
      // one transaction, so an absent source means that no further work is needed.
      if (!*present) co_return Void{};
      CO_RETURN_ON_ERROR(co_await handoff(txn));
      co_return co_await erase(txn, entry);
    });
    if (result || manager_.stop_) co_return Void{};
    XLOGF(ERR, "GC could not finish task {}: {}", folly::hexlify(entry.sortKey), result.error());
    // Keep ownership while FDB is unavailable. Retry only the durable handoff, retaining any
    // storage results already collected. Shutdown is checked when the current wait returns.
    co_await folly::coro::sleep(backoff.asUs());
    backoff = std::min(Duration(backoff * 2), 1_s);
  }
  co_return Void{};
}

CoTryTask<void> GcQueues::files(const Entry &entry) {
  const auto &batch = entry.as<GcFileBatch>();
  if (batch.files.empty() || batch.files.size() > GcConfig::kMaxFileBatchSize) {
    XLOGF(DFATAL,
          "GC file batch {} has invalid file count {}; preserve it for metadata repair",
          folly::hexlify(entry.taskKey),
          batch.files.size());
    CO_RETURN_ON_ERROR(co_await finish(entry, [&](IReadWriteTransaction &txn) { return retry(txn, entry.payload); }));
    co_return makeError(MetaCode::kInconsistent, "invalid GC batch");
  }
  // The inodes are gone already: nothing is read, the batch is the complete description.
  auto remove = [&](const GcFile &file) -> CoTryTask<size_t> {
    if (manager_.stop_ || !manager_.config_.gc().enable()) {
      co_return makeError(StatusCode::kInterrupted, "GC stopped before starting this file");
    }
    co_return co_await manager_.fileHelper_->remove(*manager_.pickStorageClient(),
                                                    file,
                                                    manager_.config_.gc().retry_remove_chunks(),
                                                    manager_.config_.gc().remove_chunks_batch_size());
  };
  std::vector<CoTryTask<size_t>> tasks;
  for (const auto &file : batch.files) tasks.push_back(remove(file));
  const auto lane = GcManager::fileLaneOf(batch.priority);
  // Only small-file batches use the concurrent removal window.
  auto window =
      lane == GcManager::GcLane::FILE_SMALL ? std::max<size_t>(1, manager_.config_.gc().gc_batch_job_size()) : 1;
  auto results = co_await folly::coro::collectAllWindowed(std::move(tasks), window);
  // Shutting down: leave the batch in its queue. A restart re-runs it and chunk removal is
  // idempotent, whereas deferring it here would delay the retry by retry_delay.
  if (manager_.stop_) co_return Void{};
  GcFileBatch failed;
  failed.priority = batch.priority;
  for (size_t i = 0; i < results.size(); ++i) {
    if (results[i]) continue;
    XLOGF(ERR, "GC file {} failed: {}", batch.files[i].id, results[i].error());
    failed.files.push_back(batch.files[i]);
  }
  CO_RETURN_ON_ERROR(co_await finish(entry, [&](IReadWriteTransaction &txn) -> CoTryTask<void> {
    if (!failed.files.empty()) CO_RETURN_ON_ERROR(co_await retry(txn, Payload{failed}));
    co_return Void{};
  }));
  if (manager_.stop_) co_return Void{};
  const auto completed = batch.files.size() - failed.files.size();
  if (completed) gcFilesCompleted.addSample(completed, {{monitor::TagKey::kInstance, GcManager::instanceOf(lane)}});
  for (size_t i = 0; i < results.size(); ++i) {
    if (results[i]) manager_.logFileGc(batch.files[i], *results[i], lane);
  }
  for (const auto &result : results) {
    CO_RETURN_ON_ERROR(result);
  }
  co_return Void{};
}

CoTryTask<void> GcQueues::blob(const Entry &entry) {
  const auto &task = entry.as<GcBlob>();
  if (task.dir == InodeId()) co_return makeError(MetaCode::kInconsistent, "invalid Blob task");
  // Persist an attempt marker. Recovery of an interrupted sweep restarts the full wait;
  // it must not immediately interpret a partially emptied directory as a clean sweep.
  // An ambiguously committed marker can also take this path on transaction retry. Waiting
  // another full window is the same conservative recovery choice, even if no sweep started.
  auto inode = co_await manager_.runReadWrite([&](IReadWriteTransaction &txn) -> CoTryTask<std::optional<Inode>> {
    // The marker is read from the record itself, never from the scan snapshot.
    auto value = co_await txn.get(entry.taskKey);
    CO_RETURN_ON_ERROR(value);
    if (!*value) co_return std::nullopt;
    GcBlob persisted;
    if (auto result = serde::deserialize(persisted, **value); !result) co_return makeError(std::move(result.error()));
    if (persisted.sweepStarted) {
      persisted.sweepStarted = false;
      CO_RETURN_ON_ERROR(co_await append(txn, Type::EntryBlob, persisted, UtcTime::now()));
      CO_RETURN_ON_ERROR(co_await erase(txn, entry));
      co_return std::nullopt;
    }
    auto inode = co_await Inode::load(txn, task.dir);
    CO_RETURN_ON_ERROR(inode);
    if (!*inode) {
      // Blob objects are not FDB dentries. A missing inode loses their layout and cannot prove
      // an empty sweep; normal completion removes this task and its inode atomically.
      co_return makeError(MetaCode::kInconsistent, fmt::format("missing Blob tombstone {}", task.dir));
    }
    if (!(**inode).isBlobDir() || (**inode).nlink || ((**inode).acl.iflags & FS_IMMUTABLE_FL)) {
      co_return makeError(MetaCode::kInconsistent, "invalid Blob tombstone");
    }
    persisted.sweepStarted = true;
    CO_RETURN_ON_ERROR(co_await txn.set(entry.taskKey, serde::serialize(persisted)));
    co_return std::move(*inode);
  });
  CO_RETURN_ON_ERROR(inode);
  if (!*inode) co_return Void{};
  if (manager_.stop_ || !manager_.config_.gc().enable()) co_return Void{};
  auto removed = co_await manager_.scavengeBlobDirChunks(**inode);
  CO_RETURN_ON_ERROR(removed);
  co_return co_await finish(entry, [&](IReadWriteTransaction &txn) -> CoTryTask<void> {
    if (*removed) {
      // Objects were still present: wait the full window again, without the attempt marker.
      auto again = task;
      again.sweepStarted = false;
      CO_RETURN_ON_ERROR(co_await append(txn, Type::EntryBlob, again, UtcTime::now()));
    } else {
      CO_RETURN_ON_ERROR(co_await Inode(task.dir).remove(txn));
    }
    co_return Void{};
  });
}

}  // namespace hf3fs::meta::server
