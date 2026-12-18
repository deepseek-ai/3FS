#include <csignal>
#include <string_view>

#include "meta/components/ResultCache.h"
#include "tests/meta/MetaTestBase.h"
#include "tests/meta/UntrackedTestTransaction.h"

namespace hf3fs::meta::server {
namespace {
class TestProgressiveLayout : public MetaTestBase<mem::MemKV> {};

template <typename Req>
Req capable(Req req) {
  req.clientFeatures = kSupportedClientFeatures;
  return req;
}

TEST(ProgressiveInodeDeathTest, StoreRejectsUnresolvedAndInvalidSecondaryLayouts) {
  const auto previous = ::testing::FLAGS_gtest_death_test_style;
  ::testing::FLAGS_gtest_death_test_style = "threadsafe";
  auto rejected = [](int status) {
    // Inode::store logs DFATAL before returning kFoundBug: debug builds abort,
    // release builds return an error. Neither may accept the invalid inode.
    return ::testing::KilledBySignal(SIGABRT)(status) || ::testing::ExitedWithCode(77)(status);
  };
  for (bool secondary : {false, true}) {
    EXPECT_EXIT(
        {
          tests::UntrackedTestMemKVEngine engine;
          auto txn = engine.createReadWriteTransaction();
          auto layout = Layout::newChainList(65536, {flat::ChainId(1)});
          auto inode = Inode::newFile(InodeId(100), Acl::root(), layout, UtcTime::now());
          if (secondary) {
            inode.asFile().secondaryLayout = layout;
            inode.asFile().secondaryLayout->stripeQuotaChunks = 8;
            inode.asFile().secondaryLayout->stripeGrowthFactor = 1;
          } else {
            inode.asFile().layout.stripeQuotaChunks = inode.asFile().layout.stripeGrowthFactor = 255;
          }
          // This child expects Inode::store's DFATAL. Bypass the process-wide
          // crash reporter so a failure while unwinding cannot change SIGABRT.
          if (std::signal(SIGABRT, SIG_DFL) == SIG_ERR) _exit(1);
          auto result = folly::coro::blockingWait(inode.store(*txn));
          _exit(result.hasError() && result.error().code() == MetaCode::kFoundBug &&
                        result.error().message().find("invalid layout") != std::string_view::npos
                    ? 77
                    : 0);
        },
        rejected,
        "");  // CI routes DFATAL to the test log file; the return path checks the exact error.
  }
  ::testing::FLAGS_gtest_death_test_style = previous;
}

TEST_F(TestProgressiveLayout, DirectoryPolicyAndLegacyClients) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config cfg;
    cfg.set_num_meta(1);
    // ResultCache only admits requests whose batch queried storage length.
    cfg.mock_meta().set_ingore_length_hint(true);
    auto cluster = createMockCluster(cfg);
    auto &meta = cluster.meta().getOperator();
    auto &cache = cluster.meta().getStore().getResultCache();
    auto legacy = co_await meta.create({SUPER_USER, "legacy", {}, O_RDONLY, p644});
    CO_ASSERT_OK(legacy);
    auto policy = Layout::newEmpty(ChainTableId(1), 512 * 1024, 200);
    policy.stripeQuotaChunks = 8;
    policy.stripeGrowthFactor = 4;
    CO_ASSERT_OK(co_await meta.mkdirs({SUPER_USER, "progressive", p755, false}));
    auto setPolicy = SetAttrReq::setLayout(SUPER_USER, "progressive", AtFlags{}, policy);
    CO_ASSERT_OK(co_await meta.setAttr(setPolicy));
    auto directory = co_await meta.stat({SUPER_USER, "progressive", AtFlags{}});
    CO_ASSERT_OK(directory);
    CO_ASSERT_OK(co_await meta.batchStat({SUPER_USER, {directory->stat.id, legacy->stat.id}}));
    CO_ASSERT_OK(co_await meta.batchStatByPath({SUPER_USER, {PathAt("progressive"), PathAt("legacy")}, AtFlags{}}));
    // Root readdirplus may include a progressive directory template and legacy files.
    CO_ASSERT_OK(co_await meta.list({SUPER_USER, "/", "", 100, true}));
    auto child = co_await meta.mkdirs({SUPER_USER, "progressive/child", p755, false});
    CO_ASSERT_OK(child);
    CO_ASSERT_EQ(child->stat.asDirectory().layout, policy);
    CO_ASSERT_OK(co_await meta.rename({SUPER_USER, "progressive/child", "progressive/renamed"}));
    CO_ASSERT_OK(co_await meta.list({SUPER_USER, "progressive", "", 100, true}));
    CO_ASSERT_ERROR(co_await meta.create({SUPER_USER, "progressive/denied", {}, O_RDONLY, p644}),
                    StatusCode::kNotSupported);
    CO_ASSERT_ERROR(co_await meta.stat(capable(StatReq{SUPER_USER, "progressive/denied", AtFlags{}})),
                    MetaCode::kNotFound);
    auto request = capable(CreateReq{SUPER_USER, "progressive/file", {}, O_RDONLY, p644, {}, true});
    auto created = co_await meta.create(request);
    CO_ASSERT_OK(created);
    auto id = created->stat.id;
    CO_ASSERT_EQ(created->stat.asFile().layout.stripeQuotaChunks, 8);
    CO_ASSERT_EQ(created->stat.asFile().dynStripe, 1);
    CO_ASSERT_ERROR(co_await meta.open({SUPER_USER, PathAt(id), {}, O_RDONLY}), StatusCode::kNotSupported);
    CO_ASSERT_ERROR(co_await meta.stat({SUPER_USER, PathAt(id), AtFlags{}}), StatusCode::kNotSupported);
    CO_ASSERT_ERROR(co_await meta.batchStat({SUPER_USER, {directory->stat.id, legacy->stat.id, id}}),
                    StatusCode::kNotSupported);
    CO_ASSERT_ERROR(
        co_await meta.batchStatByPath({SUPER_USER, {PathAt("progressive"), PathAt("legacy"), PathAt(id)}, AtFlags{}}),
        StatusCode::kNotSupported);
    CO_ASSERT_ERROR(co_await meta.list({SUPER_USER, "progressive", "", 100, true}), StatusCode::kNotSupported);
    CO_ASSERT_OK(co_await meta.list({SUPER_USER, "progressive", "", 100, false}));
    auto session = MetaTestHelper::randomSession();
    CO_ASSERT_ERROR(co_await meta.open({SUPER_USER, PathAt(id), session, O_WRONLY}), StatusCode::kNotSupported);
    CO_ASSERT_SESSION_CNTS(0);
    auto extend = capable(SetAttrReq::extendStripe(SUPER_USER, id, 5));
    auto extended = co_await meta.setAttr(extend);
    CO_ASSERT_OK(extended);
    CO_ASSERT_EQ(extended->stat.asFile().dynStripe, 16);
    auto writeOpen = capable(OpenReq{SUPER_USER, PathAt(id), session, O_WRONLY});
    // Keep cache identity explicit and identical to the write-session owner.
    writeOpen.client = session.client;
    writeOpen.dynStripe = true;
    CO_ASSERT_OK(co_await meta.open(writeOpen));
    CO_ASSERT_SESSION_CNTS(1);
    auto sync = capable(SyncReq{SUPER_USER, id, true, {}, {}});
    sync.client = session.client;
    const ResultCache::Key syncKey{sync.client.uuid, sync.uuid, ResultCache::Method::Sync, id, sync.user.uid};
    CO_ASSERT_FALSE(cache.get(syncKey));
    CO_ASSERT_OK(co_await meta.sync(sync));
    CO_ASSERT_TRUE(cache.get(syncKey));
    // Replay exactly the cached request with only its feature mask changed.
    sync.clientFeatures = 0;
    CO_ASSERT_ERROR(co_await meta.sync(sync), StatusCode::kNotSupported);

