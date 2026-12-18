#include <cstring>
#include <fcntl.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <gtest/gtest.h>
#include <string>
#include <string_view>

#include "client/blobdir/BlobDirectory.h"
#include "client/blobdir/PutSession.h"
#include "client/storage/StorageClientImpl.h"
#include "common/kv/mem/MemKVEngine.h"
#include "meta/service/MockMeta.h"
#include "tests/FakeMgmtdClient.h"
#include "tests/GtestHelpers.h"
#include "tests/blobdir/Helpers.h"
#include "tests/common/net/ib/SetupIB.h"
#include "tests/lib/UnitTestFabric.h"
#include "tests/meta/UntrackedTestTransaction.h"

namespace hf3fs::blobdir {
namespace {

// Inject an emptiness-probe failure while forwarding actual storage operations.
class ProbeStorage : public storage::client::StorageClientImpl {
 public:
  ProbeStorage(const Config &config, storage::client::StorageClient &backing)
      : StorageClientImpl(ClientId::random(), config, backing.getMgmtdClient()),
        backing_(backing) {}

  bool failProbe = false;

  CoTryTask<void> listChunks(std::span<storage::client::ListChunksOp> ops,
                             const flat::UserInfo &user,
                             const storage::client::ReadOptions &options = {},
                             std::vector<storage::client::ListChunksOp *> *failed = nullptr) override {
    if (failProbe) co_return makeError(StorageClientCode::kTimeout);
    co_return co_await backing_.listChunks(ops, user, options, failed);
  }

  CoTryTask<void> removeChunks(std::span<storage::client::RemoveChunksOp> ops,
                               const flat::UserInfo &user,
                               const storage::client::WriteOptions &options = {},
                               std::vector<storage::client::RemoveChunksOp *> *failed = nullptr) override {
    co_return co_await backing_.removeChunks(ops, user, options, failed);
  }

 private:
  storage::client::StorageClient &backing_;
};

// Real storage RPCs/chunk engine, with real meta operations and GC over MemKV.
// Both meta and BlobDirectory use the same storage client and chain table.
class TestBlobDirectoryMeta : public test::UnitTestFabric, public ::testing::Test {
 protected:
  static constexpr uint32_t kChunkSize = 4096;
  TestBlobDirectoryMeta()
      : UnitTestFabric(test::SystemSetupConfig{kChunkSize, 4, 2, 2, {folly::fs::temp_directory_path()}}) {}

  void SetUp() override {
    net::test::SetupIB::SetUpTestSuite();
    ASSERT_FALSE(net::IBDevice::all().empty());
    ASSERT_TRUE(setUpStorageSystem());

    // FakeMgmtd supplies meta node/session bookkeeping. Copy the real storage
    // routing instead of creating unrelated synthetic chains for meta.
    mgmtd_ = tests::FakeMgmtdClient::create({}, 1, 0);
    auto routing = mgmtd_->cloneRoutingInfo();
    auto real = getRoutingInfo();
    ASSERT_NE(real, nullptr);
    routing->raw()->chainTables = real->chainTables;
    routing->raw()->chains = real->chains;
    routing->raw()->targets = real->targets;
    for (const auto &[id, node] : real->nodes) routing->raw()->nodes.emplace(id, node);
    mgmtd_->setRoutingInfo(routing);

    config_.set_enable_blob_dir(true);
    config_.session_manager().set_enable(false);
    // Keep blob lifecycle tests independent of periodic write-session snapshots.
    config_.gc().set_session_check_mode("fdb");
    config_.gc().set_session_snapshot_max_age(1_ns);
    config_.gc().set_session_check_grace(0_s);
    config_.gc().set_enable(false);
    config_.gc().set_scan_interval(10_ms);
    config_.gc().set_retry_delay(100_ms);
    config_.gc().set_blob_dir_gc_delay(0_s);
    config_.gc().set_gc_file_delay(0_s);
    config_.gc().set_gc_file_delay_steps({});
    config_.distributor().set_update_interval(50_ms);
    engine_ = std::make_shared<hf3fs::tests::UntrackedTestMemKVEngine>();
    meta::ReqBase::currentClientId() = ClientId::random();
    probeStorage_ = std::make_shared<ProbeStorage>(probeConfig_, *storageClient_);
    auto created = folly::coro::blockingWait(meta::server::MockMeta::create(config_, engine_, mgmtd_, probeStorage_));
    ASSERT_OK(created);
    meta_ = std::move(*created);
    executor_ = std::make_unique<CPUExecutorGroup>(4, "blob-meta-test");
    meta_->start(*executor_);

    pool_ = net::RDMABufPool::create(kChunkSize * 2, 8);
    directory_ = std::make_unique<BlobDirectory>(storageClient_, pool_);
    buffer_ = folly::coro::blockingWait(pool_->allocate());
    ASSERT_TRUE(buffer_.valid());
    io_ = std::make_unique<storage::client::IOBuffer>(buffer_);
  }

