#include <algorithm>
#include <atomic>
#include <chrono>
#include <fcntl.h>
#include <fmt/core.h>
#include <folly/Random.h>
#include <folly/ScopeGuard.h>
#include <folly/Synchronized.h>
#include <folly/executors/CPUThreadPoolExecutor.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/Collect.h>
#include <folly/experimental/coro/GtestHelpers.h>
#include <folly/experimental/coro/Sleep.h>
#include <folly/experimental/coro/Task.h>
#include <folly/futures/Barrier.h>
#include <folly/logging/xlog.h>
#include <gtest/gtest.h>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <tuple>
#include <vector>

#include "client/storage/StorageClient.h"
#include "common/kv/ITransaction.h"
#include "common/utils/CPUExecutorGroup.h"
#include "common/utils/Coroutine.h"
#include "common/utils/FaultInjection.h"
#include "common/utils/Result.h"
#include "common/utils/StatusCode.h"
#include "common/utils/UtcTime.h"
#include "fbs/core/user/User.h"
#include "fbs/meta/Common.h"
#include "fbs/meta/Schema.h"
#include "fbs/meta/Service.h"
#include "fbs/storage/Common.h"
#include "fdb/FDBRetryStrategy.h"
#include "gtest/gtest.h"
#include "meta/components/Distributor.h"
#include "meta/components/SessionManager.h"
#include "meta/event/Event.h"
#include "meta/store/FileSession.h"
#include "meta/store/Inode.h"
#include "meta/store/MetaStore.h"
#include "meta/store/ops/BatchOperation.h"
#include "tests/GtestHelpers.h"
#include "tests/meta/MetaTestBase.h"

namespace hf3fs::meta::server {

template <typename KV>
class TestBatchOp : public MetaTestBase<KV> {};

using KVTypes = MetaKVTypes;
TYPED_TEST_SUITE(TestBatchOp, KVTypes);

TYPED_TEST(TestBatchOp, basic) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    config.set_num_meta(1);
    auto cluster = this->createMockCluster(config);
    auto &meta = cluster.meta().getOperator();
    auto &store = cluster.meta().getStore();
    auto &engine = *this->kvEngine();

    // create a inodeId to test
    auto create = co_await meta.create({SUPER_USER, PathAt("test"), {}, O_EXCL, p644});
    CO_ASSERT_OK(create);
    auto inodeId = create->stat.id;

    auto u1 = flat::UserInfo(flat::Uid(1), flat::Gid(1), "");
    auto u2 = flat::UserInfo(flat::Uid(2), flat::Gid(2), "");

    auto waiter1 = BatchedOp::Waiter<SetAttrReq, SetAttrRsp>(
        SetAttrReq::setPermission(SUPER_USER, PathAt(inodeId), AtFlags(), flat::Uid(1), std::nullopt, std::nullopt));
    auto waiter2 = BatchedOp::Waiter<SetAttrReq, SetAttrRsp>(
        SetAttrReq::setPermission(u1, PathAt(inodeId), AtFlags(), std::nullopt, flat::Gid(1), std::nullopt));
    auto waiter3 = BatchedOp::Waiter<SetAttrReq, SetAttrRsp>(
        SetAttrReq::setPermission(u2, PathAt(inodeId), AtFlags(), std::nullopt, flat::Gid(2), std::nullopt));
    auto waiter4 = BatchedOp::Waiter<SyncReq, SyncRsp>(
        SyncReq(SUPER_USER, inodeId, true, SETATTR_TIME_NOW, SETATTR_TIME_NOW, false, meta::VersionedLength{1000, 0}));
    auto waiter5 = BatchedOp::Waiter<CloseReq, CloseRsp>(
        CloseReq(SUPER_USER, inodeId, MetaTestHelper::randomSession(), true, std::nullopt, std::nullopt));
    auto waiter6 = BatchedOp::Waiter<CloseReq, CloseRsp>(
        CloseReq(SUPER_USER, inodeId, std::nullopt, true, std::nullopt, std::nullopt));

    {
      FAULT_INJECTION_SET(10, 3);
      auto batch = std::make_unique<BatchedOp>(store, inodeId);
      batch->add(waiter1);
      batch->add(waiter2);
      batch->add(waiter3);
      batch->add(waiter4);
      batch->retry(Status(StatusCode::kInvalidArg));

      auto txn = engine.createReadWriteTransaction();
      auto driver = OperationDriver(*batch, Void{});
      auto result = co_await driver.run(std::move(txn), {}, false);
      CO_ASSERT_OK(result);
      CO_ASSERT_EQ(result->asFile().getVersionedLength(), (meta::VersionedLength{1000, 0}));
      CO_ASSERT_EQ(result->acl.uid, flat::Uid(1));
      CO_ASSERT_EQ(result->acl.gid, flat::Gid(1));

      CO_ASSERT_OK(waiter1.getResult());
      CO_ASSERT_OK(waiter2.getResult());
      CO_ASSERT_ERROR(waiter3.getResult(), MetaCode::kNoPermission);
      CO_ASSERT_OK(waiter4.getResult());
    };