    auto close = capable(CloseReq{SUPER_USER, id, session, true, {}, {}});
    close.client = session.client;
    const ResultCache::Key closeKey{close.client.uuid, close.uuid, ResultCache::Method::Close, id, close.user.uid};
    CO_ASSERT_FALSE(cache.get(closeKey));
    CO_ASSERT_OK(co_await meta.close(close));
    CO_ASSERT_SESSION_CNTS(0);
    CO_ASSERT_TRUE(cache.get(closeKey));
    close.clientFeatures = 0;
    CO_ASSERT_ERROR(co_await meta.close(close), StatusCode::kNotSupported);
    CO_ASSERT_OK(co_await meta.open(capable(OpenReq{SUPER_USER, PathAt(id), {}, O_RDONLY})));
    CO_ASSERT_OK(co_await meta.open({SUPER_USER, "legacy", {}, O_RDONLY}));
  }());
}

TEST_F(TestProgressiveLayout, GlobalDefaultAndExplicitOverride) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config cfg;
    cfg.mock_meta().set_progressive_stripe_default({8, 4});
    auto cluster = createMockCluster(cfg);
    auto &meta = cluster.meta().getOperator();
    CO_ASSERT_ERROR(co_await meta.create({SUPER_USER, "denied", {}, O_RDONLY, p644}), StatusCode::kNotSupported);
    CO_ASSERT_ERROR(co_await meta.stat({SUPER_USER, "denied", AtFlags{}}), MetaCode::kNotFound);
    auto created = co_await meta.create(capable(CreateReq{SUPER_USER, "default", {}, O_RDONLY, p644}));
    CO_ASSERT_OK(created);
    CO_ASSERT_EQ(created->stat.asFile().layout.stripeQuotaChunks, 8);
    auto policy = Layout::newEmpty(ChainTableId(1), 512 * 1024, 200);
    policy.stripeQuotaChunks = 2;
    policy.stripeGrowthFactor = 3;
    CO_ASSERT_OK(co_await meta.mkdirs(capable(MkdirsReq{SUPER_USER, "custom", p755, false, policy})));
    auto custom = co_await meta.create(capable(CreateReq{SUPER_USER, "custom/file", {}, O_RDONLY, p644}));
    CO_ASSERT_OK(custom);
    CO_ASSERT_EQ(custom->stat.asFile().layout.stripeQuotaChunks, 2);
    CO_ASSERT_EQ(custom->stat.asFile().layout.stripeGrowthFactor, 3);
    cfg.mock_meta().set_progressive_stripe_default({0, 0});
    auto existing = co_await meta.stat(capable(StatReq{SUPER_USER, "default", AtFlags{}}));
    CO_ASSERT_OK(existing);
    CO_ASSERT_EQ(existing->stat.asFile().layout.stripeQuotaChunks, 8);
    auto legacy = co_await meta.create({SUPER_USER, "legacy-after-disable", {}, O_RDONLY, p644});
    CO_ASSERT_OK(legacy);
    CO_ASSERT_EQ(legacy->stat.asFile().layout.stripeQuotaChunks, 0);
  }());
}
TEST_F(TestProgressiveLayout, ForcedDisableIsInheritedAndAllowsLegacyClients) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config cfg;
    cfg.mock_meta().set_progressive_stripe_default({8, 4});
    auto cluster = createMockCluster(cfg);
    auto &meta = cluster.meta().getOperator();
    auto policy = Layout::newEmpty(ChainTableId(1), 512 * 1024, 200);
    policy.stripeQuotaChunks = policy.stripeGrowthFactor = 255;
    CO_ASSERT_OK(co_await meta.mkdirs({SUPER_USER, "legacy", p755, false, policy}));
    auto dir = co_await meta.stat({SUPER_USER, "legacy", AtFlags{}});
    CO_ASSERT_OK(dir);
    CO_ASSERT_TRUE(dir->stat.asDirectory().layout.progressiveStripeDisabled());
    CO_ASSERT_OK(co_await meta.mkdirs({SUPER_USER, "legacy/child", p755, false}));
    auto child = co_await meta.stat({SUPER_USER, "legacy/child", AtFlags{}});
    CO_ASSERT_OK(child);
    CO_ASSERT_TRUE(child->stat.asDirectory().layout.progressiveStripeDisabled());
    auto file = co_await meta.create({SUPER_USER, "legacy/child/file", {}, O_RDONLY, p644});
    CO_ASSERT_OK(file);
    CO_ASSERT_EQ(file->stat.asFile().layout.stripeQuotaChunks, 0);
    CO_ASSERT_EQ(file->stat.asFile().layout.stripeGrowthFactor, 0);
    CO_ASSERT_OK(co_await meta.open({SUPER_USER, PathAt(file->stat.id), {}, O_RDONLY}));
    auto inherited = policy;
    inherited.stripeQuotaChunks = inherited.stripeGrowthFactor = 0;
    CO_ASSERT_OK(co_await meta.setAttr(SetAttrReq::setLayout(SUPER_USER, "legacy/child", AtFlags{}, inherited)));
    CO_ASSERT_ERROR(co_await meta.create({SUPER_USER, "legacy/child/new", {}, O_RDONLY, p644}),
                    StatusCode::kNotSupported);
    auto progressive = co_await meta.create(capable(CreateReq{SUPER_USER, "legacy/child/new", {}, O_RDONLY, p644}));
    CO_ASSERT_OK(progressive);
    CO_ASSERT_EQ(progressive->stat.asFile().layout.stripeQuotaChunks, 8);
    CO_ASSERT_OK(co_await meta.stat({SUPER_USER, "legacy/child/file", AtFlags{}}));
    auto invalid = policy;
    invalid.stripeGrowthFactor = 4;
    CO_ASSERT_ERROR(co_await meta.setAttr(capable(SetAttrReq::setLayout(SUPER_USER, "legacy", AtFlags{}, invalid))),
                    MetaCode::kInvalidFileLayout);
    auto blobReq = MkdirsReq{SUPER_USER, "legacy/blob", p755, false};
    blobReq.blobDir = true;
    auto blob = co_await meta.mkdirs(blobReq);
    CO_ASSERT_OK(blob);
    CO_ASSERT_EQ(blob->stat.asDirectory().layout.stripeQuotaChunks, 0);
    CO_ASSERT_EQ(blob->stat.asDirectory().layout.stripeGrowthFactor, 0);
  }());
}

