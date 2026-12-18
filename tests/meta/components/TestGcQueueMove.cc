#include <array>
#include <folly/experimental/coro/BlockingWait.h>
#include <gtest/gtest.h>
#include <map>
#include <set>

#include "common/kv/WithTransaction.h"
#include "common/kv/mem/MemKVEngine.h"
#include "common/utils/MagicEnum.hpp"
#include "fdb/FDBRetryStrategy.h"
#include "meta/components/GcLegacyQueues.h"
#include "meta/components/GcQueues.h"
#include "meta/components/InodeIdAllocator.h"
#include "meta/components/MetaCache.h"
#include "tests/GtestHelpers.h"
#include "tests/meta/UntrackedTestTransaction.h"
#include "tests/meta_cache_directory/common/MemoryDirectory.h"

namespace hf3fs::meta::server {
namespace {

using RawEntry = std::pair<std::string, std::string>;
using RawEntries = std::map<std::string, std::string>;
using Type = GcQueueType;
const flat::NodeId kSource(101), kTarget(201), kOtherTarget(202);
const std::array kTargets{kTarget, kOtherTarget};
const std::array kOneTarget{kTarget};

void putBigEndian(std::string &out, uint64_t value, size_t bytes) {
  for (size_t i = bytes; i > 0; --i) out.push_back(static_cast<char>(value >> ((i - 1) * 8)));
}

RawEntry task(Type type, size_t shard, uint32_t sequence, GcTaskKind kind = GcTaskKind::PendingFile) {
  auto key = GcQueues::queuePrefix({kSource, type, shard}) + '\x01';
  if (type != Type::ExecDir && type != Type::ExecFile) putBigEndian(key, 1700000000000000 + sequence, 8);
  if (type == Type::Retry) key.push_back(static_cast<char>(kind));
  if (type == Type::ExecFile) key.push_back(static_cast<char>(GcFilePriority::kLarge));
  putBigEndian(key, 123456789, 8);
  putBigEndian(key, 17, 2);
  putBigEndian(key, sequence, 4);
  // Deliberately not a serialized task. Relocation must neither decode nor rewrite values.
  return {key, std::string("\0opaque\xff\0", 9) + std::to_string(sequence)};
}

std::string movedKey(std::string key, flat::NodeId target) {
  for (size_t i = 0; i < 4; ++i) key[4 + i] = static_cast<char>(target.toUnderType() >> ((3 - i) * 8));
  return key;
}

std::string nodePrefix(flat::NodeId node) { return GcQueues::queuePrefix({node, Type::EntryFile, 0}).substr(0, 8); }

CoTryTask<RawEntries> read(kv::IKVEngine &engine, std::string_view prefix = {}) {
  auto txn = engine.createReadonlyTransaction();
  const auto end = prefix.empty() ? std::string("\xff") : kv::TransactionHelper::prefixListEndKey(prefix);
  std::string cursor(prefix);
  bool inclusive = true;
  RawEntries result;
  while (true) {
    auto page = co_await txn->snapshotGetRange({cursor, inclusive}, {end, false}, 10000);
    CO_RETURN_ON_ERROR(page);
    for (const auto &record : page->kvs) result.emplace(record.key, record.value);
    if (!page->hasMore) co_return result;
    if (page->kvs.empty()) co_return makeError(StatusCode::kInvalidArg, "empty fixture page");
    cursor = page->kvs.back().key;
    inclusive = false;
  }
}

CoTryTask<void> seed(kv::IKVEngine &engine, const std::vector<RawEntry> &entries) {
  auto txn = engine.createReadWriteTransaction();
  for (const auto &[key, value] : entries) CO_RETURN_ON_ERROR(co_await txn->set(key, value));
  co_return co_await txn->commit();
}

CoTryTask<DirEntry> makeQueue(kv::MemKVEngine &engine, InodeId id, std::string name, bool emptyInodeName = false) {
  tests::UntrackedTestTransaction<kv::MemTransaction> txn(engine.getKV());
  auto root = co_await Inode::load(txn, InodeId::gcRoot());
  CO_RETURN_ON_ERROR(root);
  if (!*root) {
    CO_RETURN_ON_ERROR(
        co_await Inode::newDirectory(InodeId::gcRoot(), InodeId::gcRoot(), "", Acl::gcRoot(), {}, UtcTime::now())
            .store(txn));
  }
  auto inode =
      Inode::newDirectory(id, InodeId::gcRoot(), emptyInodeName ? "" : name, Acl::gcRoot(), {}, UtcTime::now());
  auto entry = DirEntry::newDirectory(InodeId::gcRoot(), name, id, inode.acl);
  CO_RETURN_ON_ERROR(co_await inode.store(txn));
  CO_RETURN_ON_ERROR(co_await entry.store(txn));
  CO_RETURN_ON_ERROR(co_await txn.commit());
  co_return entry;
}

std::vector<RawEntry> legacyTasks(InodeId directory, size_t count) {
  std::vector<RawEntry> tasks;
  for (size_t i = 0; i < count; ++i) {
    tasks.emplace_back(DirEntry::packKey(directory, fmt::format("opaque-task-{:05}", i)),
                       std::string("\xff\0raw", 5) + std::to_string(i));
  }
  return tasks;
}

kv::FDBRetryStrategy retryStrategy() { return kv::FDBRetryStrategy({1_s, 10, false}); }

// Inject faults at the durable commit boundary, independently of the move implementation.
class MoveFaultEngine : public tests::UntrackedTestMemKVEngine {
 public:
  enum class Fault { None, Conflict, UnknownBeforeCommit, UnknownAfterCommit, UnknownAfterConsumed };
  Fault fault = Fault::None;
  std::string source;
  std::string replacement = "concurrent replacement";
  bool fired = false;
  size_t moveCommits = 0, conflicts = 0;
  int32_t pageLimit = 10000;
  std::vector<std::pair<size_t, size_t>> committedBatches;
  std::unique_ptr<kv::IReadWriteTransaction> createReadWriteTransaction() override {
    return std::make_unique<tests::UntrackedTestTransaction<Transaction>>(*this);
  }