  void TearDown() override {
    // Meta's GC holds the injected client, so stop it before storage and buffers.
    meta_.reset();
    probeStorage_.reset();
    executor_.reset();
    io_.reset();
    buffer_ = {};
    directory_.reset();
    pool_.reset();
    mgmtd_.reset();
    engine_.reset();
    tearDownStorageSystem();
  }

  CoTryTask<meta::Inode> mkdir(std::string_view name) {
    auto result = co_await meta_->getOperator().mkdirs(
        meta::MkdirsReq(user_, meta::PathAt(Path(std::string(name))), meta::Permission(0755), false, layout_, true));
    CO_RETURN_ON_ERROR(result);
    co_return result->stat;
  }

  CoTask<void> put(const meta::Inode &inode, std::string_view name, size_t length) {
    std::memset(buffer_.ptr(), 0xa5, length);
    CO_ASSERT_OK(co_await hf3fs::tests::putBlob(*directory_,
                                                user_,
                                                inode.id,
                                                inode.asDirectory().layout,
                                                name,
                                                BlobDirectory::PutMode::kFailIfExists,
                                                buffer_.ptr(),
                                                length,
                                                io_.get()));
    co_await verify(inode, name, length);
  }

  CoTask<void> verify(const meta::Inode &inode, std::string_view name, size_t length) {
    auto attr = co_await directory_->statBlob(user_, inode.id, inode.asDirectory().layout, name);
    CO_ASSERT_OK(attr);
    CO_ASSERT_TRUE(attr->has_value());
    CO_ASSERT_EQ((*attr)->length, length);
    std::memset(buffer_.ptr(), 0, length);
    auto read =
        co_await directory_
            ->readBlob(user_, inode.id, inode.asDirectory().layout, name, **attr, 0, buffer_.ptr(), length, io_.get());
    CO_ASSERT_OK(read);
    CO_ASSERT_EQ(*read, length);
    for (size_t i = 0; i < length; ++i) CO_ASSERT_EQ(buffer_.ptr()[i], 0xa5);
  }

  CoTryTask<size_t> countChunks(const meta::Inode &inode) {
    size_t count = 0;
    for (auto range : BlobDirectory::dirRanges(inode.id)) {
      for (const auto &[chainId, chain] : mgmtd_->getRoutingInfo()->raw()->chains) {
        auto query = storageClient_->createQueryOp(chainId, range.first, range.second, UINT32_MAX);
        CO_RETURN_ON_ERROR(co_await storageClient_->queryLastChunk(std::span(&query, 1), user_));
        CO_RETURN_ON_ERROR(query.result.statusCode);
        count += query.result.totalNumChunks;
      }
    }
    co_return count;
  }

  CoTask<void> waitForGc(const meta::Inode &inode) {
    config_.gc().set_enable(true);
    for (size_t i = 0; i < 200; ++i) {
      auto txn = engine_->createReadonlyTransaction();
      auto stored = co_await meta::server::Inode::load(*txn, inode.id);
      CO_ASSERT_OK(stored);
      if (!stored->has_value()) {
        auto remaining = co_await countChunks(inode);
        CO_ASSERT_OK(remaining);
        CO_ASSERT_EQ(*remaining, 0);
        co_return;
      }
      co_await folly::coro::sleep(100_ms);
    }
    ADD_FAILURE() << "blob directory tombstone was not reclaimed";
  }

