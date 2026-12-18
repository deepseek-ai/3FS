#include <fcntl.h>
#include <fmt/format.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/GtestHelpers.h>
#include <gtest/gtest.h>
#include <linux/fs.h>
#include <optional>
#include <vector>

#include "common/serde/Serde.h"
#include "common/utils/Coroutine.h"
#include "common/utils/StatusCode.h"
#include "common/utils/UtcTime.h"
#include "fbs/meta/Service.h"
#include "meta/store/FileSession.h"
#include "meta/store/ops/BatchOperation.h"
#include "tests/GtestHelpers.h"
#include "tests/meta/MetaTestBase.h"

namespace hf3fs::meta::server {
namespace {

template <typename KV>
class TestBatchCreateReplay : public MetaTestBase<KV> {};

using KVTypes = MetaKVTypes;
TYPED_TEST_SUITE(TestBatchCreateReplay, KVTypes);

TYPED_TEST(TestBatchCreateReplay, ReplayedNewFileDoesNotRequestTruncate) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    config.set_num_meta(1);
    config.mock_meta().set_time_granularity(1_s);
    auto cluster = this->createMockCluster(config);
    auto &meta = cluster.meta().getOperator();
    const auto owner = UserInfo(Uid(42), Gid(42), String());
    const auto client = cluster.mgmtdClient()->getOneActiveClient();
    const auto clientTime = UtcTime::fromMicroseconds(1'234'567'891);
    auto directory = co_await meta.mkdirs({SUPER_USER, "replay-parent", p777, false});
    CO_ASSERT_OK(directory);

    for (int pathKind = 0; pathKind < 3; ++pathKind) {
      for (int access : {O_RDONLY, O_WRONLY}) {
        const auto permission = access == O_RDONLY ? Permission(0000) : Permission(0444);
        for (bool exclusive : {false, true}) {
          const auto name = fmt::format("file-{}-{}-{}", pathKind, access, exclusive);
          PathAt path(directory->stat.id, name);
          if (pathKind == 1) path = PathAt(Path("replay-parent") / name);
          if (pathKind == 2) path = PathAt(Path("/replay-parent") / name);
          const auto session = access == O_RDONLY ? std::nullopt : std::optional(SessionInfo(client, Uuid::random()));
          CreateReq req(owner, path, session, access | O_CREAT | (exclusive ? O_EXCL : O_TRUNC), permission);
          req.client = client;
          req.clientTime = clientTime;
          // Creation grants the requested access even when the new mode would
          // reject a subsequent open. A retry keeps that logical request intact.
          auto created = co_await meta.create(req);
          CO_ASSERT_OK(created);
          CO_ASSERT_EQ(created->stat.acl.uid, owner.uid);
          CO_ASSERT_EQ(created->stat.acl.perm, permission);
          CO_ASSERT_EQ(created->stat.atime, clientTime);
          CO_ASSERT_EQ(created->stat.mtime, clientTime);
          CO_ASSERT_EQ(created->stat.ctime, clientTime);
          CO_ASSERT_FALSE(created->needTruncate);
          const auto inode = created->stat.id;
          const auto length = VersionedLength{4096, created->stat.asFile().truncateVer};
          auto synced = co_await meta.sync({SUPER_USER, inode, true, {}, {}, false, length});
          CO_ASSERT_OK(synced);
          CO_ASSERT_EQ(synced->stat.asFile().getVersionedLength(), length);
          std::vector<FileSession> originalSessions;
          READ_ONLY_TRANSACTION({
            auto persisted = co_await FileSession::list(*txn, inode, false);
            CO_ASSERT_OK(persisted);
            CO_ASSERT_EQ(persisted->size(), session ? 1 : 0);
            originalSessions = std::move(*persisted);
          });

          // Keep the original path, UUID, flags and session across the RPC.
          // Server-side resolution of a previous attempt must not affect replay.
          auto replay = co_await meta.create(req);
          CO_ASSERT_OK(replay);
          CO_ASSERT_FALSE(replay->needTruncate);
          CO_ASSERT_EQ(replay->stat.id, inode);
          CO_ASSERT_EQ(replay->stat.asFile().getVersionedLength(), length);
          CO_ASSERT_EQ(replay->stat.atime, synced->stat.atime);
          CO_ASSERT_EQ(replay->stat.mtime, synced->stat.mtime);
          CO_ASSERT_EQ(replay->stat.ctime, synced->stat.ctime);

          // Different logical requests get fresh UUIDs and retain normal open
          // semantics: exclusivity fails, and removing O_EXCL checks the ACL.
          for (bool freshExclusive : {true, false}) {
            auto fresh = req;
            fresh.uuid = Uuid::random();
            fresh.flags = OpenFlags(access | O_CREAT | (freshExclusive ? O_EXCL : O_TRUNC));
            if (fresh.session) fresh.session->session = Uuid::random();
            CO_ASSERT_ERROR(co_await meta.create(fresh), freshExclusive ? MetaCode::kExists : MetaCode::kNoPermission);
          }
          auto stored = co_await meta.stat({SUPER_USER, inode, AtFlags()});
          CO_ASSERT_OK(stored);
          CO_ASSERT_EQ(stored->stat.acl.perm, permission);
          CO_ASSERT_EQ(stored->stat.asFile().getVersionedLength(), length);
          CO_ASSERT_EQ(stored->stat.atime, synced->stat.atime);
          CO_ASSERT_EQ(stored->stat.mtime, synced->stat.mtime);
          CO_ASSERT_EQ(stored->stat.ctime, synced->stat.ctime);
          READ_ONLY_TRANSACTION({
            auto persisted = co_await FileSession::list(*txn, inode, false);
            CO_ASSERT_OK(persisted);
            CO_ASSERT_EQ(persisted->size(), originalSessions.size());
            if (session) CO_ASSERT_TRUE(serde::equals(persisted->front(), originalSessions.front()));
          });
        }
      }
    }
  }());
}