 private:
  class Transaction : public kv::MemTransaction {
   public:
    explicit Transaction(MoveFaultEngine &engine)
        : MemTransaction(engine.getKV()),
          engine_(engine) {}
    CoTryTask<GetRangeResult> snapshotGetRange(const KeySelector &begin,
                                               const KeySelector &end,
                                               int32_t limit) override {
      co_return co_await MemTransaction::snapshotGetRange(begin, end, std::min(limit, engine_.pageLimit));
    }
    CoTryTask<GetRangeResult> getRange(const KeySelector &begin, const KeySelector &end, int32_t limit) override {
      co_return co_await MemTransaction::getRange(begin, end, std::min(limit, engine_.pageLimit));
    }
    CoTryTask<void> set(std::string_view key, std::string_view value) override {
      destinations_.emplace_back(key);
      bytes_ += key.size() + value.size();
      co_return co_await MemTransaction::set(key, value);
    }
    CoTryTask<void> clear(std::string_view key) override {
      selected_ |= key == engine_.source;
      if (selected_ && !engine_.fired && engine_.fault == Fault::Conflict) {
        engine_.fired = true;
        tests::UntrackedTestTransaction<kv::MemTransaction> concurrent(engine_.getKV());
        CO_RETURN_ON_ERROR(co_await concurrent.set(engine_.source, engine_.replacement));
        CO_RETURN_ON_ERROR(co_await concurrent.commit());
      }
      ++removed_;
      bytes_ += key.size();
      co_return co_await MemTransaction::clear(key);
    }
    CoTryTask<void> commit() override {
      if (selected_) ++engine_.moveCommits;
      const bool inject =
          selected_ && !engine_.fired && engine_.fault != Fault::None && engine_.fault != Fault::Conflict;
      if (inject) engine_.fired = true;
      if (inject && engine_.fault == Fault::UnknownBeforeCommit) co_return makeError(TransactionCode::kMaybeCommitted);
      auto committed = co_await MemTransaction::commit();
      if (committed.hasError() && committed.error().code() == TransactionCode::kConflict) ++engine_.conflicts;
      CO_RETURN_ON_ERROR(committed);
      if (removed_) engine_.committedBatches.emplace_back(removed_, bytes_);
      if (inject && engine_.fault == Fault::UnknownAfterConsumed) {
        tests::UntrackedTestTransaction<kv::MemTransaction> consumer(engine_.getKV());
        for (const auto &key : destinations_) CO_RETURN_ON_ERROR(co_await consumer.clear(key));
        CO_RETURN_ON_ERROR(co_await consumer.commit());
      }
      if (inject) co_return makeError(TransactionCode::kMaybeCommitted);
      co_return Void{};
    }
    void reset() override {
      MemTransaction::reset();
      selected_ = false;
      removed_ = bytes_ = 0;
      destinations_.clear();
    }

