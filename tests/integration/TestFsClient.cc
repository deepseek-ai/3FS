#include <algorithm>
#include <arpa/inet.h>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <folly/CancellationToken.h>
#include <folly/ScopeGuard.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/io/async/Request.h>
#include <folly/logging/LogCategory.h>
#include <folly/logging/LogHandler.h>
#include <folly/logging/LogHandlerConfig.h>
#include <folly/logging/LogMessage.h>
#include <folly/logging/LoggerDB.h>
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <vector>

#include "client/blobdir/PutSession.h"
#include "client/fs/Client.h"
#include "common/net/Client.h"
#include "common/net/ib/RDMABuf.h"
#include "common/utils/FdWrapper.h"
#include "common/utils/UtcTime.h"
#include "core/user/UserStore.h"
#include "core/user_token/UserToken.h"
#include "meta/store/Inode.h"
#include "stubs/core/CoreServiceStub.h"
#include "tests/GtestHelpers.h"
#include "tests/lib/Cluster.h"
#include "tests/meta/UntrackedTestTransaction.h"

namespace hf3fs::testing {
namespace {

using folly::coro::blockingWait;

// One native cluster exercises the public fs facade without a FUSE mount. Each
// test owns a separate directory so failures cannot change another test's data.
class TestFsClient : public ::testing::Test {
 protected:
  static void SetUpTestSuite() {
    static ClusterConfig config;
    cluster_ = std::make_unique<Cluster>(config);
    ASSERT_OK(cluster_->start());
    ASSERT_TRUE(cluster_->waitStorageNodeStatus(cluster_->nodeIds()));
    ASSERT_OK(cluster_->createTargetsAndChainTable(kChainTableId, 4));
    ASSERT_TRUE(cluster_->waitStorageTargetStatus(cluster_->targetIds()));
    client_ = cluster_->createFsClient();
    ASSERT_TRUE(client_);
  }

  static void TearDownTestSuite() {
    if (client_) {
      client_->stop();
      client_.reset();
    }
    if (cluster_) {
      cluster_->stop();
      cluster_.reset();
    }
  }

  void SetUp() override {
    ASSERT_TRUE(client_);
    directory_ = Path("/native-fs-tests") / ::testing::UnitTest::GetInstance()->current_test_info()->name();
    ASSERT_OK(blockingWait(client_->mkdir(directory_, meta::Permission{0755}, true)));
  }

  Path path(std::string_view name) const { return directory_ / std::string(name); }

  Result<meta::Inode> blobDirectoryInode(std::string_view name, meta::Permission perm = meta::Permission{0755}) {
    const flat::UserInfo root{flat::Uid{0}, flat::Gid{0}, {}, kFDBToken};
    const auto layout = meta::Layout::newEmpty(kChainTableId, 4_KB, 4);
    return blockingWait(
        client_->meta_client()->mkdirs(root, meta::InodeId::root(), path(name), perm, false, layout, true));
  }

  static client::fs::Client::Config clientConfig() {
    client::fs::Client::Config config;
    config.set_cluster_id(std::string(Cluster::clusterId()));
    config.user_info().set_uid(flat::Uid{0});
    config.user_info().set_gid(flat::Gid{0});
    config.user_info().set_gids({});
    config.user_info().set_token(kFDBToken);
    config.mgmtd().set_mgmtd_server_addresses({cluster_->mgmtdAddress()});
    return config.clone();
  }

