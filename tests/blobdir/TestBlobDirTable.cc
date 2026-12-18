#include <array>
#include <folly/experimental/coro/BlockingWait.h>
#include <gtest/gtest.h>
#include <string_view>

#include "common/utils/Uuid.h"
#include "fuse/BlobDir.h"
#include "fuse/virt/StaticVirtDir.h"

// The fuse name-slot table, pure state layer — no storage, no fuse
// requests. Lives in tests/blobdir (rather than a fuse test target of its own) because
// this target already links everything BlobDir.cc needs; the commit slot rules under
// test are the fuse-side half of the put protocol exercised end-to-end next door.

namespace hf3fs::fuse {
namespace {

using BlobAttr = blobdir::BlobDirectory::BlobAttr;

const meta::InodeId kDir(0x42);
constexpr std::string_view kName = "entry";

BlobAttr attrOf(const Uuid &generation, uint64_t length = 128, uint64_t seq = 0) {
  return BlobAttr{length, generation, UtcClock::now(), {}, seq};
}

meta::Inode liveBlobDir(meta::InodeId id = kDir) {
  meta::Inode inode;
  inode.id = id;
  inode.nlink = 1;
  inode.type = meta::Directory{};
  inode.asDirectory().blobDir = meta::BlobDirInfo{};
  return inode;
}

TEST(TestBlobPortalTable, SnapshotsSurviveForgetAndDirectoryOpens) {
  for (auto tag : {meta::InodeId::VirtTag::kBlobAtomicPut, meta::InodeId::VirtTag::kBlobDelete}) {
    BlobPortalTable table(tag);
    auto dir = liveBlobDir();
    const auto vino = table.vino(dir.id);
    EXPECT_EQ(vino.virtTag(), tag);
    EXPECT_EQ(vino.virtPayload(), dir.id.u64());
    EXPECT_NE(vino, table.vino(meta::InodeId(0x43)));
    EXPECT_EQ(table.get(vino), nullptr);
    table.bind(dir);
    auto request = table.get(vino);
    ASSERT_NE(request, nullptr);
    auto opened = table.get(vino, true);
    table.release(vino, 1);  // FORGET while dirfd remains open
    ASSERT_NE(table.get(vino), nullptr);
    EXPECT_EQ(table.get(vino)->id, dir.id);
    dir.acl.perm = meta::Permission(0700);
    const auto refreshedAt = SteadyClock::now();
    EXPECT_TRUE(table.updateAcl(dir, refreshedAt));
    table.bind(*request);  // a lookup holding an older snapshot must not undo the update
    EXPECT_EQ(table.get(vino)->acl.perm, dir.acl.perm);
    EXPECT_NE(request->acl.perm, dir.acl.perm);
    EXPECT_FALSE(table.updateAcl(*request, refreshedAt - std::chrono::seconds(1)));
    EXPECT_EQ(table.get(vino)->acl.perm, dir.acl.perm);
    table.release(vino, 1);  // RELEASEDIR
    ASSERT_NE(table.get(vino), nullptr);
    table.release(vino, 1);  // last FORGET reclaims table entry
    EXPECT_EQ(table.get(vino), nullptr);
    EXPECT_EQ(request->id, dir.id);  // in-flight request owns its snapshot
    EXPECT_EQ(opened->id, dir.id);
  }
}

TEST(TestBlobDeleteSessionTable, SessionsOutlivePortalAndHaveIndependentCredits) {
  BlobPortalTable portals(meta::InodeId::VirtTag::kBlobDelete);
  BlobDeleteSessionTable sessions;
  auto dir = liveBlobDir();
  auto portal = portals.bind(dir);
  auto first = sessions.bind(*portal, kName);
  auto second = sessions.bind(*portal, kName);
  EXPECT_NE(first->vino, second->vino);
  EXPECT_NE(first->vino, meta::InodeId::blobDeleteDir(meta::InodeId::normalMax()));
  EXPECT_EQ(first->vino.virtTag(), meta::InodeId::VirtTag::kBlobDelete);
  EXPECT_EQ(first->attrs().entryTimeout, 0.0);
  portals.release(portals.vino(dir.id), 1);
  EXPECT_EQ(portals.get(portals.vino(dir.id)), nullptr);
  ASSERT_NE(sessions.get(first->vino), nullptr);
  EXPECT_EQ(first->dir.id, dir.id);
  EXPECT_EQ(first->name, kName);
  // FORGET and RELEASE may arrive in either order; both own one credit.
  sessions.release(first->vino, 1);
  ASSERT_NE(sessions.get(first->vino), nullptr);
  sessions.release(first->vino, 1);
  EXPECT_EQ(sessions.get(first->vino), nullptr);
  EXPECT_EQ(first->name, kName);  // outstanding snapshots remain valid
  ASSERT_NE(sessions.get(second->vino), nullptr);
  sessions.release(second->vino, 2);  // failed CREATE reply returns both credits
  EXPECT_EQ(sessions.get(second->vino), nullptr);
}

// DFATAL retains debug-build diagnostics; release builds must reclaim instead
// of wrapping the count. Keep the checks inside EXPECT_DEBUG_DEATH so the same
// regression tests exercise both build modes. Do not match DFATAL text: CI only
// forwards FATAL logs to stderr, while death tests capture stderr.
TEST(TestBlobPortalTable, ExcessForgetReclaimsEntry) {
  GTEST_FLAG_SET(death_test_style, "threadsafe");
  for (auto tag : {meta::InodeId::VirtTag::kBlobAtomicPut, meta::InodeId::VirtTag::kBlobDelete}) {
    BlobPortalTable table(tag);
    auto snapshot = table.bind(liveBlobDir());
    auto vino = table.vino(snapshot->id);
    EXPECT_DEBUG_DEATH(
        {
          table.release(vino, 2);
          EXPECT_EQ(table.get(vino), nullptr);
          table.release(vino, 1);  // late release after reclamation is harmless
          EXPECT_EQ(snapshot->id, kDir);
        },
        "");
  }
}

TEST(TestBlobDeleteSessionTable, ExcessForgetReclaimsEntry) {
  GTEST_FLAG_SET(death_test_style, "threadsafe");
  BlobDeleteSessionTable table;
  auto snapshot = table.bind(liveBlobDir(), kName);
  EXPECT_DEBUG_DEATH(
      {
        table.release(snapshot->vino, 3);
        EXPECT_EQ(table.get(snapshot->vino), nullptr);
        table.release(snapshot->vino, 1);
        EXPECT_EQ(snapshot->name, kName);
      },
      "");
}

TEST(TestBlobDeleteSessionTable, AttributesKeepCreateTimePermissions) {
  BlobDeleteSessionTable sessions;
  auto dir = liveBlobDir();
  dir.acl.uid = flat::Uid(123);
  dir.acl.gid = flat::Gid(456);
  for (auto perm : {0777, 0730, 0702, 0610, 0555}) {
    dir.acl.perm = meta::Permission(perm);
    auto entry = sessions.bind(dir, kName);
    auto attrs = entry->attrs();
    EXPECT_TRUE(attrs.isFile());
    EXPECT_EQ(attrs.uid, 123);
    EXPECT_EQ(attrs.gid, 456);
    for (auto shift : {0, 3, 6}) {
      auto allowed = ((perm >> shift) & 3) == 3;
      EXPECT_EQ((attrs.mode >> shift) & 7, allowed ? 2 : 0);
    }
    dir.acl.perm = meta::Permission(0);
    EXPECT_EQ(sessions.get(entry->vino)->attrs().mode, attrs.mode);
    sessions.release(entry->vino, 2);
  }
}

class MutableVirtChild : public VirtNode {
 public:
  explicit MutableVirtChild(VirtAttrs attrs)
      : attrs(std::move(attrs)) {}