    {
      FAULT_INJECTION_SET(10, 3);
      auto batch = std::make_unique<BatchedOp>(store, inodeId);
      batch->add(waiter4);
      batch->add(waiter5);
      batch->add(waiter6);
      batch->retry(Status(StatusCode::kInvalidArg));

      auto txn = engine.createReadWriteTransaction();
      auto driver = OperationDriver(*batch, Void{});
      auto result = co_await driver.run(std::move(txn), {}, false);
      if (!result.hasError()) {
        CO_ASSERT_EQ(result->asFile().getVersionedLength(), (meta::VersionedLength{0, 1}));
        CO_ASSERT_OK(waiter4.getResult());
        CO_ASSERT_OK(waiter5.getResult());
        CO_ASSERT_ERROR(waiter6.getResult(), StatusCode::kInvalidArg);
      }
    };
  }());
}

TYPED_TEST(TestBatchOp, readonlyCompletesAllWaiters) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    config.set_num_meta(1);
    auto cluster = this->createMockCluster(config);
    auto &meta = cluster.meta().getOperator();
    auto &store = cluster.meta().getStore();
    const auto parent = InodeId::root();

    BatchedOp::Waiter<SyncReq, SyncRsp> sync(SyncReq(SUPER_USER, parent, false, {}, {}));
    BatchedOp::Waiter<CloseReq, CloseRsp> close(CloseReq(SUPER_USER, parent, {}, false, {}, {}));
    BatchedOp::Waiter<SetAttrReq, SetAttrRsp> setattr(
        SetAttrReq::utimes(SUPER_USER, PathAt(parent), AtFlags(), SETATTR_TIME_NOW, {}));
    BatchedOp::Waiter<CreateReq, CreateRsp> create(
        CreateReq(SUPER_USER, PathAt(parent, "readonly-batch"), {}, O_EXCL, p644));
    BatchedOp batch(store, parent);
    batch.add(sync);
    batch.add(close);
    batch.add(setattr);
    batch.add(create);
    const Void request;
    auto driver = OperationDriver(batch, request);
    CO_ASSERT_ERROR(co_await driver.run(this->kvEngine()->createReadWriteTransaction(), {}, true),
                    StatusCode::kReadOnlyMode);

    // An early rejection must complete every waiter without running the operation.
    CO_ASSERT_TRUE(sync.baton.ready());
    CO_ASSERT_TRUE(close.baton.ready());
    CO_ASSERT_TRUE(setattr.baton.ready());
    CO_ASSERT_TRUE(create.baton.ready());
    CO_ASSERT_TRUE(sync.result.has_value());
    CO_ASSERT_TRUE(close.result.has_value());
    CO_ASSERT_TRUE(setattr.result.has_value());
    CO_ASSERT_TRUE(create.result.has_value());
    CO_ASSERT_ERROR(sync.getResult(), StatusCode::kReadOnlyMode);
    CO_ASSERT_ERROR(close.getResult(), StatusCode::kReadOnlyMode);
    CO_ASSERT_ERROR(setattr.getResult(), StatusCode::kReadOnlyMode);
    CO_ASSERT_ERROR(create.getResult(), StatusCode::kReadOnlyMode);

    // Exercise the RPC coordinator as well, including reuse of the rejected batch's slot.
    config.mock_meta().set_readonly(true);
    CO_ASSERT_ERROR(co_await meta.sync(sync.req), StatusCode::kReadOnlyMode);
    CO_ASSERT_ERROR(co_await meta.create(create.req), StatusCode::kReadOnlyMode);
    config.mock_meta().set_readonly(false);
    CO_ASSERT_OK(co_await meta.create(create.req));
  }());
}