TEST_F(TestProgressiveLayout, BlobDirectoriesDropInheritedProgressivePolicy) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config cfg;
    cfg.mock_meta().set_progressive_stripe_default({8, 4});
    auto cluster = createMockCluster(cfg);
    auto &meta = cluster.meta().getOperator();
    auto policy = Layout::newEmpty(ChainTableId(1), 65536, 4);
    policy.stripeQuotaChunks = 8;
    policy.stripeGrowthFactor = 4;
    CO_ASSERT_OK(co_await meta.mkdirs(capable(MkdirsReq{SUPER_USER, "parent", p755, false, policy})));

    // A blob-only leaf does not need progressive support, even beneath a
    // progressive directory. Preserve placement fields but clear both Q and G.
    auto request = MkdirsReq{SUPER_USER, "parent/blob", p755, false, {}, true};
    auto blob = co_await meta.mkdirs(request);
    CO_ASSERT_OK(blob);
    const auto &actual = blob->stat.asDirectory().layout;
    CO_ASSERT_TRUE(blob->stat.asDirectory().isBlobDir());
    CO_ASSERT_EQ(actual.tableId, policy.tableId);
    CO_ASSERT_EQ(actual.chunkSize, policy.chunkSize);
    CO_ASSERT_EQ(actual.stripeSize, policy.stripeSize);
    CO_ASSERT_NE(actual.tableVersion, ChainTableVersion(0));
    CO_ASSERT_FALSE(actual.empty());
    CO_ASSERT_EQ(actual.stripeQuotaChunks, 0);
    CO_ASSERT_EQ(actual.stripeGrowthFactor, 0);
    CO_ASSERT_OK(co_await meta.stat({SUPER_USER, "parent/blob", AtFlags{}}));
    CO_ASSERT_OK(co_await meta.mkdirs(request));  // idempotent retry returns the same legacy layout

    auto normal = co_await meta.mkdirs(capable(MkdirsReq{SUPER_USER, "parent/normal", p755, false}));
    CO_ASSERT_OK(normal);
    CO_ASSERT_EQ(normal->stat.asDirectory().layout.stripeQuotaChunks, 8);
    CO_ASSERT_EQ(normal->stat.asDirectory().layout.stripeGrowthFactor, 4);
    auto parent = co_await meta.stat(capable(StatReq{SUPER_USER, "parent", AtFlags{}}));
    CO_ASSERT_OK(parent);
    CO_ASSERT_EQ(parent->stat.asDirectory().layout, policy);

    // Explicitly requesting a progressive blob data layout is still invalid;
    // only inherited policy is dropped. An explicit legacy placement is honored.
    CO_ASSERT_ERROR(
        co_await meta.mkdirs(capable(MkdirsReq{SUPER_USER, "parent/explicit-progressive", p755, false, policy, true})),
        StatusCode::kNotSupported);
    auto explicitLayout = Layout::newChainList(ChainTableId(1), ChainTableVersion(1), 131072, {1, 2});
    auto explicitBlob = co_await meta.mkdirs({SUPER_USER, "parent/explicit-legacy", p755, false, explicitLayout, true});
    CO_ASSERT_OK(explicitBlob);
    CO_ASSERT_EQ(explicitBlob->stat.asDirectory().layout, explicitLayout);

    // A zero directory template with a progressive filesystem default also
    // creates a legacy blob layout, without applying the regular-file fallback.
    auto defaultBlob = co_await meta.mkdirs({SUPER_USER, "default-blob", p755, false, {}, true});
    CO_ASSERT_OK(defaultBlob);
    CO_ASSERT_EQ(defaultBlob->stat.asDirectory().layout.stripeQuotaChunks, 0);
    CO_ASSERT_EQ(defaultBlob->stat.asDirectory().layout.stripeGrowthFactor, 0);
  }());
}