  CoTryTask<VirtAttrs> getattr(meta::InodeId ino, const meta::UserInfo &) override {
    if (denied) {
      co_return makeError(MetaCode::kNoPermission);
    }
    if (missing || ino != attrs.id) {
      co_return makeError(MetaCode::kNotFound);
    }
    co_return attrs;
  }

  VirtAttrs attrs;
  bool missing = false;
  bool denied = false;
};

TEST(TestVirtChildrenAttrs, DirectoryDispatchesChildrenAndReturnsCurrentAttributes) {
  StaticVirtDir dir(makeVirtDir(meta::InodeId::virt(), 0555));
  auto first = std::make_unique<MutableVirtChild>(makeVirtSymlink(meta::InodeId::getConf(), "old", 0444));
  auto second = std::make_unique<MutableVirtChild>(makeVirtDir(meta::InodeId::iovDir(), 0555));
  auto *firstPtr = first.get();
  auto *secondPtr = second.get();
  dir.addChild("first", firstPtr->attrs.id, std::move(first));
  dir.addChild("second", secondPtr->attrs.id, std::move(second));
  auto listed = folly::coro::blockingWait(dir.list(meta::InodeId::virt(), {}));
  ASSERT_TRUE(listed);
  ASSERT_EQ((**listed)[0].attrs.target, "old");
  firstPtr->attrs.target = "new attributes";
  secondPtr->missing = true;
  const std::array ids{secondPtr->attrs.id, firstPtr->attrs.id, meta::InodeId::setConf()};
  for (bool retain : {false, true}) {
    auto batch = folly::coro::blockingWait(dir.getChildrenAttrs(ids, {}, retain));
    ASSERT_TRUE(batch);
    ASSERT_EQ(batch->attrs.size(), ids.size());
    EXPECT_FALSE(batch->attrs[0]);
    ASSERT_TRUE(batch->attrs[1]);
    EXPECT_EQ(batch->attrs[1]->target, "new attributes");
    EXPECT_FALSE(batch->attrs[2]);
  }
  firstPtr->denied = true;
  auto denied = folly::coro::blockingWait(dir.getChildrenAttrs(ids, {}, /*retain=*/true));
  ASSERT_TRUE(denied.hasError());
  EXPECT_EQ(denied.error().code(), MetaCode::kNoPermission);
}

TEST(TestVirtChildrenAttrs, DefaultImplementationDistinguishesMissingFromFailure) {
  MutableVirtChild node(makeVirtDir(meta::InodeId::iovDir(), 0555));
  const std::array ids{meta::InodeId::iovDir(), meta::InodeId::getConf()};
  auto batch = folly::coro::blockingWait(node.getChildrenAttrs(ids, {}, /*retain=*/false));
  ASSERT_TRUE(batch);
  ASSERT_TRUE(batch->attrs[0]);
  EXPECT_FALSE(batch->attrs[1]);
  node.denied = true;
  auto denied = folly::coro::blockingWait(node.getChildrenAttrs(ids, {}, /*retain=*/true));
  ASSERT_TRUE(denied.hasError());
  EXPECT_EQ(denied.error().code(), MetaCode::kNoPermission);
}

// A successful stat of a deleted inode must revoke the positive cache,
// even with meta's default allow_stat_deleted_inodes=true.
TEST(TestBlobDirTable, TombstoneRevokesLiveness) {
  BlobDirTable table;
  auto inode = liveBlobDir();
  ASSERT_TRUE(table.confirmDir(inode, boottimeNow()));
  ASSERT_TRUE(table.dirFresh(kDir, std::chrono::minutes(1)));

  inode.nlink = 0;
  ASSERT_FALSE(table.confirmDir(inode, boottimeNow()));
  ASSERT_FALSE(table.dirFresh(kDir, std::chrono::minutes(1)));
  ASSERT_FALSE(table.confirmDir(inode, boottimeNow()));  // getattr cannot warm it again

  inode.nlink = 1;
  inode.asDirectory().blobDir.reset();
  ASSERT_FALSE(table.confirmDir(inode, boottimeNow()));  // only a live blob directory qualifies
}

TEST(TestBlobDirTable, DelayedConfirmationDoesNotStartANewWindow) {
  BlobDirTable table;
  auto inode = liveBlobDir();
  const auto oldRequest = boottimeNow() - std::chrono::minutes(2);
  ASSERT_TRUE(table.confirmDir(inode, oldRequest));
  EXPECT_FALSE(table.dirFresh(kDir, std::chrono::minutes(1)));

  ASSERT_TRUE(table.confirmDir(inode, boottimeNow()));
  ASSERT_TRUE(table.confirmDir(inode, oldRequest));  // an older RPC completes late
  EXPECT_TRUE(table.dirFresh(kDir, std::chrono::minutes(1)));
  EXPECT_FALSE(table.dirFresh(kDir, std::chrono::nanoseconds::zero()));
}

TEST(TestBlobDirTable, LivenessCacheEvictsLeastRecentlyUsedDirectory) {
  BlobDirTable table(2);
  const meta::InodeId first(1), second(2), third(3);
  for (auto id : {first, second}) {
    ASSERT_TRUE(table.confirmDir(liveBlobDir(id), boottimeNow()));
  }
  EXPECT_TRUE(table.dirFresh(first, std::chrono::minutes(1)));
  ASSERT_TRUE(table.confirmDir(liveBlobDir(third), boottimeNow()));
  EXPECT_FALSE(table.dirFresh(second, std::chrono::minutes(1)));
  EXPECT_TRUE(table.dirFresh(first, std::chrono::minutes(1)));
  EXPECT_TRUE(table.dirFresh(third, std::chrono::minutes(1)));

  table.invalidateDir(first);
  EXPECT_FALSE(table.dirFresh(first, std::chrono::minutes(1)));
  EXPECT_TRUE(table.dirFresh(third, std::chrono::minutes(1)));
  // A cache miss has no deletion semantics: a successful stat can refill it.
  ASSERT_TRUE(table.confirmDir(liveBlobDir(first), boottimeNow()));
  EXPECT_TRUE(table.dirFresh(first, std::chrono::minutes(1)));
}

TEST(TestBlobDirTable, LivenessChecksDoNotChangeEntryStateOrPermissions) {
  BlobDirTable table;
  auto inode = liveBlobDir();
  inode.acl.perm = flat::Permission(0700);
  auto bound = table.bindObserved(kDir, {}, kName, attrOf(Uuid::random()), inode.acl, table.observation()).first;
  inode.acl.perm = flat::Permission(0000);
  ASSERT_TRUE(table.confirmDir(inode, boottimeNow()));
  EXPECT_EQ(bound->entry->dirAcl.lock()->perm, flat::Permission(0700));
  inode.nlink = 0;
  ASSERT_FALSE(table.confirmDir(inode, boottimeNow()));
  EXPECT_TRUE(table.attrs(*bound).attr);  // directory liveness is independent
}

// Notifications deliberately call back into the table: this also verifies that
// mutation methods release their lock before delivering kernel invalidations.
struct ObservedTable : BlobDirTable {
  ObservedTable()
      : BlobDirTable(64 * 1024, [this](auto ino) {
          EXPECT_NE(get(ino), nullptr);
          notified.push_back(ino);
        }) {}
  std::vector<meta::InodeId> notified;
};

TEST(TestBlobReadVersions, InFlightSelectionRetainsStaleUntilRegistration) {
  blobdir::ReadVersions versions;
  const auto uuid = Uuid::random();
  std::shared_ptr<blobdir::ReadVersion> selected;
  std::weak_ptr<blobdir::ReadVersion> original;
  {
    auto selection = versions.select();
    auto reader = versions.get(blobdir::BlobVersion{uuid});
    blobdir::ReadVersions::invalidate(reader);
    original = reader;
    reader.reset();
    selected = versions.get(blobdir::BlobVersion{uuid});
    EXPECT_EQ(selected, original.lock());
    EXPECT_TRUE(selected->stale);
  }
  selected.reset();
  EXPECT_TRUE(original.expired());
}

TEST(TestBlobReadVersions, OverlappingNewSelectionsDoNotRetainUnusedHistory) {
  blobdir::ReadVersions versions;
  auto first = versions.select();
  auto reader = versions.get(blobdir::BlobVersion{Uuid::random()});
  std::weak_ptr<blobdir::ReadVersion> retired = reader;
  blobdir::ReadVersions::invalidate(reader);
  reader.reset();
  EXPECT_FALSE(retired.expired());
  auto second = versions.select();
  first.reset();
  EXPECT_TRUE(retired.expired());
}

TEST(TestBlobReadVersions, SelectionRetainsOnlyVersionsInvalidatedWhileItWasPending) {
  blobdir::ReadVersions versions;
  const auto uuid = Uuid::random();
  auto reader = versions.get(blobdir::BlobVersion{uuid});
  std::weak_ptr<blobdir::ReadVersion> original = reader;
  auto first = versions.select();
  blobdir::ReadVersions::invalidate(reader);
  auto second = versions.select();
  blobdir::ReadVersions::invalidate(reader);  // repeated evidence must not pin into newer selections
  reader.reset();
  EXPECT_FALSE(original.expired());
  first.reset();
  EXPECT_TRUE(original.expired());

  auto healthy = versions.get(blobdir::BlobVersion{Uuid::random()});
  std::weak_ptr<blobdir::ReadVersion> unreferenced = healthy;
  healthy.reset();
  EXPECT_TRUE(unreferenced.expired());  // unrelated in-flight reads do not retain healthy history
}

TEST(TestBlobReadVersions, SelectedVersionOutlivesRegistryOwner) {
  std::shared_ptr<blobdir::ReadVersion> version;
  std::shared_ptr<void> pending;
  {
    blobdir::ReadVersions versions;
    pending = versions.select();
    version = versions.get(blobdir::BlobVersion{Uuid::random()});
  }
  std::weak_ptr<blobdir::ReadVersion> weak = version;
  blobdir::ReadVersions::invalidate(version);
  EXPECT_TRUE(version->stale);
  version.reset();
  EXPECT_FALSE(weak.expired());
  pending.reset();
  EXPECT_TRUE(weak.expired());  // registry and pending selections form no ownership cycle
}

TEST(TestBlobDirTable, NormalInodeSurvivesVersionsDeletionAndRecreation) {
  BlobDirTable table;
  auto first = table.bindObserved(kDir, {}, kName, attrOf(Uuid::random()), {}, table.observation()).first;
  table.openHandle(first->vino);
  for (int i = 0; i < 20; ++i) {
    const auto attr = attrOf(Uuid::random(), i + 1);
    auto current = table.bindObserved(kDir, {}, kName, attr, {}, table.observation()).first;
    EXPECT_EQ(current, first);  // stable binding, not newly allocated snapshots
    EXPECT_EQ(table.attrs(*current).attr->putUuid, attr.putUuid);
    table.release(current->vino, 1);
  }
  auto before = table.attrs(*first);
  auto version = first->entry->versions->get(before.attr->version());
  table.unbindName(kDir, kName, before.attr->putUuid, table.observation());
  EXPECT_FALSE(table.attrs(*first).attr);
  EXPECT_FALSE(table.readHint(*first->entry).attr);
  EXPECT_FALSE(version->stale.load());
  auto recreated = table.bindObserved(kDir, {}, kName, attrOf(Uuid::random()), {}, table.observation()).first;
  EXPECT_EQ(recreated, first);
  EXPECT_TRUE(table.attrs(*recreated).attr);
  table.release(first->vino, 2);
  ASSERT_NE(table.get(first->vino), nullptr);
  table.closeHandle(first->vino);
  EXPECT_EQ(table.get(first->vino), nullptr);
  auto later = table.bindObserved(kDir, {}, kName, attrOf(Uuid::random()), {}, table.observation()).first;
  EXPECT_NE(later->vino, first->vino);
  table.release(later->vino, 1);
}

TEST(TestBlobDirTable, FirstReadRefreshUpdatesSharedHintAndKeepsInode) {
  ObservedTable table;
  auto first = table.bindObserved(kDir, {}, kName, attrOf(Uuid::random(), 0), {}, table.observation()).first;
  auto snapshot = table.attrs(*first);
  const auto next = attrOf(Uuid::random(), 200);
  table.observe(kDir, kName, next, table.observation());
  EXPECT_EQ(table.notified, std::vector{first->vino});
  EXPECT_EQ(table.attrs(*first).attr->putUuid, next.putUuid);
  EXPECT_EQ(table.readHint(*first->entry).attr->length, 200);
  EXPECT_EQ(snapshot.attr->length, 0);
  auto lookup = table.bindObserved(kDir, {}, kName, next, {}, table.observation()).first;
  EXPECT_EQ(lookup, first);
  table.release(first->vino, 2);
}

TEST(TestBlobDirTable, FirstNonzeroTimestampSurvivesReplicaChangesUntilReplacement) {
  BlobDirTable table;
  const auto uuid = Uuid::random();
  BlobAttr observed{128, uuid, {}, {}};
  const auto lookupStarted = table.observation();
  table.bindObserved(kDir, {}, kName, observed, {}, lookupStarted);

  const auto firstTime = UtcTime::fromMicroseconds(200);
  observed.timestamp = firstTime;
  auto [inode, reply] = table.bindObserved(kDir, {}, kName, observed, {}, lookupStarted);
  ASSERT_TRUE(reply.attr);
  EXPECT_EQ(reply.attr->timestamp, firstTime);

  for (auto replicaTime : {UtcTime::fromMicroseconds(100), UtcTime::fromMicroseconds(300), UtcTime{}}) {
    observed.timestamp = replicaTime;
    table.observe(kDir, kName, observed, table.observation());
    auto attrs = table.attrs(*inode);
    ASSERT_TRUE(attrs.attr);
    EXPECT_EQ(attrs.attr->timestamp, firstTime);
  }

  BlobAttr replacement{256, Uuid::random(), UtcTime::fromMicroseconds(150), {}};
  table.observe(kDir, kName, replacement, table.observation());
  auto attrs = table.attrs(*inode);
  ASSERT_TRUE(attrs.attr);
  EXPECT_EQ(attrs.attr->timestamp, replacement.timestamp);
}

TEST(TestBlobDirTable, PublicationAndConcurrentLookupShareTheFirstTimestamp) {
  for (bool lookupFirst : {false, true}) {
    BlobDirTable table;
    BlobAttr published{128, Uuid::random(), {}, {}};
    auto writer = table.bindProvisional(kDir, {}, kName, published.putUuid, {});
    const auto before = table.observation();
    auto replica = published;
    replica.timestamp = UtcTime::fromMicroseconds(100);
    if (!lookupFirst) table.commitPublished(*writer, published, before);
    auto [inode, reply] = table.bindObserved(kDir, {}, kName, replica, {}, before);
    if (lookupFirst) table.commitPublished(*writer, published, before);
    ASSERT_TRUE(reply.attr);
    if (lookupFirst) {
      EXPECT_EQ(reply.attr->timestamp, replica.timestamp);
    }
    EXPECT_NE(reply.attr->timestamp, UtcTime{});
    EXPECT_EQ(table.attrs(*writer).attr->timestamp, reply.attr->timestamp);
    table.unbindName(kDir, kName, replica.putUuid, table.observation());
    EXPECT_EQ(table.attrs(*writer).attr->timestamp, reply.attr->timestamp);
    table.release(inode->vino, 1);
    table.release(writer->vino, 1);
  }
}

TEST(TestBlobDirTable, PersistedMtimeWinsOverCachedReplicaTime) {
  for (bool concurrent : {false, true}) {
    ObservedTable table;
    BlobAttr fallback{128, Uuid::random(), UtcTime::fromMicroseconds(300), {}};
    const auto before = table.observation();
    auto inode = table.bindObserved(kDir, {}, kName, fallback, {}, before).first;
    auto persisted = fallback;
    persisted.timestamp = UtcTime::fromMicroseconds(100);
    persisted.hasPersistedMtime = true;
    table.observe(kDir, kName, persisted, concurrent ? before : table.observation());
    EXPECT_EQ(table.notified, std::vector{inode->vino});
    table.observe(kDir, kName, fallback, table.observation());
    auto attrs = table.attrs(*inode);
    ASSERT_TRUE(attrs.attr);
    EXPECT_TRUE(attrs.attr->hasPersistedMtime);
    EXPECT_EQ(attrs.attr->timestamp, persisted.timestamp);
    table.release(inode->vino, 1);
  }
}

TEST(TestBlobDirTable, PublishedWriterAndPathUsePersistedMtime) {
  BlobDirTable table;
  BlobAttr replica{128, Uuid::random(), UtcTime::fromMicroseconds(300), {}};
  auto writer = table.bindProvisional(kDir, {}, kName, replica.putUuid, {});
  const auto before = table.observation();
  auto inode = table.bindObserved(kDir, {}, kName, replica, {}, before).first;
  auto published = replica;
  published.timestamp = UtcTime::fromMicroseconds(100);
  published.hasPersistedMtime = true;
  table.commitPublished(*writer, published, before);
  EXPECT_EQ(table.attrs(*inode).attr->timestamp, published.timestamp);
  EXPECT_EQ(table.attrs(*writer).attr->timestamp, published.timestamp);
  table.release(writer->vino, 1);
  table.release(inode->vino, 1);
}

TEST(TestBlobDirTable, SequenceChangeRefreshesAttributesAndIsolatesStaleReaders) {
  ObservedTable table;
  const auto uuid = Uuid::random();
  auto old = attrOf(uuid, 64, 3), appended = attrOf(uuid, 200, 4);
  old.timestamp = UtcTime::fromMicroseconds(100);
  appended.timestamp = UtcTime::fromMicroseconds(200);
  auto inode = table.bindObserved(kDir, {}, kName, old, {}, table.observation()).first;
  auto &versions = *inode->entry->versions;
  auto oldReader = versions.get(old.version());
  const auto oldQuery = table.observation();
  auto [bound, reply] = table.bindObserved(kDir, {}, kName, appended, {}, table.observation());
  EXPECT_EQ(bound, inode);
  ASSERT_TRUE(reply.attr);
  EXPECT_EQ(reply.attr->seq, appended.seq);
  EXPECT_EQ(reply.attr->length, appended.length);
  EXPECT_EQ(reply.attr->timestamp, appended.timestamp);
  EXPECT_EQ(table.notified, std::vector{inode->vino});
  EXPECT_FALSE(oldReader->stale);

  blobdir::ReadVersions::invalidate(oldReader);
  std::weak_ptr<blobdir::ReadVersion> cached = versions.get(appended.version());
  auto currentReader = cached.lock();  // the name cache retains this sequence's token
  ASSERT_TRUE(currentReader);
  EXPECT_FALSE(currentReader->stale);
  table.notified.clear();
  table.observe(kDir, kName, old, oldQuery);
  const auto hint = table.readHint(*inode->entry);
  ASSERT_TRUE(hint.attr);
  EXPECT_EQ(hint.attr->seq, appended.seq);
  EXPECT_TRUE(hint.needsRefresh);
  EXPECT_EQ(table.notified, std::vector{inode->vino});
}

TEST(TestBlobDirTable, LateLegacyMutationsPreserveNewSequence) {
  for (uint64_t length : {64, 200}) {
    SCOPED_TRACE(length);
    ObservedTable table;
    const auto uuid = Uuid::random();
    const auto legacy = attrOf(uuid, 64), versioned = attrOf(uuid, length, 1);
    auto inode = table.bindObserved(kDir, {}, kName, legacy, {}, table.observation()).first;
    const auto startedAt = table.observation();
    table.observe(kDir, kName, versioned, table.observation());
    EXPECT_EQ(table.notified, std::vector{inode->vino});
    table.notified.clear();
    table.unbindName(kDir, kName, uuid, startedAt);
    table.commitSuperseded(*inode, uuid);
    const auto hint = table.readHint(*inode->entry);
    ASSERT_TRUE(hint.attr);
    EXPECT_EQ(hint.attr->seq, versioned.seq);
    EXPECT_FALSE(hint.needsRefresh);
    EXPECT_TRUE(table.notified.empty());
  }
}

TEST(TestBlobDirTable, LateLookupAndListCannotUndoCommitIncludingInitiallyUnboundName) {
  for (bool existing : {false, true}) {
    BlobDirTable table;
    const auto a = attrOf(Uuid::random()), b = attrOf(Uuid::random(), 200);
    if (existing) table.bindObserved(kDir, {}, kName, a, {}, table.observation());
    const auto query = table.observation();
    auto writer = table.bindProvisional(kDir, {}, kName, b.putUuid, {});
    table.commitPublished(*writer, b, table.observation());
    auto late = table.bindObserved(kDir, {}, kName, a, {}, query).first;
    EXPECT_EQ(table.attrs(*late).attr->putUuid, b.putUuid);
    EXPECT_TRUE(table.attrs(*late).needsRefresh);
    EXPECT_EQ(table.attrs(*writer).attr->length, 200);
    table.observe(kDir, kName, b, table.observation());
    EXPECT_FALSE(table.attrs(*late).needsRefresh);
  }
}

TEST(TestBlobDirTable, ConflictingQueryDefersRepairAndOlderQueryCannotClearInvalidation) {
  ObservedTable table;
  const auto a = attrOf(Uuid::random()), b = attrOf(Uuid::random(), 20);
  const auto c = attrOf(Uuid::random()), d = attrOf(Uuid::random());
  auto inode = table.bindObserved(kDir, {}, kName, a, {}, table.observation()).first;
  const auto before = table.observation();
  table.commitPublished(*inode, b, before);
  table.notified.clear();
  table.observe(kDir, kName, b, before);
  EXPECT_TRUE(table.notified.empty());
  EXPECT_FALSE(table.attrs(*inode).needsRefresh);
  table.observe(kDir, kName, c, before);
  EXPECT_EQ(table.notified, std::vector{inode->vino});
  const auto query = table.observation();
  EXPECT_EQ(table.attrs(*inode).attr->length, 20);
  table.observe(kDir, kName, d, before);
  EXPECT_GT(table.observation(), query);
  table.observe(kDir, kName, b, query);
  EXPECT_TRUE(table.attrs(*inode).needsRefresh);
  table.observe(kDir, kName, b, table.observation());
  EXPECT_FALSE(table.attrs(*inode).needsRefresh);
  table.observe(kDir, kName, c, before);
  table.commitPublished(*inode, d, table.observation());
  EXPECT_FALSE(table.attrs(*inode).needsRefresh);
}

TEST(TestBlobDirTable, MissingObservationsAndLateUnlinkPreserveNewerPublication) {
  ObservedTable table;
  const auto a = attrOf(Uuid::random()), b = attrOf(Uuid::random());
  auto first = table.bindObserved(kDir, {}, kName, a, {}, table.observation()).first;
  const auto oldLookup = table.observation();
  table.commitPublished(*first, b, oldLookup);
  table.observe(kDir, kName, {}, oldLookup);
  EXPECT_TRUE(table.attrs(*first).attr);
  EXPECT_TRUE(table.attrs(*first).needsRefresh);
  table.observe(kDir, kName, b, table.observation());
  table.notified.clear();
  table.unbindName(kDir, kName, a.putUuid, oldLookup);
  EXPECT_TRUE(table.notified.empty());
  EXPECT_TRUE(table.attrs(*first).attr);
  table.observe(kDir, kName, {}, table.observation());
  EXPECT_FALSE(table.attrs(*first).attr);
  EXPECT_FALSE(table.attrs(*first).needsRefresh);
  table.observe(kDir, kName, a, oldLookup);
  EXPECT_FALSE(table.attrs(*first).attr);
  EXPECT_TRUE(table.attrs(*first).needsRefresh);
}

TEST(TestBlobDirTable, PositiveRepliesSurviveLateMissingObservation) {
  for (bool alreadyAbsent : {false, true}) {
    for (bool lookupOrList : {false, true}) {
      ObservedTable table;
      const auto old = attrOf(Uuid::random()), recreated = attrOf(Uuid::random(), 200);
      auto inode = table.bindObserved(kDir, {}, kName, old, {}, table.observation()).first;
      if (alreadyAbsent) table.observe(kDir, kName, {}, table.observation());
      const auto negativeQuery = table.observation();
      // The name is recreated remotely before this positive query begins.
      const auto positiveQuery = table.observation();
      auto fromReplica = recreated;
      fromReplica.timestamp = UtcTime::fromMicroseconds(100);
      table.observe(kDir, kName, {}, negativeQuery);  // the older miss arrives late
      table.notified.clear();
      BlobAttrs reply;
      if (lookupOrList) {
        auto [bound, snapshot] = table.bindObserved(kDir, {}, kName, fromReplica, {}, positiveQuery);
        EXPECT_EQ(bound, inode);
        reply = snapshot;
        table.release(bound->vino, 1);
      } else {
        table.observe(kDir, kName, fromReplica, positiveQuery);
        reply = table.attrs(*inode, fromReplica);  // GETATTR/open response selection
      }
      ASSERT_TRUE(reply.attr);
      EXPECT_EQ(reply.attr->putUuid, recreated.putUuid);
      EXPECT_EQ(reply.attr->timestamp, fromReplica.timestamp);
      EXPECT_TRUE(reply.needsRefresh);  // timeout=0, never cache the racing reply
      EXPECT_EQ(table.notified, std::vector{inode->vino});
      EXPECT_FALSE(table.attrs(*inode).attr);
      EXPECT_TRUE(table.attrs(*inode).needsRefresh);
      EXPECT_FALSE(table.readHint(*inode->entry).attr);
      // A subsequent query can publish normally; the reply did not clear the conflict.
      fromReplica.timestamp = UtcTime::fromMicroseconds(200);
      table.observe(kDir, kName, fromReplica, table.observation());
      EXPECT_EQ(table.attrs(*inode).attr->putUuid, recreated.putUuid);
      EXPECT_EQ(table.attrs(*inode).attr->timestamp, reply.attr->timestamp);
      EXPECT_FALSE(table.attrs(*inode).needsRefresh);
      table.release(inode->vino, 1);
      EXPECT_FALSE(table.get(inode->vino));
    }
  }
}

TEST(TestBlobDirTable, BindReplySnapshotSurvivesDeletionDuringNotification) {
  bool removeOnNotify = false;
  const auto old = attrOf(Uuid::random()), current = attrOf(Uuid::random());
  BlobDirTable table(8, [&](meta::InodeId) {
    if (std::exchange(removeOnNotify, false)) table.unbindName(kDir, kName, current.putUuid, table.observation());
  });
  auto inode = table.bindObserved(kDir, {}, kName, old, {}, table.observation()).first;
  removeOnNotify = true;
  auto [bound, reply] = table.bindObserved(kDir, {}, kName, current, {}, table.observation());
  EXPECT_EQ(bound, inode);
  ASSERT_TRUE(reply.attr);
  EXPECT_EQ(reply.attr->putUuid, current.putUuid);
  EXPECT_FALSE(table.attrs(*inode).attr);
  table.release(inode->vino, 2);
  EXPECT_FALSE(table.get(inode->vino));
}

TEST(TestBlobDirTable, QueryObservationCannotReplacePrivateAttributes) {
  BlobDirTable table;
  const auto own = attrOf(Uuid::random()), other = attrOf(Uuid::random());
  auto writer = table.bindProvisional(kDir, {}, kName, own.putUuid, {});
  auto reply = table.attrs(*writer, other);
  ASSERT_TRUE(reply.attr);
  EXPECT_EQ(reply.attr->putUuid, own.putUuid);
  table.revokePrivate(*writer);
  EXPECT_FALSE(table.attrs(*writer, other).attr);
  table.release(writer->vino, 1);
}

TEST(TestBlobDirTable, DeleteClearsUnchangedOldCacheButNotConcurrentRecreation) {
  for (bool concurrent : {false, true}) {
    BlobDirTable table;
    auto old = table.bindObserved(kDir, {}, kName, attrOf(Uuid::random()), {}, table.observation()).first;
    const auto before = table.observation();
    if (concurrent) table.commitPublished(*old, attrOf(Uuid::random()), before);
    table.unbindName(kDir, kName, Uuid::random(), before);
    EXPECT_EQ(table.attrs(*old).attr.has_value(), concurrent);
  }
}

TEST(TestBlobDirTable, PrivatePublicationKeepsOwnAttributesAndDoesNotPublishOtherWriters) {
  ObservedTable table;
  const auto a = attrOf(Uuid::random(), 10), b = attrOf(Uuid::random(), 20), c = attrOf(Uuid::random(), 30);
  auto normal = table.bindObserved(kDir, {}, kName, a, {}, table.observation()).first;
  auto writer = table.bindProvisional(kDir, {}, kName, b.putUuid, {});
  auto pending = table.bindProvisional(kDir, {}, kName, Uuid::random(), {});
  EXPECT_EQ(writer->entry, normal->entry);
  EXPECT_NE(writer->vino, normal->vino);
  EXPECT_EQ(table.attrs(*writer).attr->length, 0);
  table.commitPublished(*writer, b, table.observation());
  EXPECT_EQ(table.notified, (std::vector{normal->vino, writer->vino}));
  EXPECT_EQ(table.attrs(*writer).publication, BlobInode::Publication::Published);
  EXPECT_EQ(table.attrs(*normal).attr->length, 20);
  EXPECT_EQ(table.attrs(*writer).attr->length, 20);
  table.notified.clear();
  table.commitPublished(*normal, c, table.observation());
  EXPECT_EQ(table.notified, std::vector{normal->vino});  // private attrs did not change
  EXPECT_EQ(table.attrs(*normal).attr->length, 30);
  EXPECT_EQ(table.attrs(*writer).attr->length, 20);
  EXPECT_EQ(table.attrs(*pending).publication, BlobInode::Publication::Pending);
  EXPECT_EQ(table.attrs(*pending).attr->length, 0);
  table.notified.clear();
  table.unbindName(kDir, kName, c.putUuid, table.observation());
  EXPECT_EQ(table.notified, std::vector{normal->vino});
  EXPECT_FALSE(table.attrs(*normal).attr);
  ASSERT_TRUE(table.attrs(*writer).attr);
  EXPECT_EQ(table.attrs(*writer).attr->length, 20);
  EXPECT_FALSE(table.attrs(*writer).needsRefresh);
  table.notified.clear();
  auto rebuilt = table.bindObserved(kDir, {}, kName, a, {}, table.observation()).first;
  EXPECT_EQ(rebuilt, normal);
  EXPECT_EQ(table.notified, std::vector{normal->vino});
  EXPECT_EQ(table.attrs(*writer).attr->length, 20);
  const auto query = table.observation();
  table.commitPublished(*normal, c, query);
  table.notified.clear();
  table.observe(kDir, kName, b, query);  // conflicting observation requires normal-attribute repair
  EXPECT_TRUE(table.attrs(*normal).needsRefresh);
  EXPECT_FALSE(table.attrs(*writer).needsRefresh);
  EXPECT_EQ(table.attrs(*writer).attr->length, 20);
  EXPECT_EQ(table.notified, std::vector{normal->vino});
}

TEST(TestBlobDirTable, PrivateAttributesNeverRevalidateOrBroadcastWithoutNormalInode) {
  ObservedTable table;
  const auto a = attrOf(Uuid::random(), 10), b = attrOf(Uuid::random(), 20);
  auto first = table.bindProvisional(kDir, {}, kName, a.putUuid, {});
  auto second = table.bindProvisional(kDir, {}, kName, b.putUuid, {});
  table.commitPublished(*first, a, table.observation());
  EXPECT_EQ(table.notified, std::vector{first->vino});
  table.notified.clear();
  table.commitPublished(*second, b, table.observation());
  EXPECT_EQ(table.notified, std::vector{second->vino});
  table.notified.clear();
  const auto oldQuery = table.observation();
  table.unbindName(kDir, kName, b.putUuid, oldQuery);
  table.observe(kDir, kName, a, oldQuery);
  EXPECT_TRUE(table.notified.empty());
  EXPECT_TRUE(table.readHint(*first->entry).needsRefresh);
  EXPECT_FALSE(table.attrs(*first).needsRefresh);
  EXPECT_FALSE(table.attrs(*second).needsRefresh);
  EXPECT_EQ(table.attrs(*first).attr->length, 10);
  EXPECT_EQ(table.attrs(*second).attr->length, 20);
}

TEST(TestBlobDirTable, NameSurvivesPrivateHandlesAndIsReclaimedAfterLastBinding) {
  BlobDirTable table;
  const auto attr = attrOf(Uuid::random());
  auto normal = table.bindObserved(kDir, {}, kName, attr, {}, table.observation()).first;
  auto writer = table.bindProvisional(kDir, {}, kName, Uuid::random(), {});
  auto other = table.bindProvisional(kDir, {}, kName, Uuid::random(), {});
  const auto entry = normal->entry;
  table.openHandle(writer->vino);
  table.release(normal->vino, 1);
  EXPECT_EQ(table.get(normal->vino), nullptr);
  auto rebound = table.bindObserved(kDir, {}, kName, attr, {}, table.observation()).first;
  EXPECT_NE(rebound->vino, normal->vino);
  EXPECT_EQ(rebound->entry, entry);
  table.release(rebound->vino, 1);
  table.release(writer->vino, 1);
  table.release(other->vino, 1);
  EXPECT_NE(table.get(writer->vino), nullptr);
  table.closeHandle(writer->vino);
  EXPECT_EQ(table.get(writer->vino), nullptr);
  auto fresh = table.bindObserved(kDir, {}, kName, attr, {}, table.observation()).first;
  EXPECT_NE(fresh->entry, entry);
  table.release(fresh->vino, 1);
}

TEST(TestBlobDirTable, PrivateEmptyContinuationAndAbortKeepPublishedAttributes) {
  BlobDirTable table;
  const auto empty = attrOf(Uuid::random(), 0), contents = attrOf(Uuid::random(), 200);
  auto writer = table.bindProvisional(kDir, {}, kName, empty.putUuid, {});
  table.commitPublished(*writer, empty, table.observation());
  auto normal = table.bindObserved(kDir, {}, kName, empty, {}, table.observation()).first;
  EXPECT_NE(normal->vino, writer->vino);
  table.revokePrivate(*writer);
  EXPECT_EQ(table.attrs(*writer).publication, BlobInode::Publication::Published);
  table.commitPublished(*writer, contents, table.observation());
  EXPECT_EQ(table.attrs(*writer).attr->length, 200);
  EXPECT_EQ(table.attrs(*normal).attr->length, 200);
  table.release(writer->vino, 1);
  EXPECT_EQ(table.get(writer->vino), nullptr);
  auto pending = table.bindProvisional(kDir, {}, kName, Uuid::random(), {});
  table.revokePrivate(*pending);
  EXPECT_EQ(table.attrs(*pending).publication, BlobInode::Publication::Revoked);
  EXPECT_FALSE(table.attrs(*pending).attr);
  EXPECT_EQ(table.attrs(*normal).attr->length, 200);
}

TEST(TestBlobDirTable, SupersededDoesNotPublishSessionOrInvalidateNewerObservation) {
  ObservedTable table;
  const auto a = attrOf(Uuid::random()), b = attrOf(Uuid::random());
  auto normal = table.bindObserved(kDir, {}, kName, a, {}, table.observation()).first;
  auto writer = table.bindProvisional(kDir, {}, kName, Uuid::random(), {});
  table.commitSuperseded(*writer, a.putUuid);
  EXPECT_EQ(table.notified, std::vector{normal->vino});
  EXPECT_EQ(table.attrs(*writer).publication, BlobInode::Publication::Revoked);
  EXPECT_EQ(table.attrs(*normal).attr->putUuid, a.putUuid);
  EXPECT_TRUE(table.attrs(*normal).needsRefresh);
  table.bindObserved(kDir, {}, kName, b, {}, table.observation());
  table.notified.clear();
  table.commitSuperseded(*normal, a.putUuid);
  EXPECT_TRUE(table.notified.empty());
  EXPECT_EQ(table.attrs(*normal).attr->putUuid, b.putUuid);
  EXPECT_FALSE(table.attrs(*normal).needsRefresh);
}

TEST(TestBlobDirTable, NewerObservationSurvivesInvertedCommitCompletion) {
  BlobDirTable table;
  const auto old = attrOf(Uuid::random()), a = attrOf(Uuid::random(), 10), b = attrOf(Uuid::random(), 20);
  auto normal = table.bindObserved(kDir, {}, kName, old, {}, table.observation()).first;
  auto first = table.bindProvisional(kDir, {}, kName, a.putUuid, {});
  auto second = table.bindProvisional(kDir, {}, kName, b.putUuid, {});
  const auto startA = table.observation(), startB = table.observation();
  table.commitPublished(*second, b, startB);
  table.commitPublished(*first, a, startA);
  EXPECT_EQ(table.attrs(*normal).attr->putUuid, b.putUuid);
  EXPECT_TRUE(table.attrs(*normal).needsRefresh);
  EXPECT_EQ(table.attrs(*first).attr->putUuid, a.putUuid);
  EXPECT_EQ(table.attrs(*second).attr->putUuid, b.putUuid);
  table.observe(kDir, kName, b, table.observation());
  EXPECT_FALSE(table.attrs(*normal).needsRefresh);
}

TEST(TestBlobDirTable, CommitRacingOldQueryRequiresRevalidationWithoutLosingPrivateAttrs) {
  BlobDirTable table;
  const auto old = attrOf(Uuid::random(), 10), committed = attrOf(Uuid::random(), 200);
  auto normal = table.bindObserved(kDir, {}, kName, old, {}, table.observation()).first;
  auto writer = table.bindProvisional(kDir, {}, kName, committed.putUuid, {});
  const auto startedAt = table.observation();
  table.observe(kDir, kName, old, table.observation());
  table.commitPublished(*writer, committed, startedAt);
  EXPECT_TRUE(table.readHint(*normal->entry).needsRefresh);
  EXPECT_EQ(table.attrs(*writer).attr->length, 200);
  table.observe(kDir, kName, committed, table.observation());
  EXPECT_FALSE(table.readHint(*normal->entry).needsRefresh);
  EXPECT_EQ(table.attrs(*normal).attr->length, 200);
}

TEST(TestBlobDirTable, DirectorySnapshotReadsCurrentAttrsWithoutCreatingVersions) {
  BlobDirTable table;
  auto initial = table.bindObserved(kDir, {}, kName, attrOf(Uuid::random(), 3), {}, table.observation()).first;
  auto snapshot = table.attrs(*initial);
  table.commitPublished(*initial, attrOf(Uuid::random(), 8192), table.observation());
  const std::array ids{initial->vino};
  auto batch = table.getChildrenAttrs(ids, false);
  ASSERT_TRUE(batch.attrs[0]);
  EXPECT_EQ(batch.attrs[0]->length, 8192);
  EXPECT_EQ(snapshot.attr->length, 3);
  table.release(initial->vino, 1);
  EXPECT_EQ(table.get(initial->vino), nullptr);
}

TEST(TestBlobDirTable, VersionRegistryIsSharedOnlyWithinNormalNameContext) {
  BlobDirTable table;
  auto attr = attrOf(Uuid::random());
  auto one = table.bindObserved(kDir, {}, kName, attr, {}, table.observation()).first;
  auto other = table.bindObserved(kDir, {}, "other", attr, {}, table.observation()).first;
  auto version = one->entry->versions->get(attr.version());
  auto privateVersion = std::make_shared<blobdir::ReadVersion>(attr.version());
  blobdir::ReadVersions::invalidate(version);
  EXPECT_TRUE(one->entry->versions->get(attr.version())->stale);
  EXPECT_FALSE(other->entry->versions->get(attr.version())->stale);
  EXPECT_FALSE(privateVersion->stale);
}

TEST(TestBlobDirTable, GetChildrenAttrsOwnsCreditsUntilDelivery) {
  BlobDirTable table;
  auto bound = table.bindObserved(kDir, {}, kName, attrOf(Uuid::random()), {}, table.observation()).first;
  const std::array ids{bound->vino, bound->vino};
  {
    auto batch = table.getChildrenAttrs(ids, /*retain=*/true);
    ASSERT_TRUE(batch.attrs[0]);
    ASSERT_TRUE(batch.attrs[1]);
    table.release(bound->vino, 1);  // directory snapshot released before the reply
    ASSERT_NE(table.get(bound->vino), nullptr);
    batch.transferToKernel();
  }
  table.release(bound->vino, 1);  // one FORGET per delivered occurrence
  ASSERT_NE(table.get(bound->vino), nullptr);
  table.release(bound->vino, 1);
  EXPECT_EQ(table.get(bound->vino), nullptr);
}

TEST(TestBlobDirTable, UndeliveredGetChildrenAttrsReturnsCredits) {
  BlobDirTable table;
  auto bound = table.bindObserved(kDir, {}, kName, attrOf(Uuid::random()), {}, table.observation()).first;
  const std::array ids{bound->vino};
  {
    auto batch = table.getChildrenAttrs(ids, /*retain=*/true);
    ASSERT_TRUE(batch.attrs[0]);
    table.release(bound->vino, 1);
    ASSERT_NE(table.get(bound->vino), nullptr);
    // A later batch error, packing failure or failed fuse_reply_buf leaves
    // the batch undelivered. Its destruction must repay the whole credit.
  }
  EXPECT_EQ(table.get(bound->vino), nullptr);
}

TEST(TestBlobDirTable, GetChildrenAttrsMissingItemsNeverAcquireCredits) {
  for (bool retain : {false, true}) {
    BlobDirTable table;
    const auto generation = Uuid::random();
    auto removed = table.bindObserved(kDir, {}, kName, attrOf(generation), {}, table.observation()).first;
    table.unbindName(kDir, kName, generation, table.observation());
    auto provisional = table.bindProvisional(kDir, {}, "pending", Uuid::random(), {});
    auto forgotten = table.bindObserved(kDir, {}, "forgotten", attrOf(Uuid::random()), {}, table.observation()).first;
    table.release(forgotten->vino, 1);
    const std::array ids{removed->vino, provisional->vino, forgotten->vino, meta::InodeId::blobEntry(99999)};
    auto batch = table.getChildrenAttrs(ids, retain);
    ASSERT_EQ(batch.attrs.size(), ids.size());
    for (const auto &attrs : batch.attrs) {
      EXPECT_FALSE(attrs);
    }
    table.release(removed->vino, 1);
    table.release(provisional->vino, 1);
    for (auto id : ids) {
      EXPECT_EQ(table.get(id), nullptr);
    }
  }
}

TEST(TestBlobDirTable, MovingGetChildrenAttrsTransfersOwnershipOnce) {
  BlobDirTable table;
  auto first = table.bindObserved(kDir, {}, "first", attrOf(Uuid::random()), {}, table.observation()).first;
  auto second = table.bindObserved(kDir, {}, "second", attrOf(Uuid::random()), {}, table.observation()).first;
  const std::array firstIds{first->vino}, secondIds{second->vino};
  {
    auto firstBatch = table.getChildrenAttrs(firstIds, /*retain=*/true);
    auto secondBatch = table.getChildrenAttrs(secondIds, /*retain=*/true);
    table.release(first->vino, 1);
    table.release(second->vino, 1);
    firstBatch = std::move(secondBatch);
    EXPECT_EQ(table.get(first->vino), nullptr);
    EXPECT_NE(table.get(second->vino), nullptr);
    auto moved = std::move(firstBatch);
    ASSERT_TRUE(moved.attrs[0]);
  }
  EXPECT_EQ(table.get(second->vino), nullptr);
}

}  // namespace
}  // namespace hf3fs::fuse