// Only the length path of sync/close relies on ownership. Create and setattr batches run on a server
// that lost the inode and read no Distributor version, while a length sync there is refused.
TYPED_TEST(TestBatchOp, onlyLengthPathChecksOwnership) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    config.set_num_meta(1);
    auto cluster = this->createMockCluster(config);
    auto &meta = cluster.meta().getOperator();
    auto &store = cluster.meta().getStore();

    auto mkdir = co_await meta.mkdirs({SUPER_USER, PathAt("dir"), p755, false});
    CO_ASSERT_OK(mkdir);
    const auto dirId = mkdir->stat.id;
    auto file = co_await meta.create({SUPER_USER, PathAt(dirId, "file"), {}, O_EXCL, p644});
    CO_ASSERT_OK(file);
    const auto fileId = file->stat.id;

    // Let another server take both inodes. Membership is rendezvous hashed, so the joiner has to
    // outweigh the current owner of each.
    const auto owner = cluster.meta().getDistributor().nodeId();
    flat::NodeId node(5000);
    while (Weight::select({owner, node}, dirId) == owner || Weight::select({owner, node}, fileId) == owner) {
      node = flat::NodeId(node + 1);
    }
    // Heap-allocated: CPUExecutorGroup is over-aligned, and folly allocates coroutine frames with only the
    // default new alignment, so a local here would be misaligned.
    auto exec = std::make_unique<CPUExecutorGroup>(1, "joiner");
    Distributor joiner(Distributor::Config{}, node, this->kvEngine());
    joiner.start(*exec);
    SCOPE_EXIT {
      joiner.stopAndJoin();
      exec->join();
    };

    InodeId created;
    auto create = [&](auto &txn) -> CoTask<void> {
      auto result = co_await BatchedOp::create(store, txn, {SUPER_USER, PathAt(dirId, "new"), {}, O_EXCL, p644});
      CO_ASSERT_OK(result);
      created = result->stat.id;
    };
    CHECK_CONFLICT_SET(
        create,
        (std::vector<String>{MetaTestHelper::getInodeKey(dirId),
                             MetaTestHelper::getDirEntryKey(dirId, "new"),
                             MetaTestHelper::getInodeKey(created)}),
        (std::vector<String>{MetaTestHelper::getDirEntryKey(dirId, "new"), MetaTestHelper::getInodeKey(created)}),
        true);

    auto setattr = [&](auto &txn) -> CoTask<void> {
      BatchedOp::Waiter<SetAttrReq, SetAttrRsp> waiter(
          SetAttrReq::setPermission(SUPER_USER, PathAt(fileId), AtFlags(), {}, {}, p700));
      BatchedOp batch(store, fileId);
      batch.add(waiter);
      batch.finish(co_await batch.run(txn));
      CO_ASSERT_OK(waiter.getResult());
    };
    CHECK_CONFLICT_SET(setattr,
                       (std::vector<String>{MetaTestHelper::getInodeKey(fileId)}),
                       (std::vector<String>{MetaTestHelper::getInodeKey(fileId)}),
                       true);

    BatchedOp::Waiter<SyncReq, SyncRsp> sync(SyncReq(SUPER_USER, fileId, true, {}, {}, false, VersionedLength{10, 0}));
    BatchedOp batch(store, fileId);
    batch.add(sync);
    auto txn = this->kvEngine()->createReadWriteTransaction();
    CO_ASSERT_ERROR(co_await batch.run(*txn), MetaCode::kBusy);
  }());
}

TYPED_TEST(TestBatchOp, batch) {
  auto cluster = this->createMockCluster();
  auto &meta = cluster.meta().getOperator();

  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto req1 = SyncReq(SUPER_USER, InodeId(1), true, {}, {});
    auto req2 = SyncReq(SUPER_USER, InodeId(2), true, {}, {});

    BatchedOp::Waiter<SyncReq, SyncRsp> waiter1(req1), waiter2(req1), waiter3(req1), waiter4(req2), waiter5(req1);
    auto batch1 = meta.addBatchReq(InodeId(1), waiter1);
    CO_ASSERT_NE(batch1.get(), nullptr);
    auto batch2 = meta.addBatchReq(InodeId(1), waiter2);
    CO_ASSERT_NE(batch2.get(), nullptr);
    auto batch3 = meta.addBatchReq(InodeId(1), waiter3);
    CO_ASSERT_EQ(batch3.get(), nullptr);
    auto batch4 = meta.addBatchReq(InodeId(2), waiter4);
    CO_ASSERT_NE(batch4.get(), nullptr);
    CO_ASSERT_NE(batch1.get(), batch4.get());

    // batch 1 can run, but batch 2 can't
    CO_ASSERT_TRUE(waiter1.baton.ready());
    CO_ASSERT_FALSE(waiter2.baton.ready());
    CO_ASSERT_OK(co_await meta.runBatch(InodeId(1), std::move(batch1)));
    CO_ASSERT_TRUE(waiter2.baton.ready());
    CO_ASSERT_FALSE(waiter3.baton.ready());
    CO_ASSERT_OK(co_await meta.runBatch(InodeId(1), std::move(batch2)));
    CO_ASSERT_TRUE(waiter3.baton.ready());

    auto batch5 = meta.addBatchReq(InodeId(1), waiter5);
    CO_ASSERT_NE(batch5.get(), nullptr);
    CO_ASSERT_TRUE(waiter5.baton.ready());

    std::unique_ptr<BatchedOp> batch6;
    std::vector<std::unique_ptr<BatchedOp::Waiter<SyncReq, SyncRsp>>> waiters;
    for (size_t i = 0; i < 5000; i++) {
      auto waiter = std::make_unique<BatchedOp::Waiter<SyncReq, SyncRsp>>(req1);
      auto batch = meta.addBatchReq(InodeId(1), *waiter);
      if (!batch6) {
        CO_ASSERT_TRUE(batch);
        batch6 = std::move(batch);
      }
      if (i >= cluster.config().mock_meta().max_batch_operations()) {
        CO_ASSERT_TRUE(waiter->baton.ready());
        CO_ASSERT_EQ(waiter->getResult().error().code(), MetaCode::kBusy);
      } else {
        CO_ASSERT_FALSE(waiter->baton.ready()) << fmt::format("{}", i);
      }
      waiters.push_back(std::move(waiter));
    }

    // reject timeout operation
    CO_ASSERT_ERROR(co_await meta.runBatch(InodeId(1), std::move(batch5), SteadyClock::now()),
                    MetaCode::kOperationTimeout);
  }());
}