   private:
    MoveFaultEngine &engine_;
    bool selected_ = false;
    size_t removed_ = 0, bytes_ = 0;
    std::vector<std::string> destinations_;
  };
};

class MoveMetadataPolicy final : public meta_cache_directory::client::KeyPolicy {
 public:
  void dependencies(std::string_view key, std::vector<meta_cache_directory::Dependency> &out) const override {
    MetaKeyPolicy::dependenciesOf(key, out);
  }
  void committed(std::span<const String> keys) const override { written.insert(keys.begin(), keys.end()); }
  mutable std::set<std::string> written;
};

TEST(TestGcQueueMove, V2PreservesEveryQueueAndOpaqueValue) {
  folly::coro::blockingWait([]() -> CoTask<void> {
    kv::MemKVEngine engine;
    std::vector<RawEntry> tasks;
    uint32_t sequence = 0;
    for (auto type : magic_enum::enum_values<Type>()) {
      for (size_t shard = 0; shard < GcQueues::shards(type); ++shard) {
        if (type == Type::Retry) {
          for (auto kind : magic_enum::enum_values<GcTaskKind>()) tasks.push_back(task(type, shard, sequence++, kind));
        } else {
          tasks.push_back(task(type, shard, sequence++));
        }
      }
    }
    CO_ASSERT_OK(co_await seed(engine, tasks));
    const auto padding = GcQueues::paddingKey({kSource, Type::ExecFile, 0}, 0);
    CO_ASSERT_OK(co_await seed(engine, {{padding, "padding"}}));
    size_t total = 0;
    for (auto type : magic_enum::enum_values<Type>()) {
      for (size_t shard = 0; shard < GcQueues::shards(type); ++shard) {
        auto txn = engine.createReadWriteTransaction();
        auto moved = co_await GcQueues::move(*txn, {kSource, type, shard}, kOneTarget, 128);
        CO_ASSERT_OK(moved);
        total += *moved;
        CO_ASSERT_OK(co_await txn->commit());
      }
    }
    EXPECT_EQ(total, tasks.size());
    auto source = co_await read(engine, nodePrefix(kSource));
    auto target = co_await read(engine, nodePrefix(kTarget));
    auto legacy = co_await read(engine, "DENT");
    CO_ASSERT_OK(source);
    CO_ASSERT_OK(target);
    CO_ASSERT_OK(legacy);
    EXPECT_EQ(*source, (RawEntries{{padding, "padding"}}));
    RawEntries expected;
    for (const auto &[key, value] : tasks) expected.emplace(movedKey(key, kTarget), value);
    EXPECT_EQ(*target, expected);
    EXPECT_TRUE(legacy->empty());
  }());
}

TEST(TestGcQueueMove, V2LimitAndRoundRobinOffsetAcrossTransactions) {
  folly::coro::blockingWait([]() -> CoTask<void> {
    kv::MemKVEngine engine;
    std::vector<RawEntry> tasks;
    for (size_t i = 0; i < 260; ++i) tasks.push_back(task(Type::ExecFile, 2, i));
    const auto untouched = task(Type::EntryFile, 2, 999);
    CO_ASSERT_OK(co_await seed(engine, tasks));
    CO_ASSERT_OK(co_await seed(engine, {untouched}));
    constexpr size_t limit = 131;
    size_t total = 0;
    while (total < limit) {
      auto txn = engine.createReadWriteTransaction();
      auto moved = co_await GcQueues::move(*txn, {kSource, Type::ExecFile, 2}, kTargets, limit - total, total);
      CO_ASSERT_OK(moved);
      CO_ASSERT_GT(*moved, 0);
      EXPECT_LE(*moved, GcQueues::kMoveBatchSize);
      CO_ASSERT_OK(co_await txn->commit());
      total += *moved;
    }
    EXPECT_EQ(total, limit);
    auto source = co_await read(engine, nodePrefix(kSource));
    CO_ASSERT_OK(source);
    RawEntries expectedSource{untouched};
    expectedSource.insert(tasks.begin() + limit, tasks.end());
    EXPECT_EQ(*source, expectedSource);
    for (size_t n = 0; n < kTargets.size(); ++n) {
      auto actual = co_await read(engine, nodePrefix(kTargets[n]));
      CO_ASSERT_OK(actual);
      RawEntries expected;
      for (size_t i = n; i < limit; i += kTargets.size())
        expected.emplace(movedKey(tasks[i].first, kTargets[n]), tasks[i].second);
      EXPECT_EQ(*actual, expected);
    }
  }());
}

TEST(TestGcQueueMove, V2ShortPagesAndByteBudgetDoNotLoseRecords) {
  folly::coro::blockingWait([]() -> CoTask<void> {
    MoveFaultEngine engine;
    engine.pageLimit = 2;
    std::vector<RawEntry> tasks;
    for (size_t i = 0; i < 21; ++i) {
      auto record = task(Type::EntryFile, 0, i);
      record.second.assign(100000, char(i));
      tasks.push_back(std::move(record));
    }
    CO_ASSERT_OK(co_await seed(engine, tasks));
    size_t total = 0;
    while (true) {
      auto txn = engine.createReadWriteTransaction();
      auto moved = co_await GcQueues::move(*txn, {kSource, Type::EntryFile, 0}, kOneTarget, 1000);
      CO_ASSERT_OK(moved);
      CO_ASSERT_OK(co_await txn->commit());
      if (!*moved) break;
      total += *moved;
      engine.pageLimit = 10000;  // Subsequent full pages must be split by bytes, not the row limit.
    }
    EXPECT_EQ(total, tasks.size());
    EXPECT_GE(engine.committedBatches.size(), 3);
    for (const auto &[records, bytes] : engine.committedBatches) {
      EXPECT_LE(records, GcQueues::kMoveBatchSize);
      EXPECT_LE(bytes, GcQueues::kMoveBatchBytes);
    }
    auto target = co_await read(engine, nodePrefix(kTarget));
    CO_ASSERT_OK(target);
    RawEntries expected;
    for (const auto &[key, value] : tasks) expected.emplace(movedKey(key, kTarget), value);
    EXPECT_EQ(*target, expected);
  }());
}

TEST(TestGcQueueMove, V2CollisionAndDiscardLeaveWholeBatchUnchanged) {
  folly::coro::blockingWait([]() -> CoTask<void> {
    kv::MemKVEngine engine;
    const auto first = task(Type::EntryFile, 0, 0), second = task(Type::EntryFile, 0, 1);
    CO_ASSERT_OK(co_await seed(engine, {first, second}));
    auto before = co_await read(engine);
    CO_ASSERT_OK(before);
    {
      auto txn = engine.createReadWriteTransaction();
      CO_ASSERT_OK(co_await GcQueues::move(*txn, {kSource, Type::EntryFile, 0}, kOneTarget, 2));
      // The helper stages one transaction; discarding it must not move any record.
    }
    auto after = co_await read(engine);
    CO_ASSERT_OK(after);
    EXPECT_EQ(*after, *before);
    CO_ASSERT_OK(co_await seed(engine, {{movedKey(second.first, kTarget), "existing target"}}));
    before = co_await read(engine);
    CO_ASSERT_OK(before);
    auto result = co_await kv::WithTransaction(retryStrategy())
                      .run(engine.createReadWriteTransaction(), [&](kv::IReadWriteTransaction &txn) {
                        return GcQueues::move(txn, {kSource, Type::EntryFile, 0}, kOneTarget, 2);
                      });
    CO_ASSERT_ERROR(result, MetaCode::kExists);
    after = co_await read(engine);
    CO_ASSERT_OK(after);
    EXPECT_EQ(*after, *before);
  }());
}

TEST(TestGcQueueMove, InvalidV2SelectorsLeaveRecordsUntouched) {
  folly::coro::blockingWait([]() -> CoTask<void> {
    kv::MemKVEngine engine;
    const auto record = task(Type::EntryFile, 0, 0);
    CO_ASSERT_OK(co_await seed(engine, {record}));
    const GcQueues::QueueId source{kSource, Type::EntryFile, 0};
    const std::vector<std::vector<flat::NodeId>> badTargets{{}, {kSource}, {flat::NodeId(0)}, {kTarget, kTarget}};
    for (const auto &targets : badTargets) {
      auto txn = engine.createReadWriteTransaction();
      CO_ASSERT_ERROR(co_await GcQueues::move(*txn, source, targets, 1), StatusCode::kInvalidArg);
    }
    for (auto badSource : {GcQueues::QueueId{flat::NodeId(0), Type::EntryFile, 0},
                           GcQueues::QueueId{kSource, static_cast<Type>(255), 0},
                           GcQueues::QueueId{kSource, Type::EntryFile, GcQueues::shards(Type::EntryFile)}}) {
      auto txn = engine.createReadWriteTransaction();
      CO_ASSERT_ERROR(co_await GcQueues::move(*txn, badSource, kOneTarget, 1), StatusCode::kInvalidArg);
    }
    auto txn = engine.createReadWriteTransaction();
    CO_ASSERT_ERROR(co_await GcQueues::move(*txn, source, kOneTarget, 0), StatusCode::kInvalidArg);
    auto after = co_await read(engine);
    CO_ASSERT_OK(after);
    EXPECT_EQ(*after, (RawEntries{record}));
  }());
}

TEST(TestGcQueueMove, ConflictRetryReadsCurrentSourceBytes) {
  folly::coro::blockingWait([]() -> CoTask<void> {
    MoveFaultEngine engine;
    const auto first = task(Type::EntryFile, 0, 0), second = task(Type::EntryFile, 0, 1);
    CO_ASSERT_OK(co_await seed(engine, {first, second}));
    engine.fault = MoveFaultEngine::Fault::Conflict;
    engine.source = first.first;
    auto moved = co_await kv::WithTransaction(retryStrategy())
                     .run(engine.createReadWriteTransaction(), [&](kv::IReadWriteTransaction &txn) {
                       return GcQueues::move(txn, {kSource, Type::EntryFile, 0}, kOneTarget, 1);
                     });
    CO_ASSERT_OK(moved);
    EXPECT_EQ(*moved, 1);
    EXPECT_EQ(engine.conflicts, 1);
    EXPECT_EQ(engine.moveCommits, 2);
    auto source = co_await read(engine, nodePrefix(kSource));
    auto target = co_await read(engine, nodePrefix(kTarget));
    CO_ASSERT_OK(source);
    CO_ASSERT_OK(target);
    EXPECT_EQ(*source, (RawEntries{second}));
    EXPECT_EQ(*target, (RawEntries{{movedKey(first.first, kTarget), engine.replacement}}));
  }());
}

TEST(TestGcQueueMove, UnknownCommitStopsAndRerunOnlyMovesRemainingRecords) {
  folly::coro::blockingWait([]() -> CoTask<void> {
    for (auto fault : {MoveFaultEngine::Fault::UnknownBeforeCommit,
                       MoveFaultEngine::Fault::UnknownAfterCommit,
                       MoveFaultEngine::Fault::UnknownAfterConsumed}) {
      MoveFaultEngine engine;
      const auto first = task(Type::EntryFile, 0, 0), second = task(Type::EntryFile, 0, 1);
      CO_ASSERT_OK(co_await seed(engine, {first, second}));
      engine.fault = fault;
      engine.source = first.first;
      auto move = [&](kv::IReadWriteTransaction &txn) {
        return GcQueues::move(txn, {kSource, Type::EntryFile, 0}, kOneTarget, 1);
      };
      auto result = co_await kv::WithTransaction(retryStrategy()).run(engine.createReadWriteTransaction(), move);
      CO_ASSERT_ERROR(result, TransactionCode::kMaybeCommitted);
      EXPECT_EQ(engine.moveCommits, 1);
      auto source = co_await read(engine, nodePrefix(kSource));
      CO_ASSERT_OK(source);
      EXPECT_EQ(source->size(), fault == MoveFaultEngine::Fault::UnknownBeforeCommit ? 2 : 1);
      auto rerun = co_await kv::WithTransaction(retryStrategy()).run(engine.createReadWriteTransaction(), move);
      CO_ASSERT_OK(rerun);
      EXPECT_EQ(*rerun, 1);
      auto target = co_await read(engine, nodePrefix(kTarget));
      CO_ASSERT_OK(target);
      RawEntries expected;
      if (fault != MoveFaultEngine::Fault::UnknownAfterConsumed)
        expected.emplace(movedKey(first.first, kTarget), first.second);
      if (fault != MoveFaultEngine::Fault::UnknownBeforeCommit)
        expected.emplace(movedKey(second.first, kTarget), second.second);
      EXPECT_EQ(*target, expected);
    }
  }());
}

TEST(TestGcQueueMove, LegacyOpaqueValuesAndUnrelatedInodesArePreservedWithTrackedWrites) {
  folly::coro::blockingWait([]() -> CoTask<void> {
    for (const auto &name : {"GC-Node-101", "GC-Node-101.0", "GC-Node-101.3"}) {
      auto engine = std::make_shared<tests::UntrackedTestMemKVEngine>();
      auto source = co_await makeQueue(*engine, InodeId(100), name);
      CO_ASSERT_OK(source);
      const auto tasks = legacyTasks(source->id, 3);
      CO_ASSERT_OK(co_await seed(*engine, tasks));
      auto oldInodes = co_await read(*engine, "INOD");
      CO_ASSERT_OK(oldInodes);
      auto store = meta_cache_directory::ControlStore::forTesting(*engine, 5_s, 10_s);
      meta_cache_directory::test::MemoryDirectory directory;
      meta_cache_directory::client::ControlView view(store);
      meta_cache_directory::client::Writer writer(directory, view);
      MoveMetadataPolicy policy;
      auto allocator = InodeIdAllocator::create(engine);
      auto txn = meta_cache_directory::client::trackTransaction(engine->createReadWriteTransaction(), writer, policy);
      CO_ASSERT_OK(co_await view.refresh());
      auto target = co_await GcLegacyQueues::open(*txn, "GC-Node-201.1", allocator.get());
      CO_ASSERT_OK(target);
      const std::array targets{*target};
      auto moved = co_await GcLegacyQueues::move(*txn, *source, targets, 2);
      CO_ASSERT_OK(moved);
      EXPECT_EQ(*moved, 2);
      CO_ASSERT_OK(co_await txn->commit());
      txn.reset();
      co_await writer.stop();
      auto original = co_await read(*engine, DirEntry::packKey(source->id, ""));
      auto destination = co_await read(*engine, DirEntry::packKey(target->id, ""));
      auto newInodes = co_await read(*engine, "INOD");
      auto v2 = co_await read(*engine, "GCQU");
      CO_ASSERT_OK(original);
      CO_ASSERT_OK(destination);
      CO_ASSERT_OK(newInodes);
      CO_ASSERT_OK(v2);
      EXPECT_EQ(*original, (RawEntries{tasks.back()}));
      for (size_t i = 0; i < 2; ++i) {
        const auto targetKey = DirEntry::packKey(target->id, fmt::format("opaque-task-{:05}", i));
        EXPECT_EQ(destination->at(targetKey), tasks[i].second);
        EXPECT_TRUE(policy.written.contains(tasks[i].first));
        EXPECT_TRUE(policy.written.contains(targetKey));
      }
      for (const auto &[key, value] : *oldInodes) EXPECT_EQ(newInodes->at(key), value);
      EXPECT_TRUE(v2->empty());
    }
  }());
}

TEST(TestGcQueueMove, LegacyCollisionRollsBackCreatedDirectoryAndAllMoves) {
  folly::coro::blockingWait([]() -> CoTask<void> {
    auto engine = std::make_shared<tests::UntrackedTestMemKVEngine>();
    auto source = co_await makeQueue(*engine, InodeId(100), "GC-Node-101.3");
    auto secondTarget = co_await makeQueue(*engine, InodeId(200), "GC-Node-202.1");
    CO_ASSERT_OK(source);
    CO_ASSERT_OK(secondTarget);
    const auto tasks = legacyTasks(source->id, 2);
    CO_ASSERT_OK(co_await seed(*engine, tasks));
    CO_ASSERT_OK(co_await seed(*engine, {{DirEntry::packKey(secondTarget->id, "opaque-task-00001"), "existing"}}));
    auto beforeInodes = co_await read(*engine, "INOD"), beforeEntries = co_await read(*engine, "DENT");
    CO_ASSERT_OK(beforeInodes);
    CO_ASSERT_OK(beforeEntries);
    auto allocator = InodeIdAllocator::create(engine);
    {
      auto txn = engine->createReadWriteTransaction();
      auto firstTarget = co_await GcLegacyQueues::open(*txn, "GC-Node-201.1", allocator.get());
      CO_ASSERT_OK(firstTarget);
      const std::array targets{*firstTarget, *secondTarget};
      CO_ASSERT_ERROR(co_await GcLegacyQueues::move(*txn, *source, targets, 2), MetaCode::kExists);
    }
    auto afterInodes = co_await read(*engine, "INOD"), afterEntries = co_await read(*engine, "DENT");
    CO_ASSERT_OK(afterInodes);
    CO_ASSERT_OK(afterEntries);
    EXPECT_EQ(*afterInodes, *beforeInodes);
    EXPECT_EQ(*afterEntries, *beforeEntries);
  }());
}

TEST(TestGcQueueMove, LegacyMoveRejectsRemovedOrReplacedQueueIdentity) {
  folly::coro::blockingWait([]() -> CoTask<void> {
    for (bool changeSource : {true, false}) {
      for (bool replace : {true, false}) {
        tests::UntrackedTestMemKVEngine engine;
        auto source = co_await makeQueue(engine, InodeId(100), "GC-Node-101.3");
        auto target = co_await makeQueue(engine, InodeId(200), "GC-Node-201.1");
        CO_ASSERT_OK(source);
        CO_ASSERT_OK(target);
        CO_ASSERT_OK(co_await seed(engine, legacyTasks(source->id, 1)));
        const auto changed = changeSource ? *source : *target;
        if (replace) {
          CO_ASSERT_OK(co_await makeQueue(engine, InodeId(300), changed.name));
        } else {
          auto txn = engine.createReadWriteTransaction();
          CO_ASSERT_OK(co_await txn->clear(changed.packKey()));
          CO_ASSERT_OK(co_await txn->clear(Inode::packKey(changed.id)));
          CO_ASSERT_OK(co_await txn->commit());
        }
        auto before = co_await read(engine);
        CO_ASSERT_OK(before);
        const std::array targets{*target};
        auto txn = engine.createReadWriteTransaction();
        EXPECT_TRUE((co_await GcLegacyQueues::move(*txn, *source, targets, 1)).hasError());
        txn.reset();
        auto after = co_await read(engine);
        CO_ASSERT_OK(after);
        EXPECT_EQ(*after, *before);
      }
    }
  }());
}

TEST(TestGcQueueMove, LegacyOpenAndMoveRejectRootAndAliasedDirectories) {
  folly::coro::blockingWait([]() -> CoTask<void> {
    tests::UntrackedTestMemKVEngine engine;
    auto source = co_await makeQueue(engine, InodeId(100), "GC-Node-101.3");
    auto target = co_await makeQueue(engine, InodeId(200), "GC-Node-201.1", true);
    CO_ASSERT_OK(source);
    CO_ASSERT_OK(target);
    CO_ASSERT_OK(co_await seed(engine, legacyTasks(source->id, 2)));
    auto alias = DirEntry::newDirectory(InodeId::gcRoot(), "GC-Node-202.1", target->id, Acl::gcRoot());
    auto root = DirEntry::newDirectory(InodeId::gcRoot(), "GC-Node-999.1", InodeId::gcRoot(), Acl::gcRoot());
    CO_ASSERT_OK(co_await seed(
        engine,
        {{alias.packKey(), serde::serialize(alias.data())}, {root.packKey(), serde::serialize(root.data())}}));
    auto before = co_await read(engine);
    CO_ASSERT_OK(before);
    {
      auto txn = engine.createReadWriteTransaction();
      EXPECT_TRUE((co_await GcLegacyQueues::open(*txn, root.name)).hasError());
      const std::array aliases{*target, alias};
      EXPECT_TRUE((co_await GcLegacyQueues::move(*txn, *source, aliases, 2)).hasError());
    }
    auto after = co_await read(engine);
    CO_ASSERT_OK(after);
    EXPECT_EQ(*after, *before);
  }());
}

TEST(TestGcQueueMove, LegacyUnknownCommitIsReturnedWithoutAdditionalMoves) {
  folly::coro::blockingWait([]() -> CoTask<void> {
    MoveFaultEngine engine;
    auto source = co_await makeQueue(engine, InodeId(100), "GC-Node-101.3");
    auto target = co_await makeQueue(engine, InodeId(200), "GC-Node-201.1");
    CO_ASSERT_OK(source);
    CO_ASSERT_OK(target);
    const auto tasks = legacyTasks(source->id, 2);
    CO_ASSERT_OK(co_await seed(engine, tasks));
    engine.source = tasks[0].first;
    engine.fault = MoveFaultEngine::Fault::UnknownAfterCommit;
    const std::array targets{*target};
    auto move = [&](kv::IReadWriteTransaction &txn) { return GcLegacyQueues::move(txn, *source, targets, 1); };
    CO_ASSERT_ERROR(co_await kv::WithTransaction(retryStrategy()).run(engine.createReadWriteTransaction(), move),
                    TransactionCode::kMaybeCommitted);
    EXPECT_EQ(engine.moveCommits, 1);
    auto remaining = co_await read(engine, DirEntry::packKey(source->id, ""));
    CO_ASSERT_OK(remaining);
    EXPECT_EQ(*remaining, (RawEntries{tasks.back()}));
    auto result = co_await kv::WithTransaction(retryStrategy()).run(engine.createReadWriteTransaction(), move);
    CO_ASSERT_OK(result);
    EXPECT_EQ(*result, 1);
    auto destination = co_await read(engine, DirEntry::packKey(target->id, ""));
    CO_ASSERT_OK(destination);
    EXPECT_EQ(destination->size(), 2);
  }());
}

}  // namespace
}  // namespace hf3fs::meta::server