TYPED_TEST(TestBatchCreateReplay, OnlyNewEntriesAdvanceParentTimes) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    config.set_num_meta(1);
    config.mock_meta().set_dir_time_granularity(1_h);
    auto cluster = this->createMockCluster(config);
    auto &meta = cluster.meta().getOperator();
    auto &store = cluster.meta().getStore();
    auto directory = co_await meta.mkdirs({SUPER_USER, "batch-time-parent", p755, false});
    CO_ASSERT_OK(directory);
    const auto parent = directory->stat.id;
    const auto past = UtcTime::fromMicroseconds(1'000'000);
    auto aged = co_await meta.setAttr(SetAttrReq::utimes(SUPER_USER, parent, AtFlags(), {}, past));
    CO_ASSERT_OK(aged);

    BatchedOp::Waiter<CreateReq, CreateRsp> first({SUPER_USER, PathAt(parent, "first"), {}, O_RDONLY, p644});
    BatchedOp::Waiter<CreateReq, CreateRsp> second({SUPER_USER, PathAt(parent, "second"), {}, O_RDONLY, p644});
    BatchedOp original(store, parent);
    original.add(first);
    original.add(second);
    auto txn = this->kvEngine()->createReadWriteTransaction();
    const auto before = UtcClock::now();
    auto created = co_await original.run(*txn);
    CO_ASSERT_OK(created);
    CO_ASSERT_OK(co_await txn->commit());
    auto changed = co_await meta.stat({SUPER_USER, parent, AtFlags()});
    CO_ASSERT_OK(changed);
    CO_ASSERT_GE(changed->stat.mtime, before);
    CO_ASSERT_GT(changed->stat.ctime, aged->stat.ctime);
    CO_ASSERT_TRUE(first.result.has_value());
    CO_ASSERT_TRUE(second.result.has_value());
    CO_ASSERT_OK(*first.result);
    CO_ASSERT_OK(*second.result);
    const auto firstId = first.result->value().stat.id;
    const auto secondId = second.result->value().stat.id;

    auto expectNoParentChange = [&](BatchedOp &batch) -> CoTask<void> {
      // Make the parent due again; otherwise the throttle could conceal an
      // incorrect extra touch from a replay or an existing-name open.
      auto aged = co_await meta.setAttr(SetAttrReq::utimes(SUPER_USER, parent, AtFlags(), {}, past));
      CO_ASSERT_OK(aged);
      const Void request;
      OperationDriver driver(batch, request);
      CO_ASSERT_OK(co_await driver.run(this->kvEngine()->createReadWriteTransaction(), {}, false));
      auto unchanged = co_await meta.stat({SUPER_USER, parent, AtFlags()});
      CO_ASSERT_OK(unchanged);
      CO_ASSERT_EQ(unchanged->stat.mtime, aged->stat.mtime);
      CO_ASSERT_EQ(unchanged->stat.ctime, aged->stat.ctime);
    };

    // The original transaction committed, but its acknowledgement was lost.
    // Reusing its waiters must not mistake retained audit state for a new entry.
    original.retry(Status(TransactionCode::kMaybeCommitted));
    co_await expectNoParentChange(original);
    CO_ASSERT_OK(first.getResult());
    CO_ASSERT_OK(second.getResult());
    CO_ASSERT_EQ(first.getResult()->stat.id, firstId);
    CO_ASSERT_EQ(second.getResult()->stat.id, secondId);

    for (bool replay : {true, false}) {
      auto firstReq = first.req;
      auto secondReq = second.req;
      if (!replay) {
        firstReq.uuid = Uuid::random();
        secondReq.uuid = Uuid::random();
      }
      BatchedOp::Waiter<CreateReq, CreateRsp> firstOpen(firstReq), secondOpen(secondReq);
      BatchedOp next(store, parent);
      next.add(firstOpen);
      next.add(secondOpen);
      co_await expectNoParentChange(next);
      CO_ASSERT_OK(firstOpen.getResult());
      CO_ASSERT_OK(secondOpen.getResult());
      CO_ASSERT_EQ(firstOpen.getResult()->stat.id, firstId);
      CO_ASSERT_EQ(secondOpen.getResult()->stat.id, secondId);
    }
  }());
}