namespace {

class EventInspectableBatch : public BatchedOp {
 public:
  using BatchedOp::BatchedOp;

  size_t createEventCount() const {
    return std::count_if(events_.begin(), events_.end(), [](const Event &event) {
      return event.type == Event::Type::Create;
    });
  }

  size_t createTraceCount() const {
    return std::count_if(traces_.begin(), traces_.end(), [](const MetaEventTrace &trace) {
      return trace.eventType == Event::Type::Create;
    });
  }

  size_t openWriteEventCount() const {
    return std::count_if(events_.begin(), events_.end(), [](const Event &event) {
      return event.type == Event::Type::OpenWrite;
    });
  }

  size_t openWriteTraceCount() const {
    return std::count_if(traces_.begin(), traces_.end(), [](const MetaEventTrace &trace) {
      return trace.eventType == Event::Type::OpenWrite;
    });
  }
};

class TestBatchCreateEvents : public MetaTestBase<kv::mem::MemKV> {};

TEST_F(TestBatchCreateEvents, RetryOpeningAnotherCreatorsFileDoesNotRecordCreation) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    config.set_num_meta(1);
    auto cluster = createMockCluster(config);
    auto &meta = cluster.meta().getOperator();
    const auto session = SessionInfo(cluster.mgmtdClient()->getOneActiveClient(), Uuid::random());
    CreateReq req(SUPER_USER, PathAt(InodeId::root(), "create-event-race"), session, O_RDWR | O_CREAT, p644);
    req.client = session.client;
    BatchedOp::Waiter<CreateReq, CreateRsp> waiter(req);
    EventInspectableBatch batch(cluster.meta().getStore(), InodeId::root());
    batch.add(waiter);

    auto txn = kvEngine()->createReadWriteTransaction();
    auto result = co_await batch.run(*txn);
    CO_ASSERT_OK(result);
    CO_ASSERT_TRUE(waiter.result.has_value());
    CO_ASSERT_OK(*waiter.result);
    const auto uncommittedId = waiter.result->value().stat.id;
    CO_ASSERT_OK(co_await txn->cancel());
    batch.retry(Status(TransactionCode::kConflict));

    // This separate request wins the name while the original transaction retries.
    auto winner = co_await meta.create({SUPER_USER, req.path, {}, O_EXCL, p644});
    CO_ASSERT_OK(winner);
    CO_ASSERT_NE(winner->stat.id, uncommittedId);
    txn = kvEngine()->createReadWriteTransaction();
    result = co_await batch.run(*txn);
    CO_ASSERT_OK(result);
    CO_ASSERT_OK(co_await txn->commit());
    batch.finish(result);
    auto opened = waiter.getResult();
    CO_ASSERT_OK(opened);
    CO_ASSERT_EQ(opened->stat.id, winner->stat.id);
    CO_ASSERT_FALSE(opened->needTruncate);
    CO_ASSERT_EQ(batch.createEventCount(), 0);
    CO_ASSERT_EQ(batch.createTraceCount(), 0);
    CO_ASSERT_EQ(batch.openWriteEventCount(), 1);
    CO_ASSERT_EQ(batch.openWriteTraceCount(), 1);
  }());
}

TEST_F(TestBatchCreateEvents, DuplicateRpcDoesNotRepeatCreationEvent) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    config.set_num_meta(1);
    auto cluster = createMockCluster(config);
    const auto session = SessionInfo(cluster.mgmtdClient()->getOneActiveClient(), Uuid::random());
    CreateReq req(SUPER_USER,
                  PathAt(InodeId::root(), "create-event-duplicate"),
                  session,
                  O_RDWR | O_CREAT | O_TRUNC | O_EXCL,
                  p644);
    req.client = session.client;
    auto created = co_await cluster.meta().getOperator().create(req);
    CO_ASSERT_OK(created);

    // The first RPC already completed this creation. Repeating its UUID must
    // return the file without recording another Create or OpenWrite event.
    BatchedOp::Waiter<CreateReq, CreateRsp> waiter(req);
    EventInspectableBatch batch(cluster.meta().getStore(), InodeId::root());
    batch.add(waiter);
    auto txn = kvEngine()->createReadWriteTransaction();
    auto result = co_await batch.run(*txn);
    CO_ASSERT_OK(result);
    CO_ASSERT_OK(co_await txn->commit());
    batch.finish(result);
    auto replayed = waiter.getResult();
    CO_ASSERT_OK(replayed);
    CO_ASSERT_EQ(replayed->stat.id, created->stat.id);
    CO_ASSERT_FALSE(replayed->needTruncate);
    CO_ASSERT_EQ(batch.createEventCount(), 0);
    CO_ASSERT_EQ(batch.createTraceCount(), 0);

    CO_ASSERT_EQ(batch.openWriteEventCount(), 0);
    CO_ASSERT_EQ(batch.openWriteTraceCount(), 0);

    // A new request UUID with a fresh write session is an actual open and must
    // still produce OpenWrite without reporting another file creation.
    auto freshReq = req;
    freshReq.uuid = Uuid::random();
    freshReq.flags = OpenFlags(O_RDWR | O_CREAT);
    freshReq.session = SessionInfo(session.client, Uuid::random());
    BatchedOp::Waiter<CreateReq, CreateRsp> freshWaiter(freshReq);
    EventInspectableBatch freshBatch(cluster.meta().getStore(), InodeId::root());
    freshBatch.add(freshWaiter);
    txn = kvEngine()->createReadWriteTransaction();
    result = co_await freshBatch.run(*txn);
    CO_ASSERT_OK(result);
    CO_ASSERT_OK(co_await txn->commit());
    freshBatch.finish(result);
    auto opened = freshWaiter.getResult();
    CO_ASSERT_OK(opened);
    CO_ASSERT_EQ(opened->stat.id, created->stat.id);
    CO_ASSERT_EQ(freshBatch.createEventCount(), 0);
    CO_ASSERT_EQ(freshBatch.createTraceCount(), 0);
    CO_ASSERT_EQ(freshBatch.openWriteEventCount(), 1);
    CO_ASSERT_EQ(freshBatch.openWriteTraceCount(), 1);
  }());
}