  const flat::UserInfo user_{flat::Uid(0), flat::Gid(0)};
  const meta::Layout layout_ =
      meta::Layout::newChainList(flat::ChainTableId(1), flat::ChainTableVersion(1), kChunkSize, {1, 2, 3, 4});
  storage::client::StorageClient::Config probeConfig_;
  std::shared_ptr<ProbeStorage> probeStorage_;
  meta::server::Config config_;
  std::shared_ptr<kv::MemKVEngine> engine_;
  std::shared_ptr<tests::FakeMgmtdClient> mgmtd_;
  std::unique_ptr<CPUExecutorGroup> executor_;
  std::unique_ptr<meta::server::MockMeta> meta_;
  std::shared_ptr<net::RDMABufPool> pool_;
  std::unique_ptr<BlobDirectory> directory_;
  net::RDMABuf buffer_;
  std::unique_ptr<storage::client::IOBuffer> io_;
};

TEST_F(TestBlobDirectoryMeta, CommitRenameUnlinkAndRmdir) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto created = co_await mkdir("blobs");
    CO_ASSERT_OK(created);
    CO_ASSERT_TRUE(created->isBlobDir());
    for (auto [name, length] :
         {std::pair{"empty", size_t(0)}, {"small", size_t(37)}, {"big", size_t(kChunkSize + 37)}}) {
      co_await put(*created, name, length);
    }
    auto &meta = meta_->getOperator();
    auto listed = co_await meta.list({user_, "blobs"});
    CO_ASSERT_OK(listed);
    CO_ASSERT_TRUE(listed->entries.empty());
    // Even after disabling new blob directories, existing storage contents protect rmdir.
    config_.set_enable_blob_dir(false);
    CO_ASSERT_ERROR(co_await meta.remove({user_, "blobs", meta::AtFlags(), false}), MetaCode::kNotEmpty);
    CO_ASSERT_OK(co_await meta.rename({user_, "blobs", "renamed"}));
    auto renamed = co_await meta.stat({user_, "renamed", meta::AtFlags()});
    CO_ASSERT_OK(renamed);
    CO_ASSERT_EQ(renamed->stat.id, created->id);
    co_await verify(renamed->stat, "big", kChunkSize + 37);
    for (auto name : {"empty", "small", "big"}) {
      auto removed = co_await directory_->removeBlob(user_, created->id, layout_, name);
      CO_ASSERT_OK(removed);
      CO_ASSERT_TRUE(*removed);
    }
    CO_ASSERT_OK(co_await meta.remove({user_, "renamed", meta::AtFlags(), false}));
    auto tombstone = co_await meta.stat({user_, meta::PathAt(created->id), meta::AtFlags()});
    CO_ASSERT_OK(tombstone);
    CO_ASSERT_EQ(tombstone->stat.nlink, 0);
    co_await waitForGc(*created);
  }());
}

TEST_F(TestBlobDirectoryMeta, RmdirRetryRechecksPermissions) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto &meta = meta_->getOperator();
    CO_ASSERT_OK(co_await meta.mkdirs({user_, "share", meta::Permission(0777), false}));
    auto created = co_await mkdir("share/blobs");
    CO_ASSERT_OK(created);
    co_await put(*created, "blob", 37);
    auto removed = co_await directory_->removeBlob(user_, created->id, layout_, "blob");
    CO_ASSERT_OK(removed);
    CO_ASSERT_TRUE(*removed);

    const flat::UserInfo other{flat::Uid(1), flat::Gid(1)};
    auto req = meta::RemoveReq(other, "share/blobs", meta::AtFlags(), false);
    auto op = meta_->getStore().remove(req);
    auto txn = engine_->createReadWriteTransaction();
    CO_ASSERT_OK(co_await op->run(*txn));  // successful storage-empty probe
    CO_ASSERT_OK(co_await meta.setAttr(
        meta::SetAttrReq::setPermission(user_, "share", meta::AtFlags(), {}, {}, meta::Permission(0555))));
    auto committed = co_await txn->commit();
    CO_ASSERT_ERROR(committed, TransactionCode::kConflict);
    op->retry(committed.error());
    txn->reset();
    // Cached emptiness cannot substitute for permission checks in the new transaction.
    CO_ASSERT_ERROR(co_await op->run(*txn), MetaCode::kNoPermission);
    auto alive = co_await meta.stat({user_, "share/blobs", meta::AtFlags()});
    CO_ASSERT_OK(alive);
    CO_ASSERT_EQ(alive->stat.nlink, 1);
  }());
}