TYPED_TEST(TestBatchCreateReplay, ReplayInvalidatesTruncateProofOnlyForWritableCreation) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    config.set_num_meta(1);
    config.mock_meta().set_otrunc_completion_hint(true);
    auto cluster = this->createMockCluster(config);
    auto &meta = cluster.meta().getOperator();
    auto directory = co_await meta.mkdirs({SUPER_USER, "token-parent", p755, false});
    CO_ASSERT_OK(directory);
    auto newSession = [&] { return SessionInfo(cluster.mgmtdClient()->getOneActiveClient(), Uuid::random()); };

    for (bool multiComponent : {false, true}) {
      for (bool writable : {false, true}) {
        const auto name = fmt::format("file-{}-{}", multiComponent, writable);
        const auto path = multiComponent ? PathAt(Path("token-parent") / name) : PathAt(directory->stat.id, name);
        const auto originalSession = writable ? std::optional(newSession()) : std::nullopt;
        CreateReq original(SUPER_USER, path, originalSession, (writable ? O_RDWR : O_RDONLY) | O_CREAT | O_EXCL, p644);
        if (originalSession) original.client = originalSession->client;
        auto created = co_await meta.create(original);
        CO_ASSERT_OK(created);
        const auto inode = created->stat.id;
        const auto length = VersionedLength{4096, created->stat.asFile().truncateVer};
        CO_ASSERT_OK(co_await meta.sync({SUPER_USER, inode, true, {}, {}, false, length}));
        if (originalSession) {
          CO_ASSERT_OK(co_await meta.close({SUPER_USER, inode, originalSession, false, {}, {}}));
        }

        const auto writer = newSession();
        OpenReq truncate(SUPER_USER, inode, writer, O_RDWR | O_TRUNC);
        truncate.client = writer.client;
        auto opened = co_await meta.open(truncate);
        CO_ASSERT_OK(opened);
        CO_ASSERT_TRUE(opened->exclusiveWriteToken.has_value());

        // A delayed writable create replay invalidates this newer proof without opening
        // another session. A read-only replay must leave the unrelated writer's proof intact.
        auto replay = co_await meta.create(original);
        CO_ASSERT_OK(replay);
        CO_ASSERT_FALSE(replay->needTruncate);
        CO_ASSERT_FALSE(replay->exclusiveWriteToken.has_value());
        CO_ASSERT_EQ(replay->stat.id, inode);
        CO_ASSERT_EQ(replay->stat.asFile().getVersionedLength(), length);
        auto stored = co_await meta.stat({SUPER_USER, inode, AtFlags()});
        CO_ASSERT_OK(stored);
        CO_ASSERT_EQ(stored->stat.asFile().getVersionedLength(), length);
        if (writable) {
          CO_ASSERT_FALSE(stored->stat.asFile().exclusiveWriteToken.has_value());
        } else {
          CO_ASSERT_EQ(stored->stat.asFile().exclusiveWriteToken, opened->exclusiveWriteToken);
        }
        READ_ONLY_TRANSACTION({
          auto sessions = co_await FileSession::list(*txn, inode, false);
          CO_ASSERT_OK(sessions);
          CO_ASSERT_EQ(sessions->size(), 1);
          CO_ASSERT_EQ(sessions->front().sessionId, writer.session);
          CO_ASSERT_EQ(sessions->front().clientId, writer.client);
        });
      }
    }
  }());
}