TEST_F(TestBatchCreateEvents, CreateUnderDeletedParentRejectsReplayAndNewUuidForBothPathForms) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    config.set_num_meta(1);
    config.mock_meta().gc().set_enable(false);
    auto cluster = createMockCluster(config);
    auto &meta = cluster.meta().getOperator();
    auto directory = co_await meta.mkdirs({SUPER_USER, "deleted-create-parent", p755, false});
    CO_ASSERT_OK(directory);
    const auto parent = directory->stat.id;
    CreateReq original(SUPER_USER, PathAt(parent, "file"), {}, O_RDONLY, p644);
    auto created = co_await meta.create(original);
    CO_ASSERT_OK(created);
    CO_ASSERT_OK(co_await meta.remove({SUPER_USER, "deleted-create-parent", AtFlags(), true}));

    // Recursive removal detaches the parent but keeps its children until GC.
    // A held parent inode can still resolve both names, taking different create paths.
    auto reader = kvEngine()->createReadonlyTransaction();
    auto removed = co_await Inode::snapshotLoad(*reader, parent);
    CO_ASSERT_OK(removed);
    CO_ASSERT_TRUE(removed->has_value());
    CO_ASSERT_EQ(removed->value().nlink, 0);
    const auto writeSession = SessionInfo(cluster.mgmtdClient()->getOneActiveClient(), Uuid::random());
    for (const auto *name : {"file", "./file"}) {
      for (bool replay : {true, false}) {
        auto req = original;
        req.path = PathAt(parent, name);
        if (!replay) req.uuid = Uuid::random();
        CO_ASSERT_ERROR(co_await meta.create(req), MetaCode::kNotFound);
      }

      // Preserve the existing read-only open contract while rejecting new writers.
      auto opened = co_await meta.open({SUPER_USER, PathAt(parent, name), {}, O_RDONLY});
      CO_ASSERT_OK(opened);
      CO_ASSERT_EQ(opened->stat.id, created->stat.id);
      CO_ASSERT_ERROR(co_await meta.open({SUPER_USER, PathAt(parent, name), writeSession, O_RDWR}),
                      MetaCode::kNotFound);
    }
  }());
}