TEST_F(TestBlobDirectoryMeta, RecursiveGcReclaimsCommittedAndOrphanData) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto created = co_await mkdir("blobs");
    auto neighbor = co_await mkdir("neighbor");
    CO_ASSERT_OK(created);
    CO_ASSERT_OK(neighbor);
    co_await put(*created, "small", 37);
    co_await put(*created, "big", kChunkSize + 37);
    co_await put(*neighbor, "keep", 37);
    {
      auto abandoned =
          co_await directory_->beginPut(user_, created->id, layout_, "orphan", BlobDirectory::PutMode::kFailIfExists);
      CO_ASSERT_OK(abandoned);
      std::memset(buffer_.ptr(), 0xa5, kChunkSize + 37);
      CO_ASSERT_OK(co_await abandoned->write(0, buffer_.ptr(), kChunkSize + 37, io_.get()));
      // Drop without commit/abort, leaving only chunk 1 on storage.
    }
    auto chunks = co_await countChunks(*created);
    CO_ASSERT_OK(chunks);
    CO_ASSERT_EQ(*chunks, 6);
    auto visible = co_await directory_->listBlobs(user_, created->id, layout_);
    CO_ASSERT_OK(visible);
    CO_ASSERT_EQ(visible->size(), 2);
    config_.set_enable_blob_dir(false);
    auto &meta = meta_->getOperator();
    CO_ASSERT_ERROR(co_await meta.remove({user_, "blobs", meta::AtFlags(), false}), MetaCode::kNotEmpty);
    CO_ASSERT_OK(co_await meta.remove({user_, "blobs", meta::AtFlags(), true}));
    CO_ASSERT_ERROR(co_await meta.stat({user_, "blobs", meta::AtFlags()}), MetaCode::kNotFound);
    chunks = co_await countChunks(*created);
    CO_ASSERT_OK(chunks);
    CO_ASSERT_EQ(*chunks, 6);  // namespace deletion must not synchronously sweep storage
    co_await waitForGc(*created);
    co_await verify(*neighbor, "keep", 37);
    CO_ASSERT_OK(co_await meta.stat({user_, "neighbor", meta::AtFlags()}));
  }());
}

TEST_F(TestBlobDirectoryMeta, ProbeTimeoutPreservesDirectory) {
  using namespace hf3fs::meta;
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto &meta = meta_->getOperator();
    CO_ASSERT_OK(co_await meta.mkdirs(meta::MkdirsReq(user_, "blobs", meta::Permission(0755), false, layout_, true)));
    CO_ASSERT_OK(co_await meta.mkdirs({user_, "normal", meta::Permission(0755), false}));
    probeStorage_->failProbe = true;
    // A failed emptiness probe is never evidence that the directory is empty.
    CO_ASSERT_ERROR(co_await meta.remove({user_, "blobs", AtFlags(AT_REMOVEDIR), false}), StorageClientCode::kTimeout);
    auto alive = co_await meta.stat({user_, "blobs", AtFlags()});
    CO_ASSERT_OK(alive);
    CO_ASSERT_EQ(alive->stat.nlink, 1);
    // Ordinary rmdir and explicitly authorized recursive deletion need no storage probe.
    CO_ASSERT_OK(co_await meta.remove({user_, "normal", AtFlags(AT_REMOVEDIR), false}));
    CO_ASSERT_OK(co_await meta.remove({user_, "blobs", AtFlags(), true}));
  }());
}