TYPED_TEST(TestBatchCreateReplay, ReplayHonorsChangedWriteRestrictions) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    config.set_num_meta(1);
    config.mock_meta().set_otrunc_completion_hint(true);
    config.mock_meta().set_test_random_layout_version(false);
    auto cluster = this->createMockCluster(config);
    auto &meta = cluster.meta().getOperator();
    auto directory = co_await meta.mkdirs({SUPER_USER, "restriction-parent", p755, false});
    CO_ASSERT_OK(directory);
    const auto parent = directory->stat.id;
    auto newSession = [&] { return SessionInfo(cluster.mgmtdClient()->getOneActiveClient(), Uuid::random()); };

    for (bool immutable : {true, false}) {
      const auto name = immutable ? "immutable-file" : "migrating-file";
      const auto originalSession = newSession();
      CreateReq original(SUPER_USER, PathAt(parent, name), originalSession, O_RDWR | O_CREAT | O_EXCL, p644);
      original.client = originalSession.client;
      auto created = co_await meta.create(original);
      CO_ASSERT_OK(created);
      const auto inode = created->stat.id;
      CO_ASSERT_OK(co_await meta.close({SUPER_USER, inode, originalSession, false, {}, {}}));

      std::optional<SessionInfo> writer;
      std::optional<Uuid> token;
      if (immutable) {
        writer = newSession();
        OpenReq truncate(SUPER_USER, inode, writer, O_RDWR | O_TRUNC);
        truncate.client = writer->client;
        auto opened = co_await meta.open(truncate);
        CO_ASSERT_OK(opened);
        token = opened->exclusiveWriteToken;
        CO_ASSERT_TRUE(token.has_value());
        CO_ASSERT_OK(co_await meta.setAttr(SetAttrReq::setIFlags(SUPER_USER, inode, IFlags(FS_IMMUTABLE_FL))));
      } else {
        // Migration starts only after the original writer has closed; use its
        // real transition instead of constructing a file with impossible sessions.
        const auto layout = Layout::newEmpty(flat::ChainTableId(1), 512 << 10, 4);
        CO_ASSERT_OK(co_await meta.startMigration({SUPER_USER, inode, layout}));
      }

      for (int pathKind = 0; pathKind < 3; ++pathKind) {
        auto replay = original;
        if (pathKind == 1) replay.path = PathAt(Path("restriction-parent") / name);
        if (pathKind == 2) replay.path = PathAt(Path("/restriction-parent") / name);
        CO_ASSERT_ERROR(co_await meta.create(replay), MetaCode::kNoPermission);

        // A separate logical read remains allowed and must not recreate the
        // closed writer's session. It uses its own UUID and unchanged flags.
        CreateReq readRequest(SUPER_USER, replay.path, {}, O_RDONLY | O_CREAT, p644);
        auto read = co_await meta.create(readRequest);
        CO_ASSERT_OK(read);
        CO_ASSERT_EQ(read->stat.id, inode);
        CO_ASSERT_FALSE(read->needTruncate);
        CO_ASSERT_FALSE(read->exclusiveWriteToken.has_value());
        auto stored = co_await meta.stat({SUPER_USER, inode, AtFlags()});
        CO_ASSERT_OK(stored);
        CO_ASSERT_EQ(stored->stat.asFile().exclusiveWriteToken, token);
        if (immutable) {
          CO_ASSERT_TRUE(stored->stat.acl.iflags & FS_IMMUTABLE_FL);
        } else {
          CO_ASSERT_EQ(stored->stat.asFile().secondaryLayoutStatus, SecondaryLayoutStatus::MIGRATING);
        }
        READ_ONLY_TRANSACTION({
          auto sessions = co_await FileSession::list(*txn, inode, false);
          CO_ASSERT_OK(sessions);
          CO_ASSERT_EQ(sessions->size(), writer ? 1 : 0);
          if (writer) {
            CO_ASSERT_EQ(sessions->front().sessionId, writer->session);
            CO_ASSERT_EQ(sessions->front().clientId, writer->client);
          }
          auto originalStored = co_await FileSession::load(*txn, inode, originalSession.session);
          CO_ASSERT_OK(originalStored);
          CO_ASSERT_FALSE(originalStored->has_value());
        });
      }
    }
  }());
}