TEST_F(TestProgressiveLayout, RecursiveBlobCreationPreservesOrdinaryDirectoryPolicy) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config cfg;
    auto cluster = createMockCluster(cfg);
    auto &meta = cluster.meta().getOperator();
    auto policy = Layout::newEmpty(ChainTableId(1), 65536, 4);
    policy.stripeQuotaChunks = 8;
    policy.stripeGrowthFactor = 4;
    CO_ASSERT_OK(co_await meta.mkdirs(capable(MkdirsReq{SUPER_USER, "parent", p755, false, policy})));
    auto blob = co_await meta.mkdirs({SUPER_USER, "parent/a/b/blob", p755, true, {}, true});
    CO_ASSERT_OK(blob);
    CO_ASSERT_TRUE(blob->stat.asDirectory().isBlobDir());
    CO_ASSERT_EQ(blob->stat.asDirectory().layout.stripeQuotaChunks, 0);
    CO_ASSERT_EQ(blob->stat.asDirectory().layout.stripeGrowthFactor, 0);
    for (const auto *path : {"parent/a", "parent/a/b"}) {
      auto dir = co_await meta.stat({SUPER_USER, path, AtFlags{}});
      CO_ASSERT_OK(dir);
      CO_ASSERT_FALSE(dir->stat.asDirectory().isBlobDir());
      CO_ASSERT_EQ(dir->stat.asDirectory().layout, policy);
    }
  }());
}