TEST_F(TestBatchCreateEvents, MaybeCommittedAndRpcReplayPreserveCreationAccessAndAudit) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    config.set_num_meta(1);
    auto cluster = createMockCluster(config);
    auto &meta = cluster.meta().getOperator();
    const auto user = UserInfo(Uid(41), Gid(41), String());
    const auto client = cluster.mgmtdClient()->getOneActiveClient();
    auto directory = co_await meta.mkdirs({SUPER_USER, "restricted-create-mode", p777, false});
    CO_ASSERT_OK(directory);
    const auto parent = directory->stat.id;

    for (bool writable : {true, false}) {
      const auto name = writable ? "write-0444" : "read-0000";
      const auto session = writable ? std::optional(SessionInfo(client, Uuid::random())) : std::nullopt;
      CreateReq req(user,
                    PathAt(parent, name),
                    session,
                    (writable ? O_WRONLY | O_TRUNC : O_RDONLY) | O_CREAT | O_EXCL,
                    Permission(writable ? 0444 : 0000));
      req.client = client;
      BatchedOp::Waiter<CreateReq, CreateRsp> waiter(req);
      EventInspectableBatch batch(cluster.meta().getStore(), parent);
      batch.add(waiter);
      auto txn = kvEngine()->createReadWriteTransaction();
      auto result = co_await batch.run(*txn);
      CO_ASSERT_OK(result);
      CO_ASSERT_TRUE(waiter.result.has_value());
      CO_ASSERT_OK(*waiter.result);
      const auto createdId = waiter.result->value().stat.id;
      CO_ASSERT_OK(co_await txn->commit());
      CO_ASSERT_EQ(batch.createEventCount(), 0);
      CO_ASSERT_EQ(batch.createTraceCount(), 0);
      CO_ASSERT_EQ(batch.openWriteEventCount(), 0);
      CO_ASSERT_EQ(batch.openWriteTraceCount(), 0);

      // Creating a file can grant access that its initial mode denies to a new
      // open. The same UUID recovers that creation without opening or truncating again.
      batch.retry(Status(TransactionCode::kMaybeCommitted));
      txn = kvEngine()->createReadWriteTransaction();
      result = co_await batch.run(*txn);
      CO_ASSERT_OK(result);
      CO_ASSERT_OK(co_await txn->commit());
      batch.finish(result);
      auto replayed = waiter.getResult();
      CO_ASSERT_OK(replayed);
      CO_ASSERT_EQ(replayed->stat.id, createdId);
      CO_ASSERT_FALSE(replayed->needTruncate);
      CO_ASSERT_EQ(batch.createEventCount(), 1);
      CO_ASSERT_EQ(batch.createTraceCount(), 1);
      CO_ASSERT_EQ(batch.openWriteEventCount(), writable ? 1 : 0);
      CO_ASSERT_EQ(batch.openWriteTraceCount(), writable ? 1 : 0);

      // A client RPC retry uses the same UUID and has the same result, even
      // for 0444/0000. This RPC did not create the file and must not repeat its audit.
      BatchedOp::Waiter<CreateReq, CreateRsp> duplicateWaiter(req);
      EventInspectableBatch duplicate(cluster.meta().getStore(), parent);
      duplicate.add(duplicateWaiter);
      txn = kvEngine()->createReadWriteTransaction();
      result = co_await duplicate.run(*txn);
      CO_ASSERT_OK(result);
      CO_ASSERT_OK(co_await txn->commit());
      duplicate.finish(result);
      auto duplicated = duplicateWaiter.getResult();
      CO_ASSERT_OK(duplicated);
      CO_ASSERT_EQ(duplicated->stat.id, createdId);
      CO_ASSERT_FALSE(duplicated->needTruncate);
      CO_ASSERT_EQ(duplicate.createEventCount(), 0);
      CO_ASSERT_EQ(duplicate.createTraceCount(), 0);
      CO_ASSERT_EQ(duplicate.openWriteEventCount(), 0);
      CO_ASSERT_EQ(duplicate.openWriteTraceCount(), 0);
    }
  }());
}

TEST_F(TestBatchCreateEvents, ChangedEntryUuidUsesNormalOpenPermissionChecks) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    config.set_num_meta(1);
    auto cluster = createMockCluster(config);
    auto &meta = cluster.meta().getOperator();
    const auto user = UserInfo(Uid(41), Gid(41), String());
    auto directory = co_await meta.mkdirs({SUPER_USER, "changed-creation-uuid", p777, false});
    CO_ASSERT_OK(directory);
    const auto parent = directory->stat.id;
    // Do not use O_EXCL: a mismatched UUID must reach the target ACL check,
    // instead of being rejected merely because the directory entry exists.
    CreateReq req(user, PathAt(parent, "file"), {}, O_RDONLY | O_CREAT, Permission(0000));
    BatchedOp::Waiter<CreateReq, CreateRsp> waiter(req);
    EventInspectableBatch batch(cluster.meta().getStore(), parent);
    batch.add(waiter);
    auto txn = kvEngine()->createReadWriteTransaction();
    auto result = co_await batch.run(*txn);
    CO_ASSERT_OK(result);
    CO_ASSERT_TRUE(waiter.result.has_value());
    CO_ASSERT_OK(*waiter.result);
    const auto createdId = waiter.result->value().stat.id;
    CO_ASSERT_OK(co_await txn->commit());

    // A different directory-entry UUID means this is now the ordinary
    // existing-file path. Keep the inode and mode to isolate its ACL check.
    auto writer = kvEngine()->createReadWriteTransaction();
    auto entry = co_await DirEntry::load(*writer, parent, "file");
    CO_ASSERT_OK(entry);
    CO_ASSERT_TRUE(entry->has_value());
    CO_ASSERT_EQ(entry->value().id, createdId);
    entry->value().uuid = Uuid::random();
    CO_ASSERT_NE(entry->value().uuid, req.uuid);
    CO_ASSERT_OK(co_await entry->value().store(*writer));
    CO_ASSERT_OK(co_await writer->commit());

    batch.retry(Status(TransactionCode::kMaybeCommitted));
    txn = kvEngine()->createReadWriteTransaction();
    result = co_await batch.run(*txn);
    CO_ASSERT_OK(result);
    CO_ASSERT_OK(co_await txn->commit());
    batch.finish(result);
    CO_ASSERT_ERROR(waiter.getResult(), MetaCode::kNoPermission);
    CO_ASSERT_EQ(batch.createEventCount(), 0);
    CO_ASSERT_EQ(batch.createTraceCount(), 0);
    CO_ASSERT_EQ(batch.openWriteEventCount(), 0);
    CO_ASSERT_EQ(batch.openWriteTraceCount(), 0);
    auto reader = kvEngine()->createReadonlyTransaction();
    auto stored = co_await Inode::snapshotLoad(*reader, createdId);
    CO_ASSERT_OK(stored);
    CO_ASSERT_TRUE(stored->has_value());
    CO_ASSERT_EQ(stored->value().acl.perm, Permission(0000));
  }());
}