TYPED_TEST(TestBatchCreateReplay, MigrationWriteChecksAgreeAcrossCreatePaths) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    config.set_num_meta(1);
    config.mock_meta().set_test_random_layout_version(false);
    auto cluster = this->createMockCluster(config);
    auto &meta = cluster.meta().getOperator();
    auto directory = co_await meta.mkdirs({SUPER_USER, "migration-parent", p755, false});
    CO_ASSERT_OK(directory);
    const auto parent = directory->stat.id;
    auto newSession = [&] { return SessionInfo(cluster.mgmtdClient()->getOneActiveClient(), Uuid::random()); };
    const auto originalSession = newSession();
    CreateReq original(SUPER_USER, PathAt(parent, "file"), originalSession, O_RDWR | O_CREAT | O_EXCL, p644);
    original.client = originalSession.client;
    auto created = co_await meta.create(original);
    CO_ASSERT_OK(created);
    const auto inode = created->stat.id;
    const auto oldLayout = created->stat.asFile().layout;
    CO_ASSERT_EQ(created->stat.asFile().length, 0);
    CO_ASSERT_OK(co_await meta.close({SUPER_USER, inode, originalSession, false, {}, {}}));

    // An empty file needs no storage copy, but exercises the real metadata migration lifecycle.
    CO_ASSERT_OK(co_await meta.startMigration({SUPER_USER, inode, Layout::newEmpty(ChainTableId(1), 512 << 10, 4)}));
    auto migrating = co_await meta.stat({SUPER_USER, inode, AtFlags()});
    CO_ASSERT_OK(migrating);
    CO_ASSERT_EQ(migrating->stat.asFile().secondaryLayoutStatus, SecondaryLayoutStatus::MIGRATING);
    CO_ASSERT_TRUE(migrating->stat.asFile().secondaryLayout.has_value());
    const auto newLayout = *migrating->stat.asFile().secondaryLayout;
    CO_ASSERT_NE(newLayout.version, oldLayout.version);

    for (bool completed : {false, true}) {
      if (completed) {
        CO_ASSERT_OK(co_await meta.completeMigration({SUPER_USER, inode}));
        auto current = co_await meta.stat({SUPER_USER, inode, AtFlags()});
        CO_ASSERT_OK(current);
        CO_ASSERT_EQ(current->stat.asFile().secondaryLayoutStatus, SecondaryLayoutStatus::STALE);
        CO_ASSERT_EQ(current->stat.asFile().layout, newLayout);
        CO_ASSERT_TRUE(current->stat.asFile().secondaryLayout.has_value());
        CO_ASSERT_EQ(*current->stat.asFile().secondaryLayout, oldLayout);
      }
      for (int pathKind = 0; pathKind < 3; ++pathKind) {
        PathAt path(parent, "file");
        if (pathKind == 1) path = PathAt("migration-parent/file");
        if (pathKind == 2) path = PathAt("/migration-parent/file");
        auto request = original;
        request.path = path;
        auto replay = co_await meta.create(request);
        if (completed) {
          CO_ASSERT_OK(replay);
          CO_ASSERT_EQ(replay->stat.id, inode);
          CO_ASSERT_EQ(replay->stat.asFile().layout, newLayout);
          CO_ASSERT_FALSE(replay->needTruncate);
        } else {
          CO_ASSERT_ERROR(replay, MetaCode::kNoPermission);
        }
        READ_ONLY_TRANSACTION({
          auto sessions = co_await FileSession::list(*txn, inode, false);
          CO_ASSERT_OK(sessions);
          CO_ASSERT_TRUE(sessions->empty());
        });

        const auto writer = newSession();
        CreateReq fresh(SUPER_USER, path, writer, O_RDWR | O_CREAT, p644);
        fresh.client = writer.client;
        auto opened = co_await meta.create(fresh);
        if (completed) {
          CO_ASSERT_OK(opened);
          CO_ASSERT_EQ(opened->stat.id, inode);
          CO_ASSERT_EQ(opened->stat.asFile().layout, newLayout);
          CO_ASSERT_FALSE(opened->needTruncate);
        } else {
          CO_ASSERT_ERROR(opened, MetaCode::kNoPermission);
        }
        READ_ONLY_TRANSACTION({
          auto sessions = co_await FileSession::list(*txn, inode, false);
          CO_ASSERT_OK(sessions);
          CO_ASSERT_EQ(sessions->size(), completed ? 1 : 0);
          if (completed) {
            CO_ASSERT_EQ(sessions->front().sessionId, writer.session);
            CO_ASSERT_EQ(sessions->front().clientId, writer.client);
          }
        });
        if (completed) CO_ASSERT_OK(co_await meta.close({SUPER_USER, inode, writer, false, {}, {}}));
      }
    }
    READ_ONLY_TRANSACTION({
      auto sessions = co_await FileSession::list(*txn, inode, false);
      CO_ASSERT_OK(sessions);
      CO_ASSERT_TRUE(sessions->empty());
    });
  }());
}