TEST_F(TestProgressiveLayout, IoTestHelpersUseProgressiveAuthorization) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config cfg;
    auto cluster = createMockCluster(cfg);
    auto &meta = cluster.meta().getOperator();
    auto &storage = cluster.meta().getStorageClient();
    auto policy = Layout::newEmpty(ChainTableId(1), 1024, 16);
    policy.stripeQuotaChunks = 8;
    policy.stripeGrowthFactor = 4;
    auto created =
        co_await meta.create(capable(CreateReq{SUPER_USER, "helper-write", {}, O_RDONLY, p644, policy, true}));
    CO_ASSERT_OK(created);
    Inode inode(created->stat);
    co_await randomWrite(meta, storage, inode, 0, 1025);
    auto small = co_await meta.stat(capable(StatReq{SUPER_USER, PathAt(inode.id), AtFlags{}}));
    CO_ASSERT_OK(small);
    CO_ASSERT_EQ(small->stat.asFile().dynStripe, 1);  // two chunks still fit the first Q=8 grant
    co_await randomWrite(meta, storage, inode, 32 * 1024 + 17, 29);
    auto jumped = co_await meta.stat(capable(StatReq{SUPER_USER, PathAt(inode.id), AtFlags{}}));
    CO_ASSERT_OK(jumped);
    CO_ASSERT_EQ(jumped->stat.asFile().dynStripe, 16);

    auto other =
        co_await meta.create(capable(CreateReq{SUPER_USER, "helper-truncate", {}, O_RDONLY, p644, policy, true}));
    CO_ASSERT_OK(other);
    Inode truncated(other->stat);
    co_await truncate(meta, storage, truncated, 2048);
    auto result = co_await meta.stat(capable(StatReq{SUPER_USER, PathAt(truncated.id), AtFlags{}}));
    CO_ASSERT_OK(result);
    CO_ASSERT_EQ(result->stat.asFile().dynStripe, 1);
    CO_ASSERT_EQ(result->stat.asFile().length, 2048);
  }());
}