TEST_F(TestBatchCreateEvents, CreateReplayStillRejectsImmutableFile) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    config.set_num_meta(1);
    auto cluster = createMockCluster(config);
    auto &meta = cluster.meta().getOperator();
    const auto user = UserInfo(Uid(41), Gid(41), String());
    const auto session = SessionInfo(cluster.mgmtdClient()->getOneActiveClient(), Uuid::random());
    auto directory = co_await meta.mkdirs({SUPER_USER, "immutable-replay", p777, false});
    CO_ASSERT_OK(directory);
    const auto parent = directory->stat.id;
    CreateReq req(user, PathAt(parent, "file"), session, O_WRONLY | O_CREAT | O_EXCL, Permission(0444));
    req.client = session.client;
    BatchedOp::Waiter<CreateReq, CreateRsp> waiter(req);
    EventInspectableBatch batch(cluster.meta().getStore(), parent);
    batch.add(waiter);
    auto txn = kvEngine()->createReadWriteTransaction();
    auto result = co_await batch.run(*txn);
    CO_ASSERT_OK(result);
    CO_ASSERT_TRUE(waiter.result.has_value());
    CO_ASSERT_OK(*waiter.result);
    const auto createdId = waiter.result->value().stat.id;
    CO_ASSERT_OK(co_await txn->commit());
    CO_ASSERT_OK(co_await meta.setAttr(SetAttrReq::setIFlags(SUPER_USER, createdId, IFlags(FS_IMMUTABLE_FL))));

    batch.retry(Status(TransactionCode::kMaybeCommitted));
    txn = kvEngine()->createReadWriteTransaction();
    result = co_await batch.run(*txn);
    CO_ASSERT_OK(result);
    CO_ASSERT_OK(co_await txn->commit());
    batch.finish(result);
    auto rejected = waiter.getResult();
    CO_ASSERT_ERROR(rejected, MetaCode::kNoPermission);
    CO_ASSERT_NE(rejected.error().message().find("FS_IMMUTABLE_FL"), std::string::npos);
    CO_ASSERT_EQ(batch.createEventCount(), 0);
    CO_ASSERT_EQ(batch.createTraceCount(), 0);
    CO_ASSERT_EQ(batch.openWriteEventCount(), 0);
    CO_ASSERT_EQ(batch.openWriteTraceCount(), 0);
  }());
}

TEST_F(TestBatchCreateEvents, CreateReplayStillRequiresProgressiveLayoutCapability) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    config.set_num_meta(1);
    config.mock_meta().set_progressive_stripe_default({0, 0});
    auto cluster = createMockCluster(config);
    auto &meta = cluster.meta().getOperator();
    const auto user = UserInfo(Uid(41), Gid(41), String());
    auto directory = co_await meta.mkdirs({SUPER_USER, "progressive-replay", p777, false});
    CO_ASSERT_OK(directory);
    const auto parent = directory->stat.id;
    CreateReq req(user, PathAt(parent, "file"), {}, O_RDONLY | O_CREAT | O_EXCL, Permission(0000));
    req.clientFeatures = 0;
    BatchedOp::Waiter<CreateReq, CreateRsp> waiter(req);
    EventInspectableBatch batch(cluster.meta().getStore(), parent);
    batch.add(waiter);
    auto txn = kvEngine()->createReadWriteTransaction();
    auto result = co_await batch.run(*txn);
    CO_ASSERT_OK(result);
    CO_ASSERT_TRUE(waiter.result.has_value());
    CO_ASSERT_OK(*waiter.result);
    const auto createdId = waiter.result->value().stat.id;
    CO_ASSERT_EQ(waiter.result->value().stat.asFile().length, 0);
    CO_ASSERT_FALSE(waiter.result->value().stat.asFile().layout.progressiveStripe());
    CO_ASSERT_OK(co_await txn->commit());

    // This empty read-only file has no write sessions or chunks to copy. Change
    // layouts through the normal migration API before recovering the lost reply.
    auto target = Layout::newEmpty(ChainTableId(1), 512 * 1024, 4);
    target.stripeQuotaChunks = 8;
    target.stripeGrowthFactor = 4;
    StartMigrationReq start(SUPER_USER, createdId, target);
    start.clientFeatures = kSupportedClientFeatures;
    CO_ASSERT_OK(co_await meta.startMigration(start));
    CompleteMigrationReq complete(SUPER_USER, createdId);
    complete.clientFeatures = kSupportedClientFeatures;
    CO_ASSERT_OK(co_await meta.completeMigration(complete));
    StatReq stat(SUPER_USER, createdId, AtFlags());
    stat.clientFeatures = kSupportedClientFeatures;
    auto migrated = co_await meta.stat(stat);
    CO_ASSERT_OK(migrated);
    CO_ASSERT_TRUE(migrated->stat.asFile().layout.progressiveStripe());
    CO_ASSERT_EQ(migrated->stat.asFile().secondaryLayoutStatus, SecondaryLayoutStatus::STALE);

    batch.retry(Status(TransactionCode::kMaybeCommitted));
    txn = kvEngine()->createReadWriteTransaction();
    result = co_await batch.run(*txn);
    CO_ASSERT_OK(result);
    CO_ASSERT_OK(co_await txn->commit());
    batch.finish(result);
    CO_ASSERT_EQ(waiter.req.clientFeatures, 0);
    CO_ASSERT_ERROR(waiter.getResult(), StatusCode::kNotSupported);
    CO_ASSERT_EQ(batch.createEventCount(), 0);
    CO_ASSERT_EQ(batch.createTraceCount(), 0);
    CO_ASSERT_EQ(batch.openWriteEventCount(), 0);
    CO_ASSERT_EQ(batch.openWriteTraceCount(), 0);
  }());
}