TYPED_TEST(TestBatchCreateReplay, MaybeCommittedRetryPreservesNewFileResponse) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    config.set_num_meta(1);
    auto cluster = this->createMockCluster(config);
    auto &meta = cluster.meta().getOperator();
    const auto session = SessionInfo(cluster.mgmtdClient()->getOneActiveClient(), Uuid::random());
    CreateReq req(SUPER_USER, PathAt("maybe-committed"), session, O_RDWR | O_CREAT | O_TRUNC, p644);
    req.client = session.client;
    BatchedOp::Waiter<CreateReq, CreateRsp> waiter(req);
    BatchedOp batch(cluster.meta().getStore(), InodeId::root());
    batch.add(waiter);

    auto txn = this->kvEngine()->createReadWriteTransaction();
    auto result = co_await batch.run(*txn);
    CO_ASSERT_OK(result);
    CO_ASSERT_TRUE(waiter.result.has_value());
    CO_ASSERT_OK(*waiter.result);
    const auto inode = waiter.result->value().stat.id;
    const auto length = VersionedLength{8192, waiter.result->value().stat.asFile().truncateVer};
    CO_ASSERT_OK(co_await txn->commit());

    // Model a successful commit whose acknowledgement was lost: do not finish the first
    // attempt. Another writer can publish length before this operation retries its UUID.
    auto synced = co_await meta.sync({SUPER_USER, inode, true, {}, {}, false, length});
    CO_ASSERT_OK(synced);
    batch.retry(Status(TransactionCode::kMaybeCommitted));
    txn = this->kvEngine()->createReadWriteTransaction();
    result = co_await batch.run(*txn);
    CO_ASSERT_OK(result);
    CO_ASSERT_OK(co_await txn->commit());
    batch.finish(result);

    auto replay = waiter.getResult();
    CO_ASSERT_OK(replay);
    CO_ASSERT_FALSE(replay->needTruncate);
    CO_ASSERT_EQ(replay->stat.id, inode);
    CO_ASSERT_EQ(replay->stat.asFile().getVersionedLength(), length);
    auto stored = co_await meta.stat({SUPER_USER, inode, AtFlags()});
    CO_ASSERT_OK(stored);
    CO_ASSERT_EQ(stored->stat.asFile().getVersionedLength(), length);
    READ_ONLY_TRANSACTION({
      auto persisted = co_await FileSession::load(*txn, inode, session.session);
      CO_ASSERT_OK(persisted);
      CO_ASSERT_TRUE(persisted->has_value());
      CO_ASSERT_EQ(persisted->value().clientId, session.client);
    });
  }());
}

}  // namespace
}  // namespace hf3fs::meta::server