  inline static std::unique_ptr<Cluster> cluster_;
  inline static std::unique_ptr<client::fs::Client> client_;
  Path directory_;
};

TEST_F(TestFsClient, OpenWithoutCreateDoesNotCreateMissingFiles) {
  for (auto flags : {O_RDONLY, O_WRONLY, O_RDWR}) {
    ASSERT_ERROR(blockingWait(client_->open(path("missing"), flags)), MetaCode::kNotFound);
  }
  ASSERT_ERROR(blockingWait(client_->stat(path("missing"))), MetaCode::kNotFound);
  ASSERT_ERROR(blockingWait(client_->open(directory_)), MetaCode::kNotFile);
  // Explicit-offset IO cannot honor append/path-only/sync opens; they must not create anything.
  for (auto flags : {O_RDWR | O_APPEND, O_RDONLY | O_PATH, O_RDWR | O_SYNC, O_ACCMODE}) {
    SCOPED_TRACE(flags);
    ASSERT_ERROR(blockingWait(client_->open(path("unsupported"), O_CREAT | flags)), StatusCode::kInvalidArg);
  }
  ASSERT_ERROR(blockingWait(client_->stat(path("unsupported"))), MetaCode::kNotFound);

  auto created = blockingWait(client_->open(path("existing"), O_CREAT | O_WRONLY));
  ASSERT_OK(created);
  ASSERT_OK(blockingWait(created->write("original", 0)));
  std::string data(32, '!');
  ASSERT_ERROR(blockingWait(created->read(data, 0)), MetaCode::kNoPermission);
  ASSERT_OK(blockingWait(created->close()));

  auto opened = blockingWait(client_->open(path("existing"), O_RDONLY));
  ASSERT_OK(opened);
  ASSERT_ERROR(blockingWait(opened->write("changed", 0)), MetaCode::kNoPermission);
  auto read = blockingWait(opened->read(data, 0));
  ASSERT_OK(read);
  EXPECT_EQ(data.substr(0, *read), "original");
  ASSERT_OK(blockingWait(opened->close()));
}

TEST_F(TestFsClient, RequestIdentityControlsOwnershipAndPermissions) {
  const flat::UserInfo alice{flat::Uid{10101}, flat::Gid{10101}, {}, kFDBToken};
  const flat::UserInfo bob{flat::Uid{10102}, flat::Gid{10102}, {}, kFDBToken};
  auto parent = blockingWait(client_->mkdir(path("users"), meta::Permission{0777}));
  ASSERT_OK(parent);
  const auto home = path("users") / "alice-home";
  auto created = blockingWait(client_->mkdir(alice, home));
  ASSERT_OK(created);
  EXPECT_EQ(created->acl.uid, alice.uid);
  EXPECT_EQ(created->acl.gid, alice.gid);

  const auto source = home / "private";
  ASSERT_OK(blockingWait(client_->mkdir(alice, source, meta::Permission{0700})));
  ASSERT_OK(blockingWait(client_->mkdir(alice, source / "child")));
  auto listed = blockingWait(client_->list(alice, source));
  ASSERT_OK(listed);
  ASSERT_EQ(listed->entries.size(), 1);
  // Cached stats must not be shared between identities.
  ASSERT_OK(blockingWait(client_->stat(alice, source / "child")));
  ASSERT_ERROR(blockingWait(client_->stat(bob, source / "child")), MetaCode::kNoPermission);
  ASSERT_ERROR(blockingWait(client_->list(bob, source)), MetaCode::kNoPermission);
  ASSERT_ERROR(blockingWait(client_->mkdir(bob, home / "forbidden")), MetaCode::kNoPermission);
  ASSERT_ERROR(blockingWait(client_->rename(bob, source, home / "renamed")), MetaCode::kNoPermission);
  ASSERT_ERROR(blockingWait(client_->remove(bob, source, true)), MetaCode::kNoPermission);
  ASSERT_OK(blockingWait(client_->rename(alice, source, home / "renamed")));
  ASSERT_OK(blockingWait(client_->remove(alice, home / "renamed", true)));

  auto file =
      blockingWait(client_->open_at(alice, parent->id, "alice", O_CREAT | O_EXCL | O_RDWR, meta::Permission{0600}));
  ASSERT_OK(file);
  EXPECT_EQ(file->inode().acl.uid, alice.uid);
  ASSERT_OK(blockingWait(file->write("alice", 0)));
  ASSERT_OK(blockingWait(file->close()));
  ASSERT_ERROR(blockingWait(client_->open_at(bob, parent->id, "alice", O_RDONLY)), MetaCode::kNoPermission);

  // Request identities never replace the configured root identity.
  auto defaultFile = blockingWait(client_->open_at(parent->id, "default", O_CREAT | O_EXCL | O_RDWR));
  ASSERT_OK(defaultFile);
  EXPECT_EQ(defaultFile->inode().acl.uid, flat::Uid{0});
  ASSERT_OK(blockingWait(defaultFile->close()));
}

TEST_F(TestFsClient, ReadOnlyOpensAndCreatesDoNotCarryWriteSessions) {
  const auto filename = path("existing");
  auto writer = blockingWait(client_->open(filename, O_CREAT | O_RDWR));
  ASSERT_OK(writer);
  ASSERT_TRUE(writer->sessionId());
  const auto session = writer->sessionId();
  ASSERT_OK(blockingWait(writer->write("payload", 0)));
  ASSERT_OK(blockingWait(writer->sync()));
  EXPECT_EQ(writer->sessionId(), session);

  // Model a pending writable truncate. A read-only close must not revoke its
  // proof by sending a file session that meta never registered.
  kv::fdb::FDBConfig config;
  config.set_clusterFile(cluster_->fdbClusterFile().string());
  auto context = kv::fdb::FDBContext::create(config);
  // Deliberate fixture mutation in this isolated test cluster.
  tests::UntrackedTestFDBKVEngine engine(context->getDB());
  const auto token = Uuid::random();
  {
    auto transaction = engine.createReadWriteTransaction();
    auto stored = blockingWait(meta::server::Inode::load(*transaction, writer->inode().id));
    ASSERT_OK(stored);
    ASSERT_TRUE(*stored);
    (**stored).asFile().exclusiveWriteToken = token;
    ASSERT_OK(blockingWait((**stored).store(*transaction)));
    ASSERT_OK(blockingWait(transaction->commit()));
  }

  for (auto flags : {O_RDONLY, O_RDONLY | O_CREAT}) {
    SCOPED_TRACE(flags);
    auto reader = blockingWait(client_->open(filename, flags));
    ASSERT_OK(reader);
    EXPECT_FALSE(reader->sessionId());
    std::string data(16, '!');
    auto read = blockingWait(reader->read(data, 0));
    ASSERT_OK(read);
    EXPECT_EQ(data.substr(0, *read), "payload");
    ASSERT_OK(blockingWait(reader->sync()));
    EXPECT_FALSE(reader->sessionId());
    ASSERT_OK(blockingWait(reader->close()));

    auto transaction = engine.createReadonlyTransaction();
    auto stored = blockingWait(meta::server::Inode::load(*transaction, writer->inode().id));
    ASSERT_OK(stored);
    ASSERT_TRUE(*stored);
    EXPECT_EQ((**stored).asFile().exclusiveWriteToken, token);
  }

  // A writable close still ends its registered session and invalidates the proof.
  ASSERT_OK(blockingWait(writer->close()));
  EXPECT_FALSE(writer->sessionId());
  {
    auto transaction = engine.createReadonlyTransaction();
    auto stored = blockingWait(meta::server::Inode::load(*transaction, writer->inode().id));
    ASSERT_OK(stored);
    ASSERT_TRUE(*stored);
    EXPECT_FALSE((**stored).asFile().exclusiveWriteToken);
  }

  auto created = blockingWait(client_->open(path("created-read-only"), O_CREAT | O_RDONLY));
  ASSERT_OK(created);
  EXPECT_FALSE(created->sessionId());
  ASSERT_OK(blockingWait(created->close()));
  auto writeOnly = blockingWait(client_->open(path("created-read-only"), O_WRONLY));
  ASSERT_OK(writeOnly);
  ASSERT_TRUE(writeOnly->sessionId());
  ASSERT_OK(blockingWait(writeOnly->close()));
}

TEST_F(TestFsClient, CreateExclusiveAndTruncateKeepTheirDistinctSemantics) {
  auto created = blockingWait(client_->open(path("file"), O_CREAT | O_EXCL | O_RDWR, meta::Permission{0600}));
  ASSERT_OK(created);
  ASSERT_OK(blockingWait(created->write("keep this content", 0)));
  ASSERT_OK(blockingWait(created->close()));

  ASSERT_ERROR(blockingWait(client_->open(path("file"), O_CREAT | O_EXCL | O_RDWR)), MetaCode::kExists);
  auto reopened = blockingWait(client_->open(path("file"), O_CREAT | O_RDWR));
  ASSERT_OK(reopened);
  std::string data(128, '!');
  auto read = blockingWait(reopened->read(data, 0));
  ASSERT_OK(read);
  EXPECT_EQ(data.substr(0, *read), "keep this content");
  ASSERT_OK(blockingWait(reopened->close()));

  auto truncated = blockingWait(client_->open(path("file"), O_RDWR | O_TRUNC));
  ASSERT_OK(truncated);
  EXPECT_EQ(truncated->length(), 0);
  ASSERT_OK(blockingWait(truncated->write("new", 0)));
  ASSERT_OK(blockingWait(truncated->close()));
  auto metadata = blockingWait(client_->stat(path("file")));
  ASSERT_OK(metadata);
  EXPECT_EQ(metadata->asFile().length, 3);
}

TEST_F(TestFsClient, ReadOnlyTruncateAndParentReferenceInputsAreRejected) {
  const flat::UserInfo alice{flat::Uid{10111}, flat::Gid{10111}, {}, kFDBToken};
  const flat::UserInfo bob{flat::Uid{10112}, flat::Gid{10112}, {}, kFDBToken};
  // Alice needs write access to the root-owned parent to create her file.
  auto parent = blockingWait(client_->mkdir(path("users"), meta::Permission{0777}));
  ASSERT_OK(parent);
  auto created =
      blockingWait(client_->open_at(alice, parent->id, "file", O_CREAT | O_EXCL | O_RDWR, meta::Permission{0644}));
  ASSERT_OK(created);
  ASSERT_OK(blockingWait(created->write("keep this content", 0)));
  ASSERT_OK(blockingWait(created->close()));

  // Bob can only read. Meta authorizes open/create by access mode, so O_TRUNC under
  // a read-only access mode must be rejected locally; otherwise the O_CREAT path
  // would truncate a file the caller has no WRITE permission for.
  ASSERT_ERROR(blockingWait(client_->open_at(bob, parent->id, "file", O_WRONLY)), MetaCode::kNoPermission);
  for (auto flags : {O_RDONLY | O_TRUNC, O_RDONLY | O_CREAT | O_TRUNC}) {
    SCOPED_TRACE(flags);
    ASSERT_ERROR(blockingWait(client_->open_at(bob, parent->id, "file", flags)), StatusCode::kInvalidArg);
  }
  auto metadata = blockingWait(client_->stat(path("users") / "file"));
  ASSERT_OK(metadata);
  EXPECT_EQ(metadata->asFile().length, 17);
  auto reader = blockingWait(client_->open_at(bob, parent->id, "file", O_RDONLY));
  ASSERT_OK(reader);
  std::string data(32, '!');
  auto read = blockingWait(reader->read(data, 0));
  ASSERT_OK(read);
  EXPECT_EQ(data.substr(0, *read), "keep this content");
  ASSERT_OK(blockingWait(reader->close()));

  // Write access may still truncate.
  auto truncated = blockingWait(client_->open_at(alice, parent->id, "file", O_WRONLY | O_TRUNC));
  ASSERT_OK(truncated);
  EXPECT_EQ(truncated->length(), 0);
  ASSERT_OK(blockingWait(truncated->close()));

  // Native open rejects literal ".." components, independently of identity.
  auto nested = blockingWait(client_->mkdir(path("users") / "nested"));
  ASSERT_OK(nested);
  ASSERT_ERROR(blockingWait(client_->open_at(nested->id, "..", O_RDONLY)), StatusCode::kInvalidArg);
  ASSERT_ERROR(blockingWait(client_->open_at(nested->id, "../file", O_RDONLY)), StatusCode::kInvalidArg);
  ASSERT_ERROR(blockingWait(client_->open_at(nested->id, "sub/../file", O_RDONLY)), StatusCode::kInvalidArg);
  ASSERT_ERROR(blockingWait(client_->open(path("users") / "nested" / ".." / "file", O_RDONLY)),
               StatusCode::kInvalidArg);

  // A relative path without ".." still resolves from the parent.
  auto nestedFile = blockingWait(client_->open_at(nested->id, "file", O_CREAT | O_RDWR));
  ASSERT_OK(nestedFile);
  ASSERT_OK(blockingWait(nestedFile->close()));
}

TEST_F(TestFsClient, WritableOpenDisablesDynamicStripeBeforeOverwriting) {
  // Model a FUSE-created file with one active stripe and four allocated stripes.
  // The native client's non-dynamic writable open must retire that bound before
  // it writes into the other chains, so metadata queries see all written data.
  auto config = clientConfig();
  config.meta().set_dynamic_stripe(true);
  net::Client netClient(config.client());
  ASSERT_OK(netClient.start());
  auto ctxCreator = [&netClient](net::AddressList addr) { return netClient.serdeCtx(std::move(addr)); };
  meta::client::MetaClientImpl dynamicClient(ClientId::random(),
                                             config.meta(),
                                             std::make_unique<meta::client::MetaClientImpl::StubFactory>(ctxCreator),
                                             client_->mgmtd_client(),
                                             client_->storage_client(),
                                             true);
  const flat::UserInfo user{flat::Uid{0}, flat::Gid{0}, std::vector<flat::Gid>{}, kFDBToken};
  const auto filename = path("dynamic");
  auto created = blockingWait(dynamicClient.create(user,
                                                   meta::InodeId::root(),
                                                   filename,
                                                   std::nullopt,
                                                   meta::Permission{0644},
                                                   O_CREAT | O_RDONLY,
                                                   meta::Layout::newEmpty(kChainTableId, 64_KB, 4)));
  ASSERT_OK(created);
  ASSERT_EQ(created->asFile().dynStripe, 1);
  ASSERT_EQ(created->asFile().layout.stripeSize, 4);

  auto opened = blockingWait(client_->open(filename, O_RDWR | O_TRUNC));
  ASSERT_OK(opened);
  EXPECT_EQ(opened->file().dynStripe, 0);
  std::string expected(2 * 64_KB + 37, 'd');
  ASSERT_OK(blockingWait(opened->write(expected, 0)));
  ASSERT_OK(blockingWait(opened->sync()));
  EXPECT_EQ(opened->length(), expected.size());
  auto metadata = blockingWait(client_->stat(filename));
  ASSERT_OK(metadata);
  EXPECT_EQ(metadata->asFile().length, expected.size());
  EXPECT_EQ(metadata->asFile().dynStripe, 0);
  ASSERT_OK(blockingWait(opened->close()));

  auto reopened = blockingWait(client_->open(filename));
  ASSERT_OK(reopened);
  std::string data(expected.size() + 64_KB, '!');
  auto read = blockingWait(reopened->read(data, 0));
  ASSERT_OK(read);
  EXPECT_EQ(*read, expected.size());
  EXPECT_EQ(data.substr(0, *read), expected);
  ASSERT_OK(blockingWait(reopened->close()));
}

TEST_F(TestFsClient, OpenAtPinsParentAndNoFollowRejectsSymlinksBeforeWriting) {
  auto parent = blockingWait(client_->mkdir(path("parent")));
  ASSERT_OK(parent);
  auto created = blockingWait(client_->open_at(parent->id, "file", O_CREAT | O_RDWR | O_NOFOLLOW));
  ASSERT_OK(created);
  ASSERT_OK(blockingWait(created->write("preserved", 0)));
  ASSERT_OK(blockingWait(created->close()));
  ASSERT_ERROR(blockingWait(client_->open_at(parent->id, "file", O_CREAT | O_EXCL | O_RDWR | O_NOFOLLOW)),
               MetaCode::kExists);

  // Renaming the parent must not invalidate opens relative to its inode.
  ASSERT_OK(blockingWait(client_->rename(path("parent"), path("moved"))));
  auto reopened = blockingWait(client_->open_at(parent->id, "file", O_RDONLY | O_NOFOLLOW));
  ASSERT_OK(reopened);
  std::string data(32, '!');
  auto read = blockingWait(reopened->read(data, 0));
  ASSERT_OK(read);
  EXPECT_EQ(data.substr(0, *read), "preserved");
  ASSERT_OK(blockingWait(reopened->close()));
  auto metadata = blockingWait(client_->stat(path("moved") / "file"));
  ASSERT_OK(metadata);
  EXPECT_EQ(metadata->id, created->inode().id);

  const flat::UserInfo user{flat::Uid{0}, flat::Gid{0}, std::vector<flat::Gid>{}, kFDBToken};
  ASSERT_OK(blockingWait(client_->meta_client()->symlink(user, parent->id, "link", "file")));
  auto linkStatus = blockingWait(client_->stat(path("moved") / "link", false));
  ASSERT_OK(linkStatus);
  EXPECT_TRUE(linkStatus->isSymlink());
  linkStatus = blockingWait(client_->stat(path("moved") / "link", true));
  ASSERT_OK(linkStatus);
  EXPECT_EQ(linkStatus->id, metadata->id);
  auto followed = blockingWait(client_->open_at(parent->id, "link"));
  ASSERT_OK(followed);
  EXPECT_EQ(followed->inode().id, metadata->id);
  ASSERT_OK(blockingWait(followed->close()));
  ASSERT_ERROR(blockingWait(client_->open_at(parent->id, "link", O_CREAT | O_EXCL | O_RDWR | O_NOFOLLOW)),
               MetaCode::kExists);
  ASSERT_ERROR(blockingWait(client_->open_at(parent->id, "link", O_RDONLY | O_NOFOLLOW)), MetaCode::kTooManySymlinks);
  ASSERT_ERROR(blockingWait(client_->open_at(parent->id, "link", O_CREAT | O_RDWR | O_TRUNC | O_NOFOLLOW)),
               MetaCode::kTooManySymlinks);
  metadata = blockingWait(client_->stat(path("moved") / "file"));
  ASSERT_OK(metadata);
  EXPECT_EQ(metadata->asFile().length, 9);
  auto untouched = blockingWait(client_->open_at(parent->id, "file", O_CREAT | O_RDWR | O_NOFOLLOW));
  ASSERT_OK(untouched);
  data.assign(32, '!');
  read = blockingWait(untouched->read(data, 0));
  ASSERT_OK(read);
  EXPECT_EQ(data.substr(0, *read), "preserved");
  ASSERT_OK(blockingWait(untouched->close()));

  // A dangling link must not redirect creation outside the verified parent.
  ASSERT_OK(blockingWait(client_->meta_client()->symlink(user, parent->id, "dangling", path("outside"))));
  ASSERT_ERROR(blockingWait(client_->open_at(parent->id, "dangling", O_CREAT | O_EXCL | O_RDWR | O_NOFOLLOW)),
               MetaCode::kExists);
  ASSERT_ERROR(blockingWait(client_->open_at(parent->id, "dangling", O_CREAT | O_RDWR | O_NOFOLLOW)),
               MetaCode::kTooManySymlinks);
  ASSERT_ERROR(blockingWait(client_->stat(path("outside"))), MetaCode::kNotFound);

  for (const auto *name : {"..", "../outside"}) {
    ASSERT_ERROR(blockingWait(client_->open_at(parent->id, name, O_CREAT | O_RDWR | O_NOFOLLOW)),
                 StatusCode::kInvalidArg);
  }
  ASSERT_ERROR(blockingWait(client_->open(path("moved") / "file", O_RDONLY | O_NOFOLLOW)), StatusCode::kInvalidArg);

  // The deleted parent's entry remains until GC, but it must no longer allow
  // opening a new writable handle through the inode-based no-follow path.
  ASSERT_OK(blockingWait(client_->meta_client()->remove(user, meta::InodeId::root(), path("moved"), true)));
  auto readOnly = blockingWait(client_->open_at(parent->id, "file", O_RDONLY | O_NOFOLLOW));
  ASSERT_OK(readOnly);
  ASSERT_OK(blockingWait(readOnly->close()));
  ASSERT_ERROR(blockingWait(client_->open_at(parent->id, "file", O_RDWR | O_NOFOLLOW)), MetaCode::kNotFound);
}

TEST_F(TestFsClient, CrossChunkReadStopsAtEofAndSyncPublishesLength) {
  auto opened = blockingWait(client_->open(path("file"), O_CREAT | O_RDWR));
  ASSERT_OK(opened);
  auto &file = *opened;
  const auto chunkSize = file.file().layout.chunkSize;
  // Cross both chunk boundaries and the fs client's 64 MiB RDMA batch buffer.
  std::string expected(std::max<uint64_t>(2 * chunkSize, 64_MB) + 37, '\0');
  for (size_t i = 0; i < expected.size(); ++i) {
    expected[i] = static_cast<char>((i * 31 + i / chunkSize) % 251);
  }
  ASSERT_OK(blockingWait(file.write(expected, 0)));
  ASSERT_OK(blockingWait(file.sync()));
  EXPECT_EQ(file.length(), expected.size());
  auto metadata = blockingWait(client_->stat(path("file")));
  ASSERT_OK(metadata);
  EXPECT_EQ(metadata->asFile().length, expected.size());

  std::string data(expected.size() + chunkSize, '!');
  auto read = blockingWait(file.read(data, 0));
  ASSERT_OK(read);
  ASSERT_EQ(*read, expected.size());
  EXPECT_EQ(data.substr(0, *read), expected);

  data.assign(chunkSize + 41, '!');
  read = blockingWait(file.read(data, chunkSize - 17));
  ASSERT_OK(read);
  ASSERT_EQ(*read, data.size());
  EXPECT_EQ(data, expected.substr(chunkSize - 17, data.size()));

  data.assign(128, '!');
  read = blockingWait(file.read(data, expected.size()));
  ASSERT_OK(read);
  EXPECT_EQ(*read, 0);
  ASSERT_OK(blockingWait(file.close()));

  auto reopened = blockingWait(client_->open(path("file")));
  ASSERT_OK(reopened);
  EXPECT_EQ(reopened->length(), expected.size());
  data.assign(128, '!');
  read = blockingWait(reopened->read(data, expected.size() - 7));
  ASSERT_OK(read);
  ASSERT_EQ(*read, 7);
  EXPECT_EQ(data.substr(0, *read), expected.substr(expected.size() - 7));
  ASSERT_OK(blockingWait(reopened->close()));
}

TEST_F(TestFsClient, OverflowingWriteRangeIsRejectedWithoutChangingTheFile) {
  auto opened = blockingWait(client_->open(path("file"), O_CREAT | O_RDWR));
  ASSERT_OK(opened);
  ASSERT_OK(blockingWait(opened->write("original", 0)));
  ASSERT_OK(blockingWait(opened->sync()));
  const auto originalMtime = opened->inode().mtime;

  const auto maxOffset = std::numeric_limits<size_t>::max();
  ASSERT_ERROR(blockingWait(opened->write("x", maxOffset)), StatusCode::kInvalidArg);
  ASSERT_ERROR(blockingWait(opened->write("xy", maxOffset - 1)), StatusCode::kInvalidArg);
  // A representable range still reaches the existing chunk-index size check.
  ASSERT_ERROR(blockingWait(opened->write("x", maxOffset - 1)), MetaCode::kFileTooLarge);
  ASSERT_OK(blockingWait(opened->sync()));
  EXPECT_EQ(opened->length(), 8);
  EXPECT_EQ(opened->inode().mtime, originalMtime);
  std::string data(8, '!');
  ASSERT_OK(blockingWait(opened->read(data, 0)));
  EXPECT_EQ(data, "original");
  ASSERT_OK(blockingWait(opened->close()));
}

TEST_F(TestFsClient, CanceledPartialWriteStillPublishesLengthOnSyncAndClose) {
  class CancelWriteRetry final : public folly::LogHandler {
   public:
    explicit CancelWriteRetry(folly::CancellationSource &cancellation)
        : cancellation_(cancellation) {}

    void handleMessage(const folly::LogMessage &message, const folly::LogCategory *) override {
      // Cancel after the successful IO completes and before a nonzero retry
      // sleep. A slow first IO can consume the initial backoff entirely.
      if (message.getMessage().find("retrying WriteIO 1/2 remaining ops") != std::string::npos &&
          message.getMessage().find("Waiting 0ms before") == std::string::npos) {
        cancellation_.requestCancellation();
      }
    }
    void flush() override {}
    folly::LogHandlerConfig getConfig() const override { return folly::LogHandlerConfig("cancel_fs_write_retry"); }

   private:
    folly::CancellationSource &cancellation_;
  };

  auto *category = folly::LoggerDB::get().getCategory("src.client.storage.StorageClientImpl.h");
  auto originalHandlers = category->getHandlers();
  const auto originalLevel = category->getLevelInfo();
  SCOPE_EXIT {
    category->replaceHandlers(std::move(originalHandlers));
    folly::LoggerDB::get().setLevel(category, originalLevel.first, originalLevel.second);
  };
  folly::LoggerDB::get().setLevel(category, folly::LogLevel::INFO, false);

  for (bool close : {false, true}) {
    SCOPED_TRACE(close);
    auto opened = blockingWait(client_->open(path(close ? "close" : "sync"), O_CREAT | O_RDWR));
    ASSERT_OK(opened);
    auto &file = *opened;
    const auto originalLayout = file.file().layout;
    SCOPE_EXIT { file.inode().asFile().layout = originalLayout; };
    auto routing = client_->mgmtd_client()->getRoutingInfo()->raw();
    auto firstChain = file.file().getChainId(file.inode(), 0, *routing);
    ASSERT_OK(firstChain);
    const flat::ChainId missingChain{std::numeric_limits<uint32_t>::max()};
    ASSERT_EQ(routing->getChain(missingChain), nullptr);

    // Simulate a partially unavailable layout only in this handle. Meta retains
    // the real layout, so it can discover the first chunk after cancellation.
    auto layout = meta::Layout::newChainList(originalLayout.chunkSize, {*firstChain, missingChain});
    layout.version = originalLayout.version;
    file.inode().asFile().layout = std::move(layout);
    const auto chunkSize = originalLayout.chunkSize.u64();
    std::string data(2 * chunkSize, 'x');
    storage::client::WriteOptions options;
    options.retry().set_init_wait_time(2_s);
    options.retry().set_max_wait_time(2_s);
    options.retry().set_max_retry_time(30_s);
    options.retry().set_retry_permanent_error(true);
    folly::CancellationSource cancellation;
    category->replaceHandlers({std::make_shared<CancelWriteRetry>(cancellation)});
    SCOPE_EXIT { category->replaceHandlers(originalHandlers); };

    EXPECT_THROW(blockingWait(folly::coro::co_withCancellation(cancellation.getToken(), file.write(data, 0, options))),
                 folly::OperationCancelled);
    ASSERT_TRUE(cancellation.isCancellationRequested());
    EXPECT_EQ(file.length(), 0);
    file.inode().asFile().layout = originalLayout;

    ASSERT_OK(blockingWait(close ? file.close() : file.sync()));
    EXPECT_EQ(file.length(), chunkSize);
    data.assign(chunkSize, '!');
    auto read = blockingWait(file.read(data, 0));
    ASSERT_OK(read);
    EXPECT_EQ(*read, chunkSize);
    EXPECT_EQ(data, std::string(chunkSize, 'x'));
    if (!close) ASSERT_OK(blockingWait(file.close()));
  }
}

TEST_F(TestFsClient, ReadsAndWritesSplitAtTheirIndependentStorageByteLimits) {
  auto config = clientConfig();
  // Both limits are smaller than a chunk and the RDMA pool buffer. The read
  // limit is lower, so accidentally reusing the write limit also fails reads.
  config.storage().traffic_control().read().set_max_batch_bytes(17_KB);
  config.storage().traffic_control().write().set_max_batch_bytes(29_KB);
  client::fs::Client limited(config);
  ASSERT_OK(limited.start());
  constexpr uint64_t chunkSize = 64_KB;
  ASSERT_OK(blockingWait(limited.mkdir(path("limited"),
                                       meta::Permission{0755},
                                       false,
                                       meta::Layout::newEmpty(kChainTableId, chunkSize, 1))));
  const auto filename = path("limited") / "file";
  auto opened = blockingWait(limited.open(filename, O_CREAT | O_RDWR));
  ASSERT_OK(opened);
  ASSERT_EQ(opened->file().layout.chunkSize, chunkSize);
  std::string expected(2 * chunkSize + 37, '\0');
  for (size_t i = 0; i < expected.size(); ++i) {
    expected[i] = static_cast<char>((i * 31 + i / chunkSize) % 251);
  }
  ASSERT_OK(blockingWait(opened->write(expected, 0)));
  // One unaligned overwrite crosses multiple IO limits and a chunk boundary.
  const uint64_t offset = chunkSize - 19;
  std::string replacement(chunkSize + 31, '\0');
  for (size_t i = 0; i < replacement.size(); ++i) {
    replacement[i] = static_cast<char>((i * 17 + 73) % 253);
  }
  ASSERT_OK(blockingWait(opened->write(replacement, offset)));
  expected.replace(offset, replacement.size(), replacement);
  ASSERT_OK(blockingWait(opened->close()));

  auto reopened = blockingWait(limited.open(filename));
  ASSERT_OK(reopened);
  std::string data(expected.size() + 128, '!');
  auto read = blockingWait(reopened->read(data, 0));
  ASSERT_OK(read);
  ASSERT_EQ(*read, expected.size());
  EXPECT_EQ(data.substr(0, *read), expected);
  data.assign(chunkSize + 41, '!');
  read = blockingWait(reopened->read(data, chunkSize - 23));
  ASSERT_OK(read);
  ASSERT_EQ(*read, data.size());
  EXPECT_EQ(data, expected.substr(chunkSize - 23, data.size()));
  ASSERT_OK(blockingWait(reopened->close()));
}

TEST_F(TestFsClient, FillZeroCoversShortChunksAndEntireMissingChunks) {
  auto opened = blockingWait(client_->open(path("sparse"), O_CREAT | O_RDWR));
  ASSERT_OK(opened);
  auto &file = *opened;
  const auto chunkSize = file.file().layout.chunkSize;
  const std::string prefix = "prefix";
  const std::string suffix = "suffix";
  const auto suffixOffset = 2 * chunkSize + 23;
  ASSERT_OK(blockingWait(file.write(prefix, 0)));
  ASSERT_OK(blockingWait(file.write(suffix, suffixOffset)));
  ASSERT_OK(blockingWait(file.sync()));

  std::string expected(suffixOffset + suffix.size(), '\0');
  expected.replace(0, prefix.size(), prefix);
  expected.replace(suffixOffset, suffix.size(), suffix);
  std::string data(expected.size(), '!');
  auto read = blockingWait(file.read(data, 0, true));
  ASSERT_OK(read);
  ASSERT_EQ(*read, expected.size());
  EXPECT_EQ(data, expected);

  data.assign(chunkSize + 31, '!');
  read = blockingWait(file.read(data, chunkSize - 7, true));
  ASSERT_OK(read);
  ASSERT_EQ(*read, data.size());
  EXPECT_EQ(data, expected.substr(chunkSize - 7, data.size()));
  data.assign(16, '!');
  ASSERT_ERROR(blockingWait(file.read(data, chunkSize, false)), StorageClientCode::kChunkNotFound);
  // Without fillZero, the first short chunk ends the read; later missing chunks are not reached.
  data.assign(expected.size(), '!');
  read = blockingWait(file.read(data, 0, false));
  ASSERT_OK(read);
  EXPECT_EQ(*read, prefix.size());
  EXPECT_EQ(data.substr(0, *read), prefix);
  ASSERT_OK(blockingWait(file.close()));
}

TEST_F(TestFsClient, ZeroFillRejectsChangedLayoutUntilSync) {
  constexpr uint64_t chunkSize = 64_KB;
  ASSERT_OK(blockingWait(client_->mkdir(path("changed"),
                                        meta::Permission{0755},
                                        false,
                                        meta::Layout::newEmpty(kChainTableId, chunkSize, 1))));
  const auto filename = path("changed") / "file";
  auto writer = blockingWait(client_->open(filename, O_CREAT | O_RDWR));
  ASSERT_OK(writer);
  ASSERT_OK(blockingWait(writer->write("tail", chunkSize)));
  ASSERT_OK(blockingWait(writer->close()));
  auto stale = blockingWait(client_->open(filename));
  ASSERT_OK(stale);

  // Publish a new layout version, as migration does, while retaining a handle to the old one.
  kv::fdb::FDBConfig config;
  config.set_clusterFile(cluster_->fdbClusterFile().string());
  auto context = kv::fdb::FDBContext::create(config);
  // Deliberate fixture mutation in this isolated test cluster.
  tests::UntrackedTestFDBKVEngine engine(context->getDB());
  auto transaction = engine.createReadWriteTransaction();
  auto stored = blockingWait(meta::server::Inode::load(*transaction, stale->inode().id));
  ASSERT_OK(stored);
  ASSERT_TRUE(*stored);
  ++(**stored).asFile().layout.version;
  ASSERT_OK(blockingWait((**stored).store(*transaction)));
  ASSERT_OK(blockingWait(transaction->commit()));
  const std::string expected(chunkSize + 4, 'm');
  auto replacement = blockingWait(client_->open(filename, O_RDWR));
  ASSERT_OK(replacement);
  ASSERT_OK(blockingWait(replacement->write(expected, 0)));
  ASSERT_OK(blockingWait(replacement->close()));

  // The old layout's chunks are missing, but must not read as holes.
  std::string data(expected.size(), '!');
  ASSERT_ERROR(blockingWait(stale->read(data, 0, true)), MetaCode::kInvalidFileLayout);
  ASSERT_OK(blockingWait(stale->sync()));
  auto read = blockingWait(stale->read(data, 0, true));
  ASSERT_OK(read);
  EXPECT_EQ(*read, expected.size());
  EXPECT_EQ(data, expected);
  ASSERT_OK(blockingWait(stale->close()));
}

TEST_F(TestFsClient, StatListRenameAndRemoveExposeTheSameNamespace) {
  auto directory = blockingWait(client_->stat(directory_));
  ASSERT_OK(directory);
  EXPECT_TRUE(directory->isDirectory());
  for (const auto *name : {"alpha", "beta", "gamma"}) {
    auto opened = blockingWait(client_->open(path(name), O_CREAT | O_WRONLY));
    ASSERT_OK(opened);
    ASSERT_OK(blockingWait(opened->write(name, 0)));
    ASSERT_OK(blockingWait(opened->close()));
  }

  std::vector<std::string> names;
  std::string previous;
  for (size_t page = 0; page < 4; ++page) {
    auto listed = blockingWait(client_->list(directory_, previous, 1, true));
    ASSERT_OK(listed);
    // The server may align the page size, so limit is only a hint.
    ASSERT_EQ(listed->inodes.size(), listed->entries.size());
    for (size_t i = 0; i < listed->entries.size(); ++i) {
      EXPECT_GT(listed->entries[i].name, previous);
      names.push_back(listed->entries[i].name);
      EXPECT_TRUE(listed->inodes[i].isFile());
      EXPECT_EQ(listed->inodes[i].asFile().length, listed->entries[i].name.size());
      previous = listed->entries[i].name;
    }
    if (!listed->more) break;
    ASSERT_FALSE(listed->entries.empty());
  }
  EXPECT_EQ(names, (std::vector<std::string>{"alpha", "beta", "gamma"}));

  auto before = blockingWait(client_->stat(path("alpha")));
  ASSERT_OK(before);
  auto renamed = blockingWait(client_->rename(path("alpha"), path("renamed")));
  ASSERT_OK(renamed);
  EXPECT_EQ(renamed->id, before->id);
  ASSERT_ERROR(blockingWait(client_->stat(path("alpha"))), MetaCode::kNotFound);
  auto after = blockingWait(client_->stat(path("renamed"), false));
  ASSERT_OK(after);
  EXPECT_EQ(after->id, before->id);
  EXPECT_EQ(after->asFile().length, 5);

  ASSERT_ERROR(blockingWait(client_->remove(directory_)), MetaCode::kNotEmpty);
  ASSERT_OK(blockingWait(client_->remove(path("renamed"))));
  ASSERT_ERROR(blockingWait(client_->stat(path("renamed"))), MetaCode::kNotFound);
  ASSERT_OK(blockingWait(client_->stat(path("beta"))));
  ASSERT_OK(blockingWait(client_->remove(directory_, true)));
  ASSERT_ERROR(blockingWait(client_->stat(path("beta"))), MetaCode::kNotFound);
  ASSERT_ERROR(blockingWait(client_->stat(directory_)), MetaCode::kNotFound);
}

TEST_F(TestFsClient, MetadataCacheHonorsTtlAndLocalWrites) {
  ASSERT_OK(blockingWait(client_->mkdir(path("cached"), meta::Permission{0755})));
  auto file = blockingWait(client_->open(path("file"), O_CREAT | O_RDWR));
  ASSERT_OK(file);
  ASSERT_OK(blockingWait(file->write("data", 0)));
  ASSERT_OK(blockingWait(file->close()));
  auto startClient = [&](Duration ttl) {
    auto config = clientConfig();
    config.set_metadata_cache_ttl(ttl);
    return std::make_unique<client::fs::Client>(config);
  };
  // Raw metadata operations emulate another client and never invalidate the cache.
  const flat::UserInfo root{flat::Uid{0}, flat::Gid{0}, {}, kFDBToken};
  auto changeMode = [&](client::fs::Client &fsClient, meta::Permission perm) {
    return blockingWait(
        fsClient.meta_client()
            ->setPermission(root, meta::InodeId::root(), path("cached"), false, std::nullopt, std::nullopt, perm));
  };
  auto mode = [&](client::fs::Client &fsClient) {
    return blockingWait(fsClient.stat(path("cached"))).then([](const meta::Inode &inode) { return inode.acl.perm; });
  };

  // An hour-long TTL keeps cache hits independent of CI speed.
  auto cached = startClient(3600_s);
  ASSERT_OK(cached->start());
  ASSERT_RESULT_EQ(meta::Permission{0755}, mode(*cached));
  ASSERT_OK(changeMode(*cached, meta::Permission{0700}));
  ASSERT_RESULT_EQ(meta::Permission{0755}, mode(*cached));
  // Read-only handles keep the cache; writable opens and published writes invalidate it.
  auto reader = blockingWait(cached->open(path("file")));
  ASSERT_OK(reader);
  std::string data(4, '!');
  ASSERT_RESULT_EQ(4, blockingWait(reader->read(data, 0)));
  ASSERT_OK(blockingWait(reader->close()));
  ASSERT_RESULT_EQ(meta::Permission{0755}, mode(*cached));
  auto writer = blockingWait(cached->open(path("file"), O_RDWR));
  ASSERT_OK(writer);
  ASSERT_RESULT_EQ(meta::Permission{0700}, mode(*cached));
  ASSERT_OK(changeMode(*cached, meta::Permission{0711}));
  ASSERT_OK(blockingWait(writer->write("more", 4)));
  ASSERT_OK(blockingWait(writer->close()));
  ASSERT_RESULT_EQ(meta::Permission{0711}, mode(*cached));

  // Entries expire once the TTL has passed since their query was issued.
  auto expiring = startClient(100_ms);
  ASSERT_OK(expiring->start());
  ASSERT_RESULT_EQ(meta::Permission{0711}, mode(*expiring));
  ASSERT_OK(changeMode(*expiring, meta::Permission{0755}));
  std::this_thread::sleep_for(std::chrono::milliseconds(300));
  ASSERT_RESULT_EQ(meta::Permission{0755}, mode(*expiring));

  // A zero TTL disables caching.
  auto uncached = startClient(0_s);
  ASSERT_OK(uncached->start());
  ASSERT_RESULT_EQ(meta::Permission{0755}, mode(*uncached));
  ASSERT_OK(changeMode(*uncached, meta::Permission{0700}));
  ASSERT_RESULT_EQ(meta::Permission{0700}, mode(*uncached));
}

TEST_F(TestFsClient, FileIoUsesAutomaticallyRefreshedRoutingAfterClientStartup) {
  const flat::ChainTableId newTable{2};
  auto startupRouting = client_->mgmtd_client()->getRoutingInfo()->raw();
  ASSERT_TRUE(startupRouting);
  ASSERT_EQ(startupRouting->getChainTable(newTable), nullptr);
  ASSERT_OK(cluster_->createTargetsAndChainTable(newTable));
  ASSERT_TRUE(cluster_->waitStorageTargetStatus(cluster_->targetIds()));
  // Observe only the background subscriber; a forced refresh would hide a
  // regression in the native client's default auto-refresh configuration.
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while (!client_->mgmtd_client()->getRoutingInfo()->raw()->getChainTable(newTable) &&
         std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  ASSERT_NE(client_->mgmtd_client()->getRoutingInfo()->raw()->getChainTable(newTable), nullptr);

  const auto layout = meta::Layout::newEmpty(newTable, 64_KB, 1);
  ASSERT_OK(blockingWait(client_->mkdir(path("new-table"), meta::Permission{0755}, false, layout)));
  const auto filename = path("new-table") / "file";
  auto opened = [&]() -> Result<client::fs::File> {
    for (size_t attempt = 0;; ++attempt) {
      auto result = blockingWait(client_->open(filename, O_CREAT | O_RDWR));
      if (result || result.error().code() != MetaCode::kInvalidFileLayout || attempt == 40) return result;
      // Only wait for Meta's own routing subscriber to observe this new table.
      // Once allocated, failures from the fs client's IO path are never retried
      // here: a pinned startup snapshot must fail this regression.
      std::this_thread::sleep_for(std::chrono::milliseconds(250));
    }
  }();
  ASSERT_OK(opened);
  EXPECT_EQ(opened->file().layout.tableId, newTable);
  ASSERT_EQ(startupRouting->getChainTable(newTable), nullptr);
  ASSERT_OK(blockingWait(opened->write("new routing works", 0)));
  ASSERT_OK(blockingWait(opened->sync()));
  std::string data(64, '!');
  auto read = blockingWait(opened->read(data, 0));
  ASSERT_OK(read);
  EXPECT_EQ(data.substr(0, *read), "new routing works");
  ASSERT_OK(blockingWait(opened->close()));
}

TEST_F(TestFsClient, SyncAndCloseDoNotChangeMtimeWithoutNewWrites) {
  auto opened = blockingWait(client_->open(path("file"), O_CREAT | O_RDWR));
  ASSERT_OK(opened);
  ASSERT_OK(blockingWait(opened->write("content", 0)));
  ASSERT_OK(blockingWait(opened->sync()));
  auto metadata = blockingWait(client_->stat(path("file")));
  ASSERT_OK(metadata);
  const auto writtenMtime = metadata->mtime;

  // Meta rounds timestamps to one second by default. Advance past that boundary
  // so an erroneous use of the sync/close time cannot pass by coincidence.
  std::this_thread::sleep_for(std::chrono::milliseconds(1100));
  ASSERT_OK(blockingWait(opened->sync()));
  metadata = blockingWait(client_->stat(path("file")));
  ASSERT_OK(metadata);
  EXPECT_EQ(metadata->mtime, writtenMtime);
  ASSERT_OK(blockingWait(opened->close()));
  metadata = blockingWait(client_->stat(path("file")));
  ASSERT_OK(metadata);
  EXPECT_EQ(metadata->mtime, writtenMtime);
}

TEST_F(TestFsClient, ClientOwnsConfigAndRestartsAfterStop) {
  // The temporary configuration dies at the end of this statement, before start().
  client::fs::Client client{clientConfig()};
  ASSERT_OK(client.start());
  {
    auto file = blockingWait(client.open(path("file"), O_CREAT | O_RDWR));
    ASSERT_OK(file);
    ASSERT_OK(blockingWait(file->write("survives restart", 0)));
    ASSERT_OK(blockingWait(file->sync()));
    client.stop();
  }  // Dropping the unclosed writable handle must not block on the stopped runtime.

  ASSERT_OK(client.start());
  auto file = blockingWait(client.open(path("file")));
  ASSERT_OK(file);
  std::string data(64, '!');
  auto read = blockingWait(file->read(data, 0));
  ASSERT_OK(read);
  EXPECT_EQ(data.substr(0, *read), "survives restart");
  ASSERT_OK(blockingWait(file->close()));
  client.stop();
}

using BlobDirectory = blobdir::BlobDirectory;
using PutSession = BlobDirectory::PutSession;
using client::fs::BlobPut;
const flat::UserInfo kBlobUser{flat::Uid{0}, flat::Gid{0}, {}, kFDBToken};

// Tests provide registered IO memory; the protocol owns staging and publication.
CoTryTask<Void> writeBlob(BlobPut &put, std::string_view data, uint64_t offset = 0) {
  CO_RETURN_ON_ERROR(co_await put.check()());
  storage::client::IOBuffer buffer(net::RDMABuf::allocate(std::max<size_t>(1, data.size())));
  if (!buffer.data()) co_return makeError(StorageClientCode::kMemoryError);
  if (!data.empty()) std::memcpy(buffer.data(), data.data(), data.size());
  co_return co_await put.session().write(offset, buffer.data(), data.size(), &buffer);
}

// One-shot data preparation only; tests retain PutSession when checking its lifecycle.
CoTryTask<BlobDirectory::BlobAttr> publishBlob(client::fs::Client &client,
                                               const meta::Inode &inode,
                                               std::string_view name,
                                               std::string_view data,
                                               const flat::UserInfo &user = kBlobUser) {
  auto put = co_await client.begin_blob_put(user,
                                            inode.id,
                                            inode.asDirectory().layout,
                                            std::string(name),
                                            BlobDirectory::PutMode::kReplace);
  CO_RETURN_ON_ERROR(put);
  const auto &check = put->check();
  auto written = co_await writeBlob(*put, data);
  if (!written) {
    co_await put->session().abort();
    co_return makeError(written.error());
  }
  auto ready = co_await check();
  if (!ready) {
    co_await put->session().abort();
    co_return makeError(ready.error());
  }
  auto committed = co_await put->session().commit(check);
  CO_RETURN_ON_ERROR(committed);
  if (!std::holds_alternative<PutSession::Published>(*committed)) co_return makeError(StorageClientCode::kStaleVersion);
  co_return put->session().attr();
}

TEST_F(TestFsClient, BlobDirectoryPublishesCompleteWritesAndReadsRanges) {
  auto inode = blobDirectoryInode("blobs");
  ASSERT_OK(inode);
  auto blobs = client_->blob_client();
  ASSERT_OK(blobs);
  const auto &layout = inode->asDirectory().layout;
  auto put = blockingWait(
      client_->begin_blob_put(kBlobUser, inode->id, layout, "data", BlobDirectory::PutMode::kFailIfExists));
  ASSERT_OK(put);
  const auto &check = put->check();
  auto task = PutSession::PreIndexCheck(check)();
  ASSERT_OK(blockingWait(std::move(task)));  // callback temporary was already destroyed
  std::string expected(3 * 4_KB + 137, '\0');
  for (size_t i = 0; i < expected.size(); ++i) expected[i] = char(i % 251);
  ASSERT_OK(blockingWait(writeBlob(*put, std::string_view(expected).substr(0, 123))));
  ASSERT_OK(blockingWait(writeBlob(*put, std::string_view(expected).substr(123), 123)));
  EXPECT_EQ(put->session().size(), expected.size());
  auto pending = blockingWait((*blobs)->statBlob(kBlobUser, inode->id, layout, "data"));
  ASSERT_OK(pending);
  EXPECT_FALSE(*pending);
  ASSERT_OK(blockingWait(check()));
  auto committed = blockingWait(put->session().commit(check));
  ASSERT_OK(committed);
  EXPECT_TRUE(std::holds_alternative<PutSession::Published>(*committed));
  auto attr = blockingWait((*blobs)->statBlob(kBlobUser, inode->id, layout, "data"));
  ASSERT_OK(attr);
  ASSERT_TRUE(*attr);
  EXPECT_EQ((**attr).length, expected.size());
  EXPECT_EQ((**attr).putUuid, put->session().putUuid());
  storage::client::IOBuffer buffer(net::RDMABuf::allocate(expected.size() + 64));
  ASSERT_NE(buffer.data(), nullptr);
  ASSERT_OK(blockingWait(client_->check_blob_directory(kBlobUser, inode->id, meta::AccessType::EXEC, layout)));
  for (auto [offset, length] : std::vector<std::pair<uint64_t, uint64_t>>{{0, expected.size() + 64},
                                                                          {4_KB - 17, 93},
                                                                          {expected.size() - 31, 200},
                                                                          {expected.size(), 16}}) {
    auto read = blockingWait(
        (*blobs)->readBlob(kBlobUser, inode->id, layout, "data", **attr, offset, buffer.data(), length, &buffer));
    ASSERT_OK(read);
    EXPECT_EQ(*read, std::min<uint64_t>(length, expected.size() - offset));
    EXPECT_EQ(std::string(reinterpret_cast<char *>(buffer.data()), *read), expected.substr(offset, *read));
  }
  // The put gate checks the whole-chunk commit budget; read checks do not.
  auto config = clientConfig();
  config.storage().traffic_control().write().set_max_batch_bytes(2_KB);
  client::fs::Client limited(config);
  ASSERT_OK(limited.start());
  ASSERT_ERROR(
      blockingWait(limited.begin_blob_put(kBlobUser, inode->id, layout, "denied", BlobDirectory::PutMode::kReplace)),
      StatusCode::kInvalidArg);
  ASSERT_OK(blockingWait(limited.check_blob_directory(kBlobUser, inode->id, meta::AccessType::EXEC)));
  config.storage().traffic_control().write().set_max_batch_bytes(layout.chunkSize.u32());
  client::fs::Client boundary(config);
  ASSERT_OK(boundary.start());
  auto allowed =
      blockingWait(boundary.begin_blob_put(kBlobUser, inode->id, layout, "allowed", BlobDirectory::PutMode::kReplace));
  ASSERT_OK(allowed);
  ASSERT_OK(blockingWait(allowed->session().abort()));
}

// A directory stamped with a newer, incompatible format is
// refused before any object is addressed: client operations and the meta rmdir probe fail
// with kNotSupported (EOPNOTSUPP) and the directory survives.
TEST_F(TestFsClient, BlobDirectoryNewerFormatRejected) {
  auto inode = blobDirectoryInode("blobs");
  ASSERT_OK(inode);
  const auto &layout = inode->asDirectory().layout;

  kv::fdb::FDBConfig config;
  config.set_clusterFile(cluster_->fdbClusterFile().string());
  auto context = kv::fdb::FDBContext::create(config);
  // Deliberate fixture mutation in this isolated test cluster.
  tests::UntrackedTestFDBKVEngine engine(context->getDB());
  auto setFormat = [&](uint8_t version) {
    auto transaction = engine.createReadWriteTransaction();
    auto stored = blockingWait(meta::server::Inode::load(*transaction, inode->id));
    ASSERT_OK(stored);
    ASSERT_TRUE(*stored && (**stored).isBlobDir());
    (**stored).asDirectory().blobDir->formatVersion = version;
    ASSERT_OK(blockingWait((**stored).store(*transaction)));
    ASSERT_OK(blockingWait(transaction->commit()));
  };
  setFormat(meta::BlobDirInfo::kCurrentFormatVersion + 1);

  ASSERT_ERROR(blockingWait(client_->check_blob_directory(kBlobUser, inode->id, meta::AccessType::EXEC)),
               StatusCode::kNotSupported);
  ASSERT_ERROR(blockingWait(client_->scan_blobs(kBlobUser, inode->id)), StatusCode::kNotSupported);
  ASSERT_ERROR(
      blockingWait(client_->begin_blob_put(kBlobUser, inode->id, layout, "data", BlobDirectory::PutMode::kReplace)),
      StatusCode::kNotSupported);
  ASSERT_ERROR(blockingWait(client_->meta_client()->remove(kBlobUser, meta::InodeId::root(), path("blobs"), false)),
               StatusCode::kNotSupported);

  setFormat(meta::BlobDirInfo::kCurrentFormatVersion);
  ASSERT_OK(blockingWait(client_->check_blob_directory(kBlobUser, inode->id, meta::AccessType::EXEC)));
  ASSERT_OK(blockingWait(client_->meta_client()->remove(kBlobUser, meta::InodeId::root(), path("blobs"), false)));
}

// Data layouts: puts follow the directory's latest data layout
// and record it; reads and removal use the recorded layout; rmdir still probes the index layout.
TEST_F(TestFsClient, BlobDirectoryDataLayouts) {
  auto inode = blobDirectoryInode("blobs");
  ASSERT_OK(inode);
  auto blobs = client_->blob_client();
  ASSERT_OK(blobs);
  const auto &layout = inode->asDirectory().layout;
  auto indexChains = layout.getChainIndexList();
  ASSERT_FALSE(indexChains.empty());
  // a different stripe over the same table
  auto dataLayout = meta::Layout::newChainList(layout.tableId,
                                               layout.tableVersion,
                                               layout.chunkSize,
                                               {indexChains.back(), indexChains.front()});
  ASSERT_NE(dataLayout, layout);

  kv::fdb::FDBConfig config;
  config.set_clusterFile(cluster_->fdbClusterFile().string());
  auto context = kv::fdb::FDBContext::create(config);
  // Deliberate fixture mutation in this isolated test cluster: meta has no setter yet.
  tests::UntrackedTestFDBKVEngine engine(context->getDB());
  {
    auto transaction = engine.createReadWriteTransaction();
    auto stored = blockingWait(meta::server::Inode::load(*transaction, inode->id));
    ASSERT_OK(stored);
    ASSERT_TRUE(*stored && (**stored).isBlobDir());
    (**stored).asDirectory().blobDir->dataLayouts.push_back(dataLayout);
    ASSERT_OK(blockingWait((**stored).store(*transaction)));
    ASSERT_OK(blockingWait(transaction->commit()));
  }

  std::string expected(2 * layout.chunkSize.u64() + 77, '\0');
  for (size_t i = 0; i < expected.size(); ++i) expected[i] = char(i % 241);
  auto published = blockingWait(publishBlob(*client_, *inode, "data", expected));
  ASSERT_OK(published);
  EXPECT_EQ(published->dataLayout, dataLayout);
  auto attr = blockingWait((*blobs)->statBlob(kBlobUser, inode->id, layout, "data"));
  ASSERT_OK(attr);
  ASSERT_TRUE(*attr);
  EXPECT_EQ((**attr).putUuid, published->putUuid);
  EXPECT_EQ((**attr).dataLayout, dataLayout);
  storage::client::IOBuffer buffer(net::RDMABuf::allocate(expected.size()));
  ASSERT_NE(buffer.data(), nullptr);
  auto read = blockingWait(
      (*blobs)->readBlob(kBlobUser, inode->id, layout, "data", **attr, 0, buffer.data(), expected.size(), &buffer));
  ASSERT_OK(read);
  EXPECT_EQ(std::string(reinterpret_cast<char *>(buffer.data()), *read), expected);

  auto scan = blockingWait(client_->scan_blobs(kBlobUser, inode->id));
  ASSERT_OK(scan);
  auto entries = blockingWait(scan->next());
  ASSERT_OK(entries);
  ASSERT_EQ(entries->size(), 1);
  EXPECT_EQ((*entries)[0].dataLayout, dataLayout);

  ASSERT_ERROR(blockingWait(client_->meta_client()->remove(kBlobUser, meta::InodeId::root(), path("blobs"), false)),
               MetaCode::kNotEmpty);
  auto removed = blockingWait((*blobs)->removeBlob(kBlobUser, inode->id, layout, "data"));
  ASSERT_OK(removed);
  EXPECT_EQ(*removed, published->putUuid);
  ASSERT_OK(blockingWait(client_->meta_client()->remove(kBlobUser, meta::InodeId::root(), path("blobs"), false)));
}

TEST_F(TestFsClient, BlobDirectoryEmptyObjectsAndReplacementAreAtomic) {
  auto inode = blobDirectoryInode("blobs");
  ASSERT_OK(inode);
  auto blobs = client_->blob_client();
  ASSERT_OK(blobs);
  const auto &layout = inode->asDirectory().layout;
  auto empty = blockingWait(publishBlob(*client_, *inode, "empty", ""));
  ASSERT_OK(empty);
  EXPECT_EQ(empty->length, 0);
  auto original = blockingWait(publishBlob(*client_, *inode, "data", "original"));
  ASSERT_OK(original);
  auto exclusive = blockingWait(
      client_->begin_blob_put(kBlobUser, inode->id, layout, "data", BlobDirectory::PutMode::kFailIfExists));
  ASSERT_OK(exclusive);
  auto rejected = blockingWait(exclusive->session().commit(exclusive->check()));
  ASSERT_FALSE(rejected);
  EXPECT_TRUE(BlobDirectory::isAlreadyExists(rejected.error().code()));
  auto replacement = blockingWait(
      client_->begin_blob_put(kBlobUser, inode->id, layout, "data", BlobDirectory::PutMode::kReplace, *original));
  ASSERT_OK(replacement);
  const auto &check = replacement->check();
  ASSERT_OK(blockingWait(writeBlob(*replacement, "new")));
  auto before = blockingWait((*blobs)->statBlob(kBlobUser, inode->id, layout, "data"));
  ASSERT_OK(before);
  ASSERT_TRUE(*before);
  EXPECT_EQ((**before).putUuid, original->putUuid);
  ASSERT_OK(blockingWait(check()));
  auto committed = blockingWait(replacement->session().commit(check));
  ASSERT_OK(committed);
  EXPECT_TRUE(std::holds_alternative<PutSession::Published>(*committed));
  auto after = blockingWait((*blobs)->statBlob(kBlobUser, inode->id, layout, "data"));
  ASSERT_OK(after);
  ASSERT_TRUE(*after);
  EXPECT_EQ((**after).length, 3);
  EXPECT_EQ((**after).putUuid, replacement->session().putUuid());
  storage::client::IOBuffer buffer(net::RDMABuf::allocate(16));
  ASSERT_NE(buffer.data(), nullptr);
  ASSERT_OK(blockingWait(client_->check_blob_directory(kBlobUser, inode->id, meta::AccessType::EXEC, layout)));
  ASSERT_RESULT_EQ(
      3,
      blockingWait((*blobs)->readBlob(kBlobUser, inode->id, layout, "data", **after, 0, buffer.data(), 16, &buffer)));
  EXPECT_EQ(std::string(reinterpret_cast<char *>(buffer.data()), 3), "new");
  auto old =
      blockingWait((*blobs)->readBlob(kBlobUser, inode->id, layout, "data", *original, 0, buffer.data(), 16, &buffer));
  if (old) {
    EXPECT_EQ(*old, 8);
    EXPECT_EQ(std::string(reinterpret_cast<char *>(buffer.data()), *old), "original");
  } else {
    EXPECT_EQ(old.error().code(), StorageClientCode::kStaleVersion);
  }
}

TEST_F(TestFsClient, BlobDirectorySupersededCommitReturnsProtocolOutcome) {
  auto inode = blobDirectoryInode("blobs");
  ASSERT_OK(inode);
  auto blobs = client_->blob_client();
  ASSERT_OK(blobs);
  const auto &layout = inode->asDirectory().layout;
  auto original = blockingWait(publishBlob(*client_, *inode, "data", "original"));
  ASSERT_OK(original);
  auto superseded = blockingWait(
      client_->begin_blob_put(kBlobUser, inode->id, layout, "data", BlobDirectory::PutMode::kReplace, *original));
  ASSERT_OK(superseded);
  const auto &check = superseded->check();
  ASSERT_OK(blockingWait(writeBlob(*superseded, std::string(4_KB + 31, 's'))));
  client::fs::Client concurrent(clientConfig());
  ASSERT_OK(concurrent.start());
  auto other = concurrent.blob_client();
  ASSERT_OK(other);
  auto intermediate = blockingWait(publishBlob(concurrent, *inode, "data", "intermediate"));
  ASSERT_OK(intermediate);
  auto winner = blockingWait(
      concurrent.begin_blob_put(kBlobUser, inode->id, layout, "data", BlobDirectory::PutMode::kReplace, *intermediate));
  ASSERT_OK(winner);
  const auto &winnerCheck = winner->check();
  ASSERT_OK(blockingWait(writeBlob(*winner, "winner")));

  class ReplaceBeforeRetry final : public folly::LogHandler {
   public:
    ReplaceBeforeRetry(folly::RequestContext *context, PutSession &winner, PutSession::PreIndexCheck check)
        : context_(context),
          winner_(winner),
          check_(std::move(check)) {}
    void handleMessage(const folly::LogMessage &message, const folly::LogCategory *) override {
      if (folly::RequestContext::try_get() != context_ || fired) return;
      if (message.getMessage().find("Selected routing target for operation MultiUpdateIO ") != std::string::npos &&
          ++attempts == 2) {
        fired = true;
        auto checked = blockingWait(check_());
        result = checked ? blockingWait(winner_.commit(check_)) : makeError(checked.error());
      }
    }
    void flush() override {}
    folly::LogHandlerConfig getConfig() const override { return folly::LogHandlerConfig("replace_blob_before_retry"); }
    bool fired = false;
    unsigned attempts = 0;
    Result<PutSession::CommitResult> result = makeError(StatusCode::kIOError, "replacement hook did not run");

   private:
    folly::RequestContext *const context_;
    PutSession &winner_;
    PutSession::PreIndexCheck check_;
  };
  auto *category = folly::LoggerDB::get().getCategory("src.client.storage.StorageClientImpl.cc");
  auto originalHandlers = category->getHandlers();
  const auto originalLevel = category->getLevelInfo();
  SCOPE_EXIT {
    category->replaceHandlers(std::move(originalHandlers));
    folly::LoggerDB::get().setLevel(category, originalLevel.first, originalLevel.second);
  };
  folly::RequestContextScopeGuard contextGuard;
  auto hook = std::make_shared<ReplaceBeforeRetry>(folly::RequestContext::try_get(), winner->session(), winnerCheck);
  category->replaceHandlers({hook});
  folly::LoggerDB::get().setLevel(category, folly::LogLevel::DBG7, false);
  ASSERT_OK(blockingWait(check()));
  auto committed = blockingWait(superseded->session().commit(check));
  ASSERT_OK(committed);
  EXPECT_TRUE(std::holds_alternative<PutSession::Superseded>(*committed));
  ASSERT_TRUE(hook->fired);
  ASSERT_EQ(hook->attempts, 2);
  ASSERT_OK(hook->result);
  EXPECT_TRUE(std::holds_alternative<PutSession::Published>(*hook->result));
  auto current = blockingWait((*blobs)->statBlob(kBlobUser, inode->id, layout, "data"));
  ASSERT_OK(current);
  ASSERT_TRUE(*current);
  EXPECT_EQ((**current).putUuid, winner->session().putUuid());
  EXPECT_EQ((**current).length, 6);
}

TEST_F(TestFsClient, BlobDirectoryExplicitAbortDoesNotPublish) {
  auto inode = blobDirectoryInode("blobs");
  ASSERT_OK(inode);
  auto blobs = client_->blob_client();
  ASSERT_OK(blobs);
  const auto &layout = inode->asDirectory().layout;
  auto put = blockingWait(
      client_->begin_blob_put(kBlobUser, inode->id, layout, "abandoned", BlobDirectory::PutMode::kFailIfExists));
  ASSERT_OK(put);
  ASSERT_OK(blockingWait(writeBlob(*put, std::string(4_KB + 37, 'a'))));
  ASSERT_OK(blockingWait(put->session().abort()));
  auto missing = blockingWait((*blobs)->statBlob(kBlobUser, inode->id, layout, "abandoned"));
  ASSERT_OK(missing);
  EXPECT_FALSE(*missing);
}

TEST_F(TestFsClient, BlobDirectoryListingAndUnlinkUseTheStorageNamespace) {
  auto inode = blobDirectoryInode("blobs");
  ASSERT_OK(inode);
  auto blobs = client_->blob_client();
  ASSERT_OK(blobs);
  const auto &layout = inode->asDirectory().layout;
  const std::set<std::string> expected{"a", "aa", "aaa", "b", "bb", "c", "中文"};
  for (const auto &name : expected) ASSERT_OK(blockingWait(publishBlob(*client_, *inode, name, name)));
  ASSERT_OK(blockingWait(client_->check_blob_directory(kBlobUser, inode->id, meta::AccessType::READ, layout)));
  auto listed = blockingWait((*blobs)->listBlobs(kBlobUser, inode->id, layout));
  ASSERT_OK(listed);
  std::set<std::string> found;
  for (const auto &entry : *listed) EXPECT_TRUE(found.insert(entry.name).second);
  EXPECT_EQ(found, expected);
  auto metaList = blockingWait(client_->list(path("blobs")));
  ASSERT_OK(metaList);
  EXPECT_TRUE(metaList->entries.empty());
  ASSERT_ERROR(blockingWait(client_->remove(path("blobs"))), MetaCode::kNotEmpty);
  for (const auto &name : expected) {
    ASSERT_OK(
        blockingWait(client_->check_blob_directory(kBlobUser,
                                                   inode->id,
                                                   meta::AccessType(meta::AccessType::WRITE | meta::AccessType::EXEC),
                                                   layout,
                                                   true)));
    auto removed = blockingWait((*blobs)->removeBlob(kBlobUser, inode->id, layout, name));
    ASSERT_OK(removed);
    EXPECT_TRUE(*removed);
  }
  auto missing = blockingWait((*blobs)->removeBlob(kBlobUser, inode->id, layout, "a"));
  ASSERT_OK(missing);
  EXPECT_FALSE(*missing);
  ASSERT_OK(blockingWait(client_->remove(path("blobs"))));
  ASSERT_ERROR(blockingWait(client_->check_blob_directory(kBlobUser, inode->id, meta::AccessType::EXEC)),
               MetaCode::kNotFound);
}

TEST_F(TestFsClient, BlobDirectoryScansPageIndependentlyAcrossChains) {
  auto inode = blobDirectoryInode("blobs");
  ASSERT_OK(inode);
  auto blobs = client_->blob_client();
  ASSERT_OK(blobs);
  std::set<std::string>
      names{"a", "aa", "aaa", "b", "中文", std::string("a\x80", 2), std::string("\xffz", 2), std::string(255, 'n')};
  for (size_t i = 0; i < 24; ++i) names.insert("blob-" + std::to_string(i) + std::string(i % 5, 'x'));
  std::map<std::string, BlobDirectory::BlobAttr> expected;
  for (const auto &name : names) {
    auto attr = blockingWait(publishBlob(*client_, *inode, name, name));
    ASSERT_OK(attr);
    expected.emplace(name, *attr);
  }
  auto first = blockingWait(client_->scan_blobs(kBlobUser, inode->id));
  auto second = blockingWait(client_->scan_blobs(kBlobUser, inode->id));
  ASSERT_OK(first);
  ASSERT_OK(second);
  ASSERT_ERROR(blockingWait(first->next(0)), StatusCode::kInvalidArg);
  auto initial = blockingWait(first->next(1));
  ASSERT_OK(initial);
  ASSERT_EQ(initial->size(), 1);
  EXPECT_EQ(initial->front().length, expected.at(initial->front().name).length);
  EXPECT_EQ(initial->front().putUuid, expected.at(initial->front().name).putUuid);
  auto moved = std::move(*first);
  client::fs::BlobScan *scans[]{&moved, &*second};
  std::set<std::string> found[2];
  found[0].insert(initial->front().name);
  bool done[2]{};
  for (size_t round = 0; !done[0] || !done[1]; ++round) {
    ASSERT_LE(round, expected.size());
    for (size_t i = 0; i < 2; ++i) {
      if (done[i]) continue;
      const size_t limit = 1 + (round + i) % 5;
      auto page = blockingWait(scans[i]->next(limit));
      ASSERT_OK(page);
      EXPECT_LE(page->size(), limit);
      done[i] = page->empty();
      for (const auto &entry : *page) {
        auto wanted = expected.find(entry.name);
        ASSERT_NE(wanted, expected.end());
        EXPECT_TRUE(found[i].insert(entry.name).second);
        EXPECT_EQ(entry.length, wanted->second.length);
        EXPECT_EQ(entry.putUuid, wanted->second.putUuid);
      }
    }
  }
  EXPECT_EQ(found[0], names);
  EXPECT_EQ(found[1], names);
  ASSERT_ERROR(blockingWait(moved.next(0)), StatusCode::kInvalidArg);
  for (auto *scan : scans) {
    auto eof = blockingWait(scan->next());
    ASSERT_OK(eof);
    EXPECT_TRUE(eof->empty());
  }
}

TEST_F(TestFsClient, BlobDirectoryScanRechecksPermissionsWithoutLosingProgress) {
  const flat::UserInfo reader{flat::Uid{10101}, flat::Gid{10101}, {}, kFDBToken};
  auto inode = blobDirectoryInode("blobs");
  ASSERT_OK(inode);
  auto blobs = client_->blob_client();
  ASSERT_OK(blobs);
  const std::set<std::string> expected{"a", "bb", "ccc"};
  for (const auto &name : expected) ASSERT_OK(blockingWait(publishBlob(*client_, *inode, name, "")));
  auto scan = blockingWait(client_->scan_blobs(reader, inode->id));
  ASSERT_OK(scan);
  auto page = blockingWait(scan->next(1));
  ASSERT_OK(page);
  ASSERT_EQ(page->size(), 1);
  std::set<std::string> found{page->front().name};
  auto permission = [&](mode_t mode) {
    return blockingWait(client_->meta_client()->setPermission(kBlobUser,
                                                              meta::InodeId::root(),
                                                              path("blobs"),
                                                              false,
                                                              std::nullopt,
                                                              std::nullopt,
                                                              meta::Permission{mode}));
  };
  ASSERT_OK(permission(0700));
  ASSERT_ERROR(blockingWait(scan->next(1)), MetaCode::kNoPermission);
  ASSERT_OK(permission(0755));
  for (size_t round = 0;; ++round) {
    ASSERT_LE(round, expected.size());
    page = blockingWait(scan->next(1));
    ASSERT_OK(page);
    if (page->empty()) break;
    EXPECT_TRUE(found.insert(page->front().name).second);
  }
  EXPECT_EQ(found, expected);
  ASSERT_OK(permission(0700));
  ASSERT_ERROR(blockingWait(scan->next()), MetaCode::kNoPermission);
  ASSERT_OK(permission(0755));
  page = blockingWait(scan->next());
  ASSERT_OK(page);
  EXPECT_TRUE(page->empty());
}

TEST_F(TestFsClient, BlobDirectoryScanEofIsStickyButStillChecksLiveness) {
  auto inode = blobDirectoryInode("blobs");
  ASSERT_OK(inode);
  auto blobs = client_->blob_client();
  ASSERT_OK(blobs);
  auto scan = blockingWait(client_->scan_blobs(kBlobUser, inode->id));
  ASSERT_OK(scan);
  auto page = blockingWait(scan->next());
  ASSERT_OK(page);
  ASSERT_TRUE(page->empty());
  ASSERT_OK(blockingWait(publishBlob(*client_, *inode, "later", "")));
  page = blockingWait(scan->next());
  ASSERT_OK(page);
  EXPECT_TRUE(page->empty());
  auto fresh = blockingWait(client_->scan_blobs(kBlobUser, inode->id));
  ASSERT_OK(fresh);
  page = blockingWait(fresh->next(1));
  ASSERT_OK(page);
  ASSERT_EQ(page->size(), 1);
  EXPECT_EQ(page->front().name, "later");
  ASSERT_OK(blockingWait(client_->remove(path("blobs"), true)));
  ASSERT_ERROR(blockingWait(scan->next()), MetaCode::kNotFound);
  ASSERT_ERROR(blockingWait(fresh->next()), MetaCode::kNotFound);
  auto live = blobDirectoryInode("live");
  ASSERT_OK(live);
  client::fs::Client isolated{clientConfig()};
  ASSERT_OK(isolated.start());
  auto stopped = blockingWait(isolated.scan_blobs(kBlobUser, live->id));
  ASSERT_OK(stopped);
  page = blockingWait(stopped->next());
  ASSERT_OK(page);
  ASSERT_TRUE(page->empty());
  isolated.stop();
  ASSERT_ERROR(blockingWait(stopped->next()), StatusCode::kIOError);
  ASSERT_ERROR(isolated.blob_client(), StatusCode::kIOError);
}

TEST_F(TestFsClient, BlobDirectoryPermissionsAreIdentityScopedAndRecheckedBeforeCommit) {
  const flat::UserInfo alice{flat::Uid{10101}, flat::Gid{10101}, {}, kFDBToken};
  const flat::UserInfo bob{flat::Uid{10102}, flat::Gid{10102}, {}, kFDBToken};
  auto inode = blobDirectoryInode("private", meta::Permission{0700});
  ASSERT_OK(inode);
  const auto &layout = inode->asDirectory().layout;
  const auto writeAccess = meta::AccessType(meta::AccessType::WRITE | meta::AccessType::EXEC);
  auto permission = [&](mode_t mode) {
    return blockingWait(client_->meta_client()->setPermission(kBlobUser,
                                                              meta::InodeId::root(),
                                                              path("private"),
                                                              false,
                                                              alice.uid,
                                                              alice.gid,
                                                              meta::Permission{mode}));
  };
  ASSERT_OK(permission(0700));
  for (auto access : {meta::AccessType::EXEC, meta::AccessType::READ, writeAccess}) {
    ASSERT_ERROR(blockingWait(client_->check_blob_directory(bob, inode->id, access, layout)), MetaCode::kNoPermission);
  }
  auto blobs = client_->blob_client();
  ASSERT_OK(blobs);
  ASSERT_OK(blockingWait(publishBlob(*client_, *inode, "known", "known name", alice)));
  auto put =
      blockingWait(client_->begin_blob_put(alice, inode->id, layout, "revoked", BlobDirectory::PutMode::kFailIfExists));
  ASSERT_OK(put);
  const auto &check = put->check();
  ASSERT_OK(blockingWait(writeBlob(*put, std::string(4_KB + 31, 'a'))));
  ASSERT_OK(permission(0500));
  ASSERT_ERROR(blockingWait(put->session().commit(check)), MetaCode::kNoPermission);
  auto missing = blockingWait((*blobs)->statBlob(alice, inode->id, layout, "revoked"));
  ASSERT_OK(missing);
  EXPECT_FALSE(*missing);
  ASSERT_ERROR(blockingWait(check()), MetaCode::kNoPermission);
  ASSERT_OK(permission(0111));
  ASSERT_OK(blockingWait(client_->check_blob_directory(bob, inode->id, meta::AccessType::EXEC, layout)));
  ASSERT_ERROR(blockingWait(client_->check_blob_directory(bob, inode->id, meta::AccessType::READ, layout)),
               MetaCode::kNoPermission);
  auto known = blockingWait((*blobs)->statBlob(bob, inode->id, layout, "known"));
  ASSERT_OK(known);
  ASSERT_TRUE(*known);
  storage::client::IOBuffer buffer(net::RDMABuf::allocate(32));
  ASSERT_NE(buffer.data(), nullptr);
  ASSERT_RESULT_EQ(
      10,
      blockingWait((*blobs)->readBlob(bob, inode->id, layout, "known", **known, 0, buffer.data(), 32, &buffer)));
  EXPECT_EQ(std::string(reinterpret_cast<char *>(buffer.data()), 10), "known name");
  ASSERT_OK(permission(01777));
  ASSERT_OK(blockingWait(publishBlob(*client_, *inode, "shared", "created by bob", bob)));
  ASSERT_ERROR(blockingWait(client_->check_blob_directory(bob, inode->id, writeAccess, layout, true)),
               MetaCode::kNoPermission);
  ASSERT_OK(blockingWait(client_->check_blob_directory(alice, inode->id, writeAccess, layout, true)));
  for (auto name : {"shared", "known"}) ASSERT_OK(blockingWait((*blobs)->removeBlob(alice, inode->id, layout, name)));
}

TEST_F(TestFsClient, BlobDirectoryRemovalAlwaysRequiresWriteAndExecute) {
  const flat::UserInfo user{flat::Uid{10101}, flat::Gid{10101}, {}, kFDBToken};
  auto inode = blobDirectoryInode("blobs");
  ASSERT_OK(inode);
  const auto &layout = inode->asDirectory().layout;
  for (mode_t mode : {0700, 0704, 0705, 0706, 0703, 0707}) {
    SCOPED_TRACE(mode);
    ASSERT_OK(blockingWait(
        client_->meta_client()
            ->setPermission(kBlobUser, meta::InodeId::root(), path("blobs"), false, {}, {}, meta::Permission{mode})));
    for (auto access : {meta::AccessType(0), meta::AccessType::READ, meta::AccessType::WRITE, meta::AccessType::EXEC}) {
      SCOPED_TRACE(access);
      auto result = blockingWait(client_->check_blob_directory(user, inode->id, access, layout, true));
      const auto required = access | meta::AccessType::WRITE | meta::AccessType::EXEC;
      if ((mode & required) == required) {
        ASSERT_OK(result);
      } else {
        ASSERT_ERROR(result, MetaCode::kNoPermission);
      }
    }
    if (mode & meta::AccessType::READ) {
      ASSERT_OK(blockingWait(client_->check_blob_directory(user, inode->id, meta::AccessType::READ, layout)));
    }
  }
}

TEST_F(TestFsClient, BlobDirectoryReadOnlyIdentityCannotWriteOrUnlink) {
  auto inode = blobDirectoryInode("blobs");
  ASSERT_OK(inode);
  auto blobs = client_->blob_client();
  ASSERT_OK(blobs);
  ASSERT_OK(blockingWait(publishBlob(*client_, *inode, "existing", "preserved")));
  flat::UserInfo readonly = kBlobUser;
  readonly.readonly = true;
  ASSERT_OK(blockingWait(client_->check_blob_directory(readonly, inode->id, meta::AccessType::EXEC)));
  auto scan = blockingWait(client_->scan_blobs(readonly, inode->id));
  ASSERT_OK(scan);
  auto page = blockingWait(scan->next());
  ASSERT_OK(page);
  ASSERT_EQ(page->size(), 1);
  EXPECT_EQ(page->front().name, "existing");
  ASSERT_ERROR(blockingWait(client_->begin_blob_put(readonly,
                                                    inode->id,
                                                    inode->asDirectory().layout,
                                                    "denied",
                                                    BlobDirectory::PutMode::kReplace)),
               StatusCode::kReadOnlyMode);
  for (auto access : {meta::AccessType(0),
                      meta::AccessType::READ,
                      meta::AccessType::EXEC,
                      meta::AccessType(meta::AccessType::WRITE | meta::AccessType::EXEC)}) {
    SCOPED_TRACE(access);
    ASSERT_ERROR(blockingWait(client_->check_blob_directory(readonly, inode->id, access, {}, true)),
                 StatusCode::kReadOnlyMode);
  }
}

TEST(TestFsClientAuth, BlobDirectoryDerivedReadOnlyTokenCannotWriteOrUnlink) {
  ClusterConfig config;
  Cluster cluster(config);
  ASSERT_OK(cluster.start());
  ASSERT_TRUE(cluster.waitStorageNodeStatus(cluster.nodeIds()));
  ASSERT_OK(cluster.createTargetsAndChainTable());
  ASSERT_TRUE(cluster.waitStorageTargetStatus(cluster.targetIds()));
  auto client = cluster.createFsClient();
  ASSERT_NE(client, nullptr);

  const flat::UserInfo root{flat::Uid{0}, flat::Gid{0}, {}, kFDBToken};
  auto token = core::deriveReadonlyToken(kFDBToken);
  ASSERT_OK(token);
  const flat::UserInfo readonly{flat::Uid{0}, flat::Gid{0}, {}, *token};

  // Enable authentication in this test's standalone Meta process through its public Core RPC.
  {
    auto mgmtd = client->mgmtd_client();
    ASSERT_OK(blockingWait(mgmtd->refreshRoutingInfo(true)));
    auto metaNodes = mgmtd->getRoutingInfo()->getNodeBy(flat::selectNodeByType(flat::NodeType::META));
    ASSERT_EQ(metaNodes.size(), 1);
    auto addresses = net::AddressList::from(metaNodes.front().extractAddresses("Core", net::Address::TCP));
    ASSERT_FALSE(addresses.empty());
    net::Client::Config netConfig;
    net::Client configClient(netConfig);
    ASSERT_OK(configClient.start());
    core::CoreServiceStub nodeStub(configClient.serdeCtx(addresses));

    // All cluster processes share the advertised service IPs. Bind the user connection
    // to a distinct loopback source so that it exercises real token validation.
    FdWrapper socket(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0));
    ASSERT_TRUE(socket.valid());
    sockaddr_in source{};
    source.sin_family = AF_INET;
    source.sin_addr = folly::IPAddressV4("127.0.0.2").toAddr();
    ASSERT_EQ(::bind(socket, reinterpret_cast<sockaddr *>(&source), sizeof(source)), 0);
    sockaddr_storage dest{};
    auto destLength = addresses.front().toFollyAddress().getAddress(&dest);
    ASSERT_EQ(::connect(socket, reinterpret_cast<sockaddr *>(&dest), destLength), 0);
    auto transport = configClient.ioWorker().addTcpSocket(folly::NetworkSocket::fromFd(socket.release()));
    ASSERT_OK(transport);
    core::CoreServiceStub stub{serde::ClientContext{*transport}};
    auto update = core::HotUpdateConfigReq::create("[server.meta]\nauthenticate = true\n", false);
    ASSERT_ERROR(blockingWait(stub.hotUpdateConfig(update)), StatusCode::kAuthenticationFail);
    update.userInfo = readonly;
    ASSERT_ERROR(blockingWait(stub.hotUpdateConfig(update)), MgmtdCode::kNotAdmin);

    // The token belongs to an ordinary account, even when the caller claims UID zero.
    kv::fdb::FDBConfig fdbConfig;
    fdbConfig.set_clusterFile(cluster.fdbClusterFile().string());
    auto context = kv::fdb::FDBContext::create(fdbConfig);
    kv::FDBKVEngine engine(context->getDB());
    auto transaction = engine.createReadWriteTransaction();
    ASSERT_NE(transaction, nullptr);
    core::UserStore users;
    auto ordinary = blockingWait(users.addUser(*transaction, flat::Uid{10101}, "ordinary", {}, false));
    ASSERT_OK(ordinary);
    ASSERT_OK(blockingWait(transaction->commit()));
    update.userInfo = flat::UserInfo{flat::Uid{0}, flat::Gid{0}, {}, ordinary->token};
    ASSERT_ERROR(blockingWait(stub.hotUpdateConfig(update)), MgmtdCode::kNotAdmin);

    auto expectAuthenticate = [&](bool expected) {
      auto current = blockingWait(stub.getConfig(core::GetConfigReq::create("server.meta.authenticate")));
      ASSERT_OK(current);
      EXPECT_NE(current->config.find(fmt::format("authenticate = {}", expected)), String::npos) << current->config;
    };
    expectAuthenticate(false);
    auto nodeUpdate = core::HotUpdateConfigReq::create(update.update, false);
    ASSERT_OK(blockingWait(nodeStub.hotUpdateConfig(nodeUpdate)));
    expectAuthenticate(true);
    nodeUpdate.update = "[server.meta]\nauthenticate = false\n";
    ASSERT_OK(blockingWait(nodeStub.hotUpdateConfig(nodeUpdate)));
    expectAuthenticate(false);
    update.userInfo = root;
    ASSERT_OK(blockingWait(stub.hotUpdateConfig(update)));
    expectAuthenticate(true);
  }

  auto inode = blockingWait(client->meta_client()->mkdirs(root,
                                                          meta::InodeId::root(),
                                                          "/authenticated-blobs",
                                                          meta::Permission{0777},
                                                          false,
                                                          meta::Layout::newEmpty(kChainTableId, 4_KB, 1),
                                                          true));
  ASSERT_OK(inode);
  auto blobs = client->blob_client();
  ASSERT_OK(blobs);
  const auto &layout = inode->asDirectory().layout;
  auto original = blockingWait(publishBlob(*client, *inode, "existing", "preserved", root));
  ASSERT_OK(original);
  ASSERT_FALSE(readonly.readonly);
  ASSERT_OK(blockingWait(client->check_blob_directory(readonly, inode->id, meta::AccessType::EXEC, layout)));
  auto attr = blockingWait((*blobs)->statBlob(readonly, inode->id, layout, "existing"));
  ASSERT_OK(attr);
  ASSERT_TRUE(*attr);
  storage::client::IOBuffer buffer(net::RDMABuf::allocate(32));
  ASSERT_NE(buffer.data(), nullptr);
  ASSERT_RESULT_EQ(
      9,
      blockingWait((*blobs)->readBlob(readonly, inode->id, layout, "existing", **attr, 0, buffer.data(), 32, &buffer)));
  EXPECT_EQ(std::string(reinterpret_cast<char *>(buffer.data()), 9), "preserved");
  auto scan = blockingWait(client->scan_blobs(readonly, inode->id));
  ASSERT_OK(scan);
  auto page = blockingWait(scan->next());
  ASSERT_OK(page);
  ASSERT_EQ(page->size(), 1);
  ASSERT_ERROR(
      blockingWait(client->begin_blob_put(readonly, inode->id, layout, "denied", BlobDirectory::PutMode::kReplace)),
      StatusCode::kReadOnlyMode);
  for (auto access : {meta::AccessType(0),
                      meta::AccessType::READ,
                      meta::AccessType::EXEC,
                      meta::AccessType(meta::AccessType::WRITE | meta::AccessType::EXEC)}) {
    SCOPED_TRACE(access);
    ASSERT_ERROR(blockingWait(client->check_blob_directory(readonly, inode->id, access, layout, true)),
                 StatusCode::kReadOnlyMode);
  }
  auto unchanged = blockingWait((*blobs)->statBlob(root, inode->id, layout, "existing"));
  ASSERT_OK(unchanged);
  ASSERT_TRUE(*unchanged);
  EXPECT_EQ((**unchanged).putUuid, original->putUuid);
  auto forged = core::deriveReadonlyToken(core::encodeUserToken(0));
  ASSERT_OK(forged);
  const flat::UserInfo invalid{flat::Uid{0}, flat::Gid{0}, {}, *forged};
  ASSERT_ERROR(blockingWait(client->check_blob_directory(invalid, inode->id, meta::AccessType::EXEC)),
               StatusCode::kAuthenticationFail);
}

TEST_F(TestFsClient, BlobDirectoryDelayedStatCannotAuthorizeCommit) {
  auto inode = blobDirectoryInode("blobs");
  ASSERT_OK(inode);
  auto config = clientConfig();
  config.set_blob_dir_stat_max_age(1_s);
  // Keep the normal three-hour upload lifetime: this tests the stat's freshness,
  // not upload expiry. Both the caller's check and the final index gate must reject.
  client::fs::Client isolated(config);
  ASSERT_OK(isolated.start());
  auto blobs = isolated.blob_client();
  ASSERT_OK(blobs);
  const auto &layout = inode->asDirectory().layout;

  class DelayStatReply final : public folly::LogHandler {
   public:
    DelayStatReply(folly::RequestContext *context, unsigned selected)
        : context_(context),
          selected_(selected) {}
    void handleMessage(const folly::LogMessage &message, const folly::LogCategory *) override {
      if (folly::RequestContext::try_get() != context_ || fired || message.getLevel() != folly::LogLevel::DBG) return;
      if (message.getMessage().find("Op stat") == 0 && ++replies == selected_) {
        // The RPC has returned a successful inode, but the fs caller has not seen
        // it yet. Delay this precise response rather than racing a background task.
        fired = true;
        const auto deadline = BootClock::now() + std::chrono::nanoseconds(1100_ms);
        while (BootClock::now() < deadline) std::this_thread::sleep_for(std::chrono::milliseconds(10));
      }
    }
    void flush() override {}
    folly::LogHandlerConfig getConfig() const override { return folly::LogHandlerConfig("delay_blob_directory_stat"); }
    bool fired = false;
    unsigned replies = 0;

   private:
    folly::RequestContext *const context_;
    const unsigned selected_;
  };

  for (unsigned selected : {1u, 2u}) {
    SCOPED_TRACE(selected);
    const auto name = "delayed-" + std::to_string(selected);
    auto put = blockingWait(
        isolated.begin_blob_put(kBlobUser, inode->id, layout, name, BlobDirectory::PutMode::kFailIfExists));
    ASSERT_OK(put);
    const auto &check = put->check();
    ASSERT_OK(blockingWait(writeBlob(*put, std::string(4_KB + 31, 'x'))));
    {
      auto *category = folly::LoggerDB::get().getCategory("src.client.meta.MetaClientImpl.cc");
      auto originalHandlers = category->getHandlers();
      const auto originalLevel = category->getLevelInfo();
      SCOPE_EXIT {
        category->replaceHandlers(std::move(originalHandlers));
        folly::LoggerDB::get().setLevel(category, originalLevel.first, originalLevel.second);
      };
      folly::RequestContextScopeGuard contextGuard;
      auto hook = std::make_shared<DelayStatReply>(folly::RequestContext::try_get(), selected);
      category->replaceHandlers({hook});
      folly::LoggerDB::get().setLevel(category, folly::LogLevel::DBG, false);
      auto checked = blockingWait(check());
      if (selected == 1) {
        ASSERT_ERROR(checked, MetaCode::kOperationTimeout);
      } else {
        ASSERT_OK(checked);
        ASSERT_ERROR(blockingWait(put->session().commit(check)), MetaCode::kOperationTimeout);
      }
      ASSERT_TRUE(hook->fired);
      EXPECT_EQ(hook->replies, selected);
    }
    ASSERT_OK(blockingWait(put->session().abort()));
    auto missing = blockingWait((*blobs)->statBlob(kBlobUser, inode->id, layout, name));
    ASSERT_OK(missing);
    EXPECT_FALSE(*missing);
  }
}

TEST_F(TestFsClient, BlobDirectoryDeletedAndExpiredUploadsCannotCommit) {
  auto inode = blobDirectoryInode("removed");
  ASSERT_OK(inode);
  auto blobs = client_->blob_client();
  ASSERT_OK(blobs);
  auto put = blockingWait(client_->begin_blob_put(kBlobUser,
                                                  inode->id,
                                                  inode->asDirectory().layout,
                                                  "pending",
                                                  BlobDirectory::PutMode::kFailIfExists));
  ASSERT_OK(put);
  const auto &check = put->check();
  ASSERT_OK(blockingWait(writeBlob(*put, "unpublished")));
  ASSERT_OK(blockingWait(client_->remove(path("removed"), true)));
  ASSERT_ERROR(blockingWait(put->session().commit(check)), MetaCode::kNotFound);

  auto live = blobDirectoryInode("expiry");
  ASSERT_OK(live);
  auto config = clientConfig();
  config.set_blob_put_max_duration(1_s);
  client::fs::Client expiring(config);
  ASSERT_OK(expiring.start());
  auto expiryBlobs = expiring.blob_client();
  ASSERT_OK(expiryBlobs);
  for (bool atCommit : {false, true}) {
    auto late = blockingWait(expiring.begin_blob_put(kBlobUser,
                                                     live->id,
                                                     live->asDirectory().layout,
                                                     atCommit ? "commit" : "write",
                                                     BlobDirectory::PutMode::kFailIfExists));
    ASSERT_OK(late);
    const auto &lifetime = late->check();
    std::this_thread::sleep_for(std::chrono::milliseconds(1100));
    if (atCommit) {
      ASSERT_ERROR(blockingWait(late->session().commit(lifetime)), MetaCode::kOperationTimeout);
    } else {
      ASSERT_ERROR(blockingWait(writeBlob(*late, "expired")), MetaCode::kOperationTimeout);
    }
    ASSERT_OK(blockingWait(late->session().abort()));
  }
  auto listed = blockingWait((*expiryBlobs)->listBlobs(kBlobUser, live->id, live->asDirectory().layout));
  ASSERT_OK(listed);
  EXPECT_TRUE(listed->empty());
  auto running = blockingWait(client_->begin_blob_put(kBlobUser,
                                                      live->id,
                                                      live->asDirectory().layout,
                                                      "running",
                                                      BlobDirectory::PutMode::kReplace));
  ASSERT_OK(running);
  auto stopped = blockingWait(expiring.begin_blob_put(kBlobUser,
                                                      live->id,
                                                      live->asDirectory().layout,
                                                      "stopped",
                                                      BlobDirectory::PutMode::kReplace));
  ASSERT_OK(stopped);
  expiring.stop();
  ASSERT_ERROR(blockingWait(stopped->check()()), StatusCode::kIOError);
  ASSERT_OK(blockingWait(running->check()()));
  ASSERT_OK(blockingWait(running->session().abort()));
}

TEST_F(TestFsClient, BlobPutDeadlineCannotBeRefreshedByAnotherSession) {
  auto inode = blobDirectoryInode("expiry");
  ASSERT_OK(inode);
  const auto &layout = inode->asDirectory().layout;
  auto config = clientConfig();
  config.set_blob_put_max_duration(3_s);
  client::fs::Client expiring(config);
  ASSERT_OK(expiring.start());
  auto blobs = expiring.blob_client();
  ASSERT_OK(blobs);
  auto old =
      blockingWait(expiring.begin_blob_put(kBlobUser, inode->id, layout, "old", BlobDirectory::PutMode::kReplace));
  ASSERT_OK(old);
  ASSERT_OK(blockingWait(writeBlob(*old, std::string(4_KB + 31, 'o'))));
  auto copiedBeforeExpiry = old->check();
  // Calling the factory starts the clock, even if its lazy task is not awaited yet.
  auto deferred = expiring.begin_blob_put(kBlobUser, inode->id, layout, "deferred", BlobDirectory::PutMode::kReplace);
  std::this_thread::sleep_for(std::chrono::milliseconds(3100));
  ASSERT_ERROR(blockingWait(std::move(deferred)), MetaCode::kOperationTimeout);

  auto fresh =
      blockingWait(expiring.begin_blob_put(kBlobUser, inode->id, layout, "fresh", BlobDirectory::PutMode::kReplace));
  ASSERT_OK(fresh);
  EXPECT_NE(fresh->session().putUuid(), old->session().putUuid());
  auto copiedAfterExpiry = old->check();
  ASSERT_ERROR(blockingWait(old->check()()), MetaCode::kOperationTimeout);
  ASSERT_ERROR(blockingWait(copiedBeforeExpiry()), MetaCode::kOperationTimeout);
  ASSERT_ERROR(blockingWait(copiedAfterExpiry()), MetaCode::kOperationTimeout);
  ASSERT_OK(blockingWait(writeBlob(*fresh, "fresh")));
  ASSERT_OK(blockingWait(fresh->check()()));
  auto committed = blockingWait(fresh->session().commit(fresh->check()));
  ASSERT_OK(committed);
  EXPECT_TRUE(std::holds_alternative<PutSession::Published>(*committed));
  ASSERT_ERROR(blockingWait(old->session().commit(old->check())), MetaCode::kOperationTimeout);
  auto listed = blockingWait((*blobs)->listBlobs(kBlobUser, inode->id, layout));
  ASSERT_OK(listed);
  ASSERT_EQ(listed->size(), 1);
  EXPECT_EQ(listed->front().name, "fresh");
}

TEST_F(TestFsClient, BlobPutDeferredTaskAndCheckRetainRuntime) {
  auto inode = blobDirectoryInode("retained");
  ASSERT_OK(inode);
  auto isolated = std::make_unique<client::fs::Client>(clientConfig());
  ASSERT_OK(isolated->start());
  auto deferred = isolated->begin_blob_put(flat::UserInfo{kBlobUser},
                                           inode->id,
                                           meta::Layout{inode->asDirectory().layout},
                                           std::string("deferred"),
                                           BlobDirectory::PutMode::kReplace);
  isolated.reset();
  auto put = blockingWait(std::move(deferred));
  ASSERT_OK(put);
  auto checkTask = [&] {
    auto owner = std::move(*put);
    return PutSession::PreIndexCheck(owner.check())();
  }();  // both the session owner and callback temporary are already destroyed
  ASSERT_OK(blockingWait(std::move(checkTask)));
}

TEST_F(TestFsClient, BlobScanDeferredTaskBindsTheRuntimeWhenCalled) {
  auto inode = blobDirectoryInode("retained");
  ASSERT_OK(inode);
  ASSERT_OK(blockingWait(publishBlob(*client_, *inode, "kept", "")));
  auto isolated = std::make_unique<client::fs::Client>(clientConfig());
  ASSERT_OK(isolated->start());
  // A task created before a restart stays bound to the stopped runtime.
  auto stale = isolated->scan_blobs(flat::UserInfo{kBlobUser}, inode->id);
  isolated->stop();
  ASSERT_OK(isolated->start());
  ASSERT_ERROR(blockingWait(std::move(stale)), StatusCode::kIOError);
  // The task, not the Client, retains the runtime it was created with.
  auto deferred = isolated->scan_blobs(flat::UserInfo{kBlobUser}, inode->id);
  isolated.reset();
  auto scan = blockingWait(std::move(deferred));
  ASSERT_OK(scan);
  auto page = blockingWait(scan->next());
  ASSERT_OK(page);
  ASSERT_EQ(page->size(), 1);
  EXPECT_EQ(page->front().name, "kept");
  page = blockingWait(scan->next());
  ASSERT_OK(page);
  EXPECT_TRUE(page->empty());
}

TEST(TestFsClientBlob, NativeIoWithBlobStorageAndEcWorkers) {
  ClusterConfig config;
  config.set_enable_ec(true);
  Cluster cluster(config);
  ASSERT_OK(cluster.start());
  ASSERT_TRUE(cluster.waitStorageNodeStatus(cluster.nodeIds()));
  ASSERT_OK(cluster.createTargetsAndChainTable());
  ASSERT_TRUE(cluster.waitStorageTargetStatus(cluster.targetIds()));

  auto client = cluster.createFsClient();
  ASSERT_NE(client, nullptr);
  auto file = blockingWait(client->open("/native-blob-file", O_CREAT | O_RDWR));
  ASSERT_OK(file);
  const std::string expected = "native filesystem with blob storage";
  ASSERT_OK(blockingWait(file->write(expected, 0)));
  ASSERT_OK(blockingWait(file->sync()));
  auto metadata = blockingWait(client->stat("/native-blob-file"));
  ASSERT_OK(metadata);
  EXPECT_EQ(metadata->asFile().length, expected.size());
  ASSERT_OK(blockingWait(file->close()));

  auto reopened = blockingWait(client->open("/native-blob-file"));
  ASSERT_OK(reopened);
  std::string actual(expected.size() + 16, '!');
  auto read = blockingWait(reopened->read(actual, 0, true));
  ASSERT_OK(read);
  EXPECT_EQ(*read, expected.size());
  EXPECT_EQ(actual.substr(0, *read), expected);
  ASSERT_OK(blockingWait(reopened->close()));

  // Blob-directory indexes use the raw CR client while object data uses the
  // blob/EC backend wired into this native filesystem client.
  const flat::UserInfo root{flat::Uid{0}, flat::Gid{0}, {}, kFDBToken};
  auto blobInode = blockingWait(client->meta_client()->mkdirs(root,
                                                              meta::InodeId::root(),
                                                              "/native-blob-directory",
                                                              meta::Permission{0755},
                                                              false,
                                                              meta::Layout::newEmpty(kChainTableId, 4_KB, 1),
                                                              true));
  ASSERT_OK(blobInode);
  auto blobs = client->blob_client();
  ASSERT_OK(blobs);
  const auto &layout = blobInode->asDirectory().layout;
  const std::string blobData(4_KB + 17, 'b');
  auto object = blockingWait(publishBlob(*client, *blobInode, "object", blobData));
  ASSERT_OK(object);
  storage::client::IOBuffer buffer(net::RDMABuf::allocate(blobData.size() + 16));
  ASSERT_NE(buffer.data(), nullptr);
  ASSERT_OK(blockingWait(client->check_blob_directory(root, blobInode->id, meta::AccessType::EXEC, layout)));
  ASSERT_RESULT_EQ(
      blobData.size(),
      blockingWait(
          (*blobs)
              ->readBlob(root, blobInode->id, layout, "object", *object, 0, buffer.data(), buffer.size(), &buffer)));
  EXPECT_EQ(std::string(reinterpret_cast<char *>(buffer.data()), blobData.size()), blobData);
  auto scan = blockingWait(client->scan_blobs(root, blobInode->id));
  ASSERT_OK(scan);
  auto page = blockingWait(scan->next(1));
  ASSERT_OK(page);
  ASSERT_EQ(page->size(), 1);
  EXPECT_EQ(page->front().name, "object");
  EXPECT_EQ(page->front().length, blobData.size());
  EXPECT_EQ(page->front().putUuid, object->putUuid);
  page = blockingWait(scan->next(1));
  ASSERT_OK(page);
  EXPECT_TRUE(page->empty());
  ASSERT_OK(
      blockingWait(client->check_blob_directory(root,
                                                blobInode->id,
                                                meta::AccessType(meta::AccessType::WRITE | meta::AccessType::EXEC),
                                                layout,
                                                true)));
  ASSERT_OK(blockingWait((*blobs)->removeBlob(root, blobInode->id, layout, "object")));
}

}  // namespace
}  // namespace hf3fs::testing