TEST_F(TestBatchCreateEvents, OlderRetrySnapshotPreservesCommittedCreationAndAudit) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    config.set_num_meta(1);
    config.mock_meta().set_progressive_stripe_default({0, 0});
    auto cluster = createMockCluster(config);
    auto &meta = cluster.meta().getOperator();
    // Materialize the distributor before capturing a version reused by a retry.
    CO_ASSERT_OK(co_await meta.create({SUPER_USER, "warm-create-retry", {}, O_EXCL, p644}));
    auto directory = co_await meta.mkdirs({SUPER_USER, "older-create-snapshot", p777, false});
    CO_ASSERT_OK(directory);
    const auto parent = directory->stat.id;
    const auto user = UserInfo(Uid(41), Gid(41), String());
    const auto session = SessionInfo(cluster.mgmtdClient()->getOneActiveClient(), Uuid::random());
    CreateReq req(user, PathAt(parent, "file"), session, O_WRONLY | O_CREAT | O_EXCL, Permission(0444));
    req.client = session.client;
    BatchedOp::Waiter<CreateReq, CreateRsp> waiter(req);
    EventInspectableBatch batch(cluster.meta().getStore(), parent);
    batch.add(waiter);

    auto txn = kvEngine()->createReadWriteTransaction();
    auto beforeCreation = co_await txn->getReadVersion();
    CO_ASSERT_OK(beforeCreation);
    auto result = co_await batch.run(*txn);
    CO_ASSERT_OK(result);
    CO_ASSERT_TRUE(waiter.result.has_value());
    CO_ASSERT_OK(*waiter.result);
    const auto committedId = waiter.result->value().stat.id;
    CO_ASSERT_OK(co_await txn->commit());
    batch.retry(Status(TransactionCode::kMaybeCommitted));

    // Inject an older snapshot explicitly. This tests application-level handling
    // of stale reads; it does not simulate or reproduce a real FDB cluster fault.
    txn = kvEngine()->createReadWriteTransaction();
    txn->setReadVersion(*beforeCreation);
    result = co_await batch.run(*txn);
    CO_ASSERT_OK(result);
    CO_ASSERT_TRUE(waiter.result.has_value());
    CO_ASSERT_OK(*waiter.result);
    const auto conflictingId = waiter.result->value().stat.id;
    CO_ASSERT_NE(conflictingId, committedId);
    auto conflict = co_await txn->commit();
    CO_ASSERT_ERROR(conflict, TransactionCode::kConflict);
    batch.retry(conflict.error());

    // A fresh snapshot finds the first committed inode. Recover that creation
    // without truncation, and retain its audit despite the intervening failed attempt.
    txn = kvEngine()->createReadWriteTransaction();
    result = co_await batch.run(*txn);
    CO_ASSERT_OK(result);
    CO_ASSERT_OK(co_await txn->commit());
    batch.finish(result);
    auto recovered = waiter.getResult();
    CO_ASSERT_OK(recovered);
    CO_ASSERT_EQ(recovered->stat.id, committedId);
    CO_ASSERT_FALSE(recovered->needTruncate);
    CO_ASSERT_EQ(batch.createEventCount(), 1);
    CO_ASSERT_EQ(batch.createTraceCount(), 1);
    CO_ASSERT_EQ(batch.openWriteEventCount(), 1);
    CO_ASSERT_EQ(batch.openWriteTraceCount(), 1);

    auto reader = kvEngine()->createReadonlyTransaction();
    auto discarded = co_await Inode::snapshotLoad(*reader, conflictingId);
    CO_ASSERT_OK(discarded);
    CO_ASSERT_FALSE(discarded->has_value());
    auto sessions = co_await FileSession::list(*reader, committedId, false);
    CO_ASSERT_OK(sessions);
    CO_ASSERT_EQ(sessions->size(), 1);
    CO_ASSERT_EQ(sessions->front().sessionId, session.session);
    CO_ASSERT_EQ(sessions->front().clientId, session.client);
  }());
}

}  // namespace

}  // namespace hf3fs::meta::server