TEST_F(TestProgressiveLayout, ExtendStripeRejectsCorruptPersistedGrowthBeforeMutation) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config cfg;
    auto cluster = createMockCluster(cfg);
    auto &meta = cluster.meta().getOperator();
    auto policy = Layout::newEmpty(ChainTableId(1), 65536, 16);
    policy.stripeQuotaChunks = 8;
    policy.stripeGrowthFactor = 4;
    auto created =
        co_await meta.create(capable(CreateReq{SUPER_USER, "corrupt-growth", {}, O_RDONLY, p644, policy, true}));
    CO_ASSERT_OK(created);
    for (uint8_t growth : {0, 1}) {
      Inode corrupted(created->stat);
      corrupted.asFile().layout.stripeGrowthFactor = growth;
      // Simulate invalid persisted bytes bypassing the normal store validation.
      auto txn = kvEngine()->createReadWriteTransaction();
      CO_ASSERT_OK(co_await txn->set(corrupted.packKey(), serde::serialize(corrupted.data())));
      CO_ASSERT_OK(co_await txn->commit());
      CO_ASSERT_ERROR(co_await meta.setAttr(capable(SetAttrReq::extendStripe(SUPER_USER, corrupted.id, 4))),
                      MetaCode::kInvalidFileLayout);
      auto read = kvEngine()->createReadonlyTransaction();
      auto persisted = co_await Inode::snapshotLoad(*read, corrupted.id);
      CO_ASSERT_OK(persisted);
      CO_ASSERT_TRUE(persisted->has_value());
      CO_ASSERT_EQ(persisted->value().asFile().dynStripe, 1);
      CO_ASSERT_EQ(persisted->value().asFile().layout.stripeGrowthFactor, growth);
    }
  }());
}

TEST_F(TestProgressiveLayout, MigrationRequiresSecondaryLayoutCapability) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config cfg;
    auto cluster = createMockCluster(cfg);
    auto &meta = cluster.meta().getOperator();
    auto file = co_await meta.create({SUPER_USER, "migrate", {}, O_RDONLY, p644, {}, true});
    CO_ASSERT_OK(file);
    auto id = file->stat.id;
    auto target = Layout::newEmpty(ChainTableId(1), 512 * 1024, 200);
    target.stripeQuotaChunks = 8;
    target.stripeGrowthFactor = 4;
    CO_ASSERT_ERROR(co_await meta.startMigration({SUPER_USER, id, target}), StatusCode::kNotSupported);
    CO_ASSERT_OK(co_await meta.stat({SUPER_USER, PathAt(id), AtFlags{}}));
    CO_ASSERT_OK(co_await meta.startMigration(capable(StartMigrationReq{SUPER_USER, id, target})));
    CO_ASSERT_ERROR(co_await meta.stat({SUPER_USER, PathAt(id), AtFlags{}}), StatusCode::kNotSupported);
    CO_ASSERT_ERROR(co_await meta.completeMigration({SUPER_USER, id}), StatusCode::kNotSupported);
    CO_ASSERT_OK(co_await meta.completeMigration(capable(CompleteMigrationReq{SUPER_USER, id})));
    auto migrated = co_await meta.stat(capable(StatReq{SUPER_USER, PathAt(id), AtFlags{}}));
    CO_ASSERT_OK(migrated);
    CO_ASSERT_EQ(migrated->stat.asFile().dynStripe, 200);
    CO_ASSERT_EQ(migrated->stat.asFile().layout.stripeQuotaChunks, 8);
    CO_ASSERT_ERROR(co_await meta.removeSecondLayout({SUPER_USER, id}), StatusCode::kNotSupported);
    CO_ASSERT_OK(co_await meta.removeSecondLayout(capable(RemoveSecondLayoutReq{SUPER_USER, id})));

    target.stripeQuotaChunks = target.stripeGrowthFactor = 255;
    CO_ASSERT_OK(co_await meta.startMigration(capable(StartMigrationReq{SUPER_USER, id, target})));
    auto retiring = co_await meta.stat(capable(StatReq{SUPER_USER, PathAt(id), AtFlags{}}));
    CO_ASSERT_OK(retiring);
    CO_ASSERT_EQ(retiring->stat.asFile().secondaryLayout->stripeQuotaChunks, 0);
    CO_ASSERT_EQ(retiring->stat.asFile().secondaryLayout->stripeGrowthFactor, 0);
    CO_ASSERT_OK(co_await meta.completeMigration(capable(CompleteMigrationReq{SUPER_USER, id})));
    CO_ASSERT_OK(co_await meta.removeSecondLayout(capable(RemoveSecondLayoutReq{SUPER_USER, id})));
    CO_ASSERT_OK(co_await meta.stat({SUPER_USER, PathAt(id), AtFlags{}}));
  }());
}
}  // namespace
}  // namespace hf3fs::meta::server