TEST_F(TestBlobDirectoryMeta, RetryReusesEmptyProbeOnlyForSameInode) {
  using namespace hf3fs::meta;
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto &meta = meta_->getOperator();
    auto &store = meta_->getStore();
    auto created = co_await meta.mkdirs(meta::MkdirsReq(user_, "blobs", meta::Permission(0755), false, layout_, true));
    CO_ASSERT_OK(created);
    auto req = RemoveReq(user_, "blobs", AtFlags(AT_REMOVEDIR), false);
    auto op = store.remove(req);
    auto txn = engine_->createReadWriteTransaction();
    CO_ASSERT_OK(co_await op->run(*txn));

    // Commit a concurrent inode update, forcing the already-probed remove to conflict.
    CO_ASSERT_OK(
        co_await meta.setAttr(SetAttrReq::setPermission(user_, "blobs", AtFlags(), {}, {}, meta::Permission(0700))));
    auto committed = co_await txn->commit();
    CO_ASSERT_ERROR(committed, TransactionCode::kConflict);
    op->retry(committed.error());
    txn->reset();
    probeStorage_->failProbe = true;
    // A new operation cannot reuse the result; the retried operation can.
    auto freshTxn = engine_->createReadWriteTransaction();
    CO_ASSERT_ERROR(co_await store.remove(req)->run(*freshTxn), StorageClientCode::kTimeout);
    CO_ASSERT_OK(co_await op->run(*txn));
    CO_ASSERT_OK(co_await txn->commit());
    txn->reset();

    auto replacement =
        co_await meta.mkdirs(meta::MkdirsReq(user_, "blobs", meta::Permission(0755), false, layout_, true));
    CO_ASSERT_OK(replacement);
    CO_ASSERT_NE(replacement->stat.id, created->stat.id);
    op->retry(Status(TransactionCode::kConflict));
    // Same path, different inode: an old empty observation must not authorize deletion.
    CO_ASSERT_ERROR(co_await op->run(*txn), StorageClientCode::kTimeout);
    auto alive = co_await meta.stat({user_, "blobs", AtFlags()});
    CO_ASSERT_OK(alive);
    CO_ASSERT_EQ(alive->stat.id, replacement->stat.id);
    CO_ASSERT_EQ(alive->stat.nlink, 1);
  }());
}

TEST_F(TestBlobDirectoryMeta, EmptyRmdirDefersInodeDeletionAndRejectsRenameReplacement) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto first = co_await mkdir("blobs");
    auto second = co_await mkdir("blobs2");
    CO_ASSERT_OK(first);
    CO_ASSERT_OK(second);
    auto &meta = meta_->getOperator();
    CO_ASSERT_OK(co_await meta.remove({user_, "blobs", meta::AtFlags(), false}));
    CO_ASSERT_ERROR(co_await meta.stat({user_, "blobs", meta::AtFlags()}), MetaCode::kNotFound);
    auto tombstone = co_await meta.stat({user_, meta::PathAt(first->id), meta::AtFlags()});
    CO_ASSERT_OK(tombstone);
    CO_ASSERT_TRUE(tombstone->stat.isBlobDir());
    CO_ASSERT_EQ(tombstone->stat.nlink, 0);
    CO_ASSERT_OK(co_await meta.mkdirs({user_, "normal", meta::Permission(0755), false}));
    CO_ASSERT_ERROR(co_await meta.rename({user_, "normal", "blobs2"}), MetaCode::kNotEmpty);
    CO_ASSERT_OK(co_await meta.remove({user_, "blobs2", meta::AtFlags(), false}));
    CO_ASSERT_OK(co_await meta.rename({user_, "normal", "blobs2"}));
    co_await waitForGc(*first);
    co_await waitForGc(*second);
    auto survivor = co_await meta.stat({user_, "blobs2", meta::AtFlags()});
    CO_ASSERT_OK(survivor);
    CO_ASSERT_FALSE(survivor->stat.isBlobDir());
  }());
}

TEST_F(TestBlobDirectoryMeta, DirectorySweepIsIdempotent) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto created = co_await mkdir("blobs");
    CO_ASSERT_OK(created);
    co_await put(*created, "small", 37);
    co_await put(*created, "big", kChunkSize + 37);
    {
      auto orphan =
          co_await directory_->beginPut(user_, created->id, layout_, "orphan", BlobDirectory::PutMode::kFailIfExists);
      CO_ASSERT_OK(orphan);
      CO_ASSERT_OK(co_await orphan->write(0, buffer_.ptr(), kChunkSize + 37, io_.get()));
    }
    auto removed = co_await directory_->removeDirChunks(user_, created->id, layout_);
    CO_ASSERT_OK(removed);
    CO_ASSERT_EQ(*removed, 6);
    auto remaining = co_await countChunks(*created);
    CO_ASSERT_OK(remaining);
    CO_ASSERT_EQ(*remaining, 0);
    removed = co_await directory_->removeDirChunks(user_, created->id, layout_);
    CO_ASSERT_OK(removed);
    CO_ASSERT_EQ(*removed, 0);
  }());
}

}  // namespace
}  // namespace hf3fs::blobdir
