// Unit tests for NativeClientImpl (TDD, no live cluster needed).
//
//   open:    T1 resolve existing, T1b truncate on size mismatch, T2 create+truncate,
//            T2b create race -> re-stat, T2c create error propagates
//   bounds:  T3a read beyond EOF rejected, T3b write beyond EOF rejected, T3c len==0 ok
//   delegate: T4 read delegates, T5 write delegates
//   meta:    T6 sync calls meta sync, T7 close is a no-op success
//   fencing: T8 write stamps the sync hint with the begin-time truncateVer,
//            T9 beginWrite failure skips storage, T10 storage failure still
//            finishes (hint cleared), T11 extendStripe only when needed,
//            T12 batch_write merges the max extent, T13 sync consumes the
//            hint, T14 batch failure clears the hint

#include <folly/experimental/coro/BlockingWait.h>
#include <gtest/gtest.h>

#include "lib/native_client/NativeClientImpl.h"

namespace hf3fs::native {
namespace {

using namespace hf3fs::meta;

Inode makeFileInode(uint64_t inodeId,
                    uint32_t chunkSize,
                    uint32_t stripe,
                    uint64_t length = 0,
                    uint64_t truncateVer = 0,
                    uint32_t dynStripe = 0) {
  auto layout = Layout::newChainRange(ChainTableId(1), ChainTableVersion(1), chunkSize, stripe, /*baseChainIndex=*/0);
  File f(layout);
  f.length = length;
  f.truncateVer = truncateVer;
  f.dynStripe = dynStripe;
  return Inode(InodeId(inodeId), InodeData{std::move(f)});
}

class FakeMetaOps : public IMetaOps {
 public:
  std::vector<Result<Inode>> statByPathResult;
  Inode createResult;
  Inode truncateResult;
  Result<Inode> createErrorResult = makeError(StatusCode::kOK, "");  // if hasError, create returns it
  bool createShouldFail = false;
  int createFailsRemaining = 0;  // fail this many create calls, then succeed

  Inode extendStripeResult;
  bool extendStripeShouldFail = false;

  int statByPathCalls = 0;
  int createCalls = 0;
  int truncateCalls = 0;
  int syncCalls = 0;
  int extendStripeCalls = 0;
  uint32_t lastExtendStripe = 0;
  std::vector<std::optional<VersionedLength>> syncHints;  // hint recorded per sync call

  CoTryTask<std::vector<Result<Inode>>> batchStatByPath(const UserInfo &, std::vector<PathAt>, bool) override {
    ++statByPathCalls;
    co_return statByPathResult;
  }
  CoTryTask<Inode> create(const UserInfo &, InodeId, const hf3fs::Path &, std::optional<meta::client::SessionId>, Permission, int, std::optional<Layout>) override {
    ++createCalls;
    if (createShouldFail && createFailsRemaining > 0) {
      --createFailsRemaining;
      co_return createErrorResult;
    }
    co_return createResult;
  }
  CoTryTask<Inode> truncate(const UserInfo &, InodeId, uint64_t) override {
    ++truncateCalls;
    co_return truncateResult;
  }
  CoTryTask<Inode> extendStripe(const UserInfo &, InodeId, uint32_t stripe) override {
    ++extendStripeCalls;
    lastExtendStripe = stripe;
    if (extendStripeShouldFail) {
      co_return makeError(MetaCode::kNoPermission, "extend stripe denied");
    }
    co_return extendStripeResult;
  }
  CoTryTask<Inode> sync(const UserInfo &, Inode inode, bool, bool, std::optional<VersionedLength> hint) override {
    ++syncCalls;
    syncHints.push_back(hint);
    co_return inode;
  }
};

class FakeStorageOps : public IStorageOps {
 public:
  ssize_t readReturn = 0;
  ssize_t writeReturn = 0;
  int readCalls = 0;
  int writeCalls = 0;
  uint64_t lastReadOff = 0;
  size_t lastReadLen = 0;
  uint64_t lastWriteOff = 0;
  bool writeShouldFail = false;       // single write returns an error Result
  bool batchWriteShouldFail = false;  // batch write returns an error Result

  CoTryTask<ssize_t> read(const UserInfo &, const Inode &, uint64_t off, uint8_t *, size_t len) override {
    ++readCalls;
    lastReadOff = off;
    lastReadLen = len;
    co_return readReturn;
  }
  CoTryTask<ssize_t> write(const UserInfo &, const Inode &, uint64_t off, const uint8_t *, size_t) override {
    ++writeCalls;
    lastWriteOff = off;
    if (writeShouldFail) {
      co_return makeError(StatusCode::kUnknown, "storage down");
    }
    co_return writeReturn;
  }
  CoTryTask<std::vector<ssize_t>> batch_read(const UserInfo &, const Inode &,
                                             std::span<NativeClient::BatchIO> ios) override {
    ++readCalls;
    lastReadOff = ios.empty() ? 0 : ios.front().offset;
    lastReadLen = ios.empty() ? 0 : ios.front().len;
    std::vector<ssize_t> res;
    res.reserve(ios.size());
    for (size_t i = 0; i < ios.size(); ++i) res.push_back(readReturn);
    co_return res;
  }
  CoTryTask<std::vector<ssize_t>> batch_write(const UserInfo &, const Inode &,
                                              std::span<NativeClient::ConstBatchIO> ios) override {
    ++writeCalls;
    lastWriteOff = ios.empty() ? 0 : ios.front().offset;
    if (batchWriteShouldFail) {
      co_return makeError(StatusCode::kUnknown, "storage down");
    }
    std::vector<ssize_t> res;
    res.reserve(ios.size());
    for (size_t i = 0; i < ios.size(); ++i) res.push_back(writeReturn);
    co_return res;
  }
};

struct Fixture {
  std::shared_ptr<FakeMetaOps> meta = std::make_shared<FakeMetaOps>();
  std::shared_ptr<FakeStorageOps> storage = std::make_shared<FakeStorageOps>();
  NativeClientImpl client{meta, storage};
  UserInfo ui{Uid(0), Gid(0), ""};
};

// ---------- open ----------

// T1: open resolves existing file; no create, no truncate when size matches
TEST(NativeClientTest, OpenResolvesExistingFile) {
  Fixture f;
  f.meta->statByPathResult = {makeFileInode(42, 1 << 20, 4, /*length=*/8 << 20)};
  auto res = folly::coro::blockingWait(f.client.open(f.ui, "/data/hicache.0.bin", 8 << 20));
  ASSERT_TRUE(res.hasValue());
  EXPECT_EQ(f.meta->statByPathCalls, 1);
  EXPECT_EQ(f.meta->createCalls, 0);
  EXPECT_EQ(f.meta->truncateCalls, 0);
  EXPECT_EQ(res->inode.id, InodeId(42));
  EXPECT_EQ(res->size, 8u << 20);
}

// T1b: open truncates when existing size differs
TEST(NativeClientTest, OpenTruncatesWhenSizeDiffers) {
  Fixture f;
  f.meta->statByPathResult = {makeFileInode(42, 1 << 20, 4, /*length=*/4 << 20)};
  f.meta->truncateResult = makeFileInode(42, 1 << 20, 4, /*length=*/8 << 20);
  auto res = folly::coro::blockingWait(f.client.open(f.ui, "/f", 8 << 20));
  ASSERT_TRUE(res.hasValue());
  EXPECT_EQ(f.meta->truncateCalls, 1);
}

// T2: open creates + truncates when missing
TEST(NativeClientTest, OpenCreatesMissingFile) {
  Fixture f;
  f.meta->statByPathResult = {makeError(MetaCode::kNotFound, "no such file")};
  f.meta->createResult = makeFileInode(43, 1 << 20, 4);
  f.meta->truncateResult = f.meta->createResult;
  auto res = folly::coro::blockingWait(f.client.open(f.ui, "/data/new.bin", 8 << 20));
  ASSERT_TRUE(res.hasValue());
  EXPECT_EQ(f.meta->createCalls, 1);
  EXPECT_EQ(f.meta->truncateCalls, 1);
  EXPECT_EQ(res->inode.id, InodeId(43));
}

// T2b: create race — create returns kExists, open re-stats and succeeds
TEST(NativeClientTest, OpenCreateRaceRestat) {
  Fixture f;
  // two-phase fake: first stat -> NotFound, second stat -> the raced file
  struct TwoPhaseMeta : public FakeMetaOps {
    int phase = 0;
    Inode racedFile;
    CoTryTask<std::vector<Result<Inode>>> batchStatByPath(const UserInfo &u, std::vector<PathAt> p, bool b) override {
      ++statByPathCalls;
      if (phase++ == 0) {
        co_return std::vector<Result<Inode>>{makeError(MetaCode::kNotFound, "nf")};
      }
      co_return std::vector<Result<Inode>>{racedFile};
    }
  };
  auto meta = std::make_shared<TwoPhaseMeta>();
  meta->racedFile = makeFileInode(44, 1 << 20, 4, /*length=*/8 << 20);
  meta->createShouldFail = true;
  meta->createFailsRemaining = 1;
  meta->createErrorResult = makeError(MetaCode::kExists, "raced");
  meta->truncateResult = meta->racedFile;
  NativeClientImpl client(meta, f.storage);
  auto res = folly::coro::blockingWait(client.open(f.ui, "/f", 8 << 20));
  ASSERT_TRUE(res.hasValue()) << "create race should recover via re-stat";
  EXPECT_EQ(res->inode.id, InodeId(44));
}

// T2c: create hard error (not kExists) propagates
TEST(NativeClientTest, OpenCreateErrorPropagates) {
  Fixture f;
  f.meta->statByPathResult = {makeError(MetaCode::kNotFound, "nf")};
  f.meta->createShouldFail = true;
  f.meta->createFailsRemaining = 1;
  f.meta->createErrorResult = makeError(MetaCode::kNoPermission, "denied");
  auto res = folly::coro::blockingWait(f.client.open(f.ui, "/f", 8 << 20));
  ASSERT_FALSE(res.hasValue());
}

// ---------- bounds ----------

// T3a: read beyond declared size rejected
TEST(NativeClientTest, ReadBeyondSizeRejected) {
  Fixture f;
  f.meta->statByPathResult = {makeFileInode(42, 4, 2, /*length=*/16)};
  auto fh = folly::coro::blockingWait(f.client.open(f.ui, "/f", 16));
  ASSERT_TRUE(fh.hasValue());
  std::vector<uint8_t> buf(8);
  auto r = folly::coro::blockingWait(f.client.read(f.ui, *fh, /*off=*/12, buf.data(), 8));
  ASSERT_FALSE(r.hasValue());
  EXPECT_EQ(f.storage->readCalls, 0) << "out-of-bounds read must not reach storage";
}

// T3b: write beyond declared size rejected
TEST(NativeClientTest, WriteBeyondSizeRejected) {
  Fixture f;
  f.meta->statByPathResult = {makeFileInode(42, 4, 2, /*length=*/16)};
  auto fh = folly::coro::blockingWait(f.client.open(f.ui, "/f", 16));
  ASSERT_TRUE(fh.hasValue());
  std::vector<uint8_t> buf(8, 0xAB);
  auto r = folly::coro::blockingWait(f.client.write(f.ui, *fh, /*off=*/12, buf.data(), 8));
  ASSERT_FALSE(r.hasValue());
  EXPECT_EQ(f.storage->writeCalls, 0);
}

// T3c: zero-length read/write are no-ops
TEST(NativeClientTest, ZeroLengthNoop) {
  Fixture f;
  f.meta->statByPathResult = {makeFileInode(42, 4, 2, 16)};
  auto fh = folly::coro::blockingWait(f.client.open(f.ui, "/f", 16));
  ASSERT_TRUE(fh.hasValue());
  auto r = folly::coro::blockingWait(f.client.read(f.ui, *fh, 0, nullptr, 0));
  ASSERT_TRUE(r.hasValue());
  EXPECT_EQ(*r, 0);
  auto w = folly::coro::blockingWait(f.client.write(f.ui, *fh, 0, nullptr, 0));
  ASSERT_TRUE(w.hasValue());
  EXPECT_EQ(*w, 0);
  EXPECT_EQ(f.storage->readCalls, 0);
  EXPECT_EQ(f.storage->writeCalls, 0);
}

// ---------- delegate ----------

// T4: read delegates with resolved inode and byte range
TEST(NativeClientTest, ReadDelegatesToStorage) {
  Fixture f;
  f.meta->statByPathResult = {makeFileInode(42, 4, 2, 16)};
  f.storage->readReturn = 12;
  auto fh = folly::coro::blockingWait(f.client.open(f.ui, "/f", 16));
  ASSERT_TRUE(fh.hasValue());
  std::vector<uint8_t> buf(12);
  auto r = folly::coro::blockingWait(f.client.read(f.ui, *fh, /*off=*/2, buf.data(), buf.size()));
  ASSERT_TRUE(r.hasValue());
  EXPECT_EQ(*r, 12);
  EXPECT_EQ(f.storage->readCalls, 1);
  EXPECT_EQ(f.storage->lastReadOff, 2);
  EXPECT_EQ(f.storage->lastReadLen, 12);
}

// T5: write delegates
TEST(NativeClientTest, WriteDelegatesToStorage) {
  Fixture f;
  f.meta->statByPathResult = {makeFileInode(42, 4, 2, 16)};
  f.storage->writeReturn = 12;
  auto fh = folly::coro::blockingWait(f.client.open(f.ui, "/f", 16));
  ASSERT_TRUE(fh.hasValue());
  std::vector<uint8_t> buf(12, 0xAB);
  auto w = folly::coro::blockingWait(f.client.write(f.ui, *fh, /*off=*/2, buf.data(), buf.size()));
  ASSERT_TRUE(w.hasValue());
  EXPECT_EQ(*w, 12);
  EXPECT_EQ(f.storage->writeCalls, 1);
  EXPECT_EQ(f.storage->lastWriteOff, 2);
}

// ---------- meta ----------

// T6: sync calls meta sync
TEST(NativeClientTest, SyncPersistsLength) {
  Fixture f;
  f.meta->statByPathResult = {makeFileInode(42, 4, 2, 16)};
  auto fh = folly::coro::blockingWait(f.client.open(f.ui, "/f", 16));
  ASSERT_TRUE(fh.hasValue());
  auto s = folly::coro::blockingWait(f.client.sync(f.ui, *fh));
  ASSERT_TRUE(s.hasValue());
  EXPECT_EQ(f.meta->syncCalls, 1);
}

// T7: close is a no-op success
TEST(NativeClientTest, CloseNoop) {
  Fixture f;
  f.meta->statByPathResult = {makeFileInode(42, 4, 2, 16)};
  auto fh = folly::coro::blockingWait(f.client.open(f.ui, "/f", 16));
  ASSERT_TRUE(fh.hasValue());
  auto c = folly::coro::blockingWait(f.client.close(f.ui, *fh));
  ASSERT_TRUE(c.hasValue());
}

// ---------- truncate fencing ----------
//
// The FUSE daemon fences writes with begin/finish (IoRing.cc / FuseOps.cc):
// beginWrite snapshots the file's truncate version, finishWrite merges the
// write extent into a VersionedLength hint stamped with that snapshot, and
// sync forwards the hint — the meta server only applies a hint whose
// truncateVer still matches, so a write straddling a concurrent truncate
// cannot resurrect the pre-truncate length. (The storage WriteIO carries no
// updateVer from clients — StorageClientImpl always sends ChunkVer(0); the
// chunk-level updateVer check is internal to the storage service.)

// T8: write stamps the sync hint with the begin-time truncate version
TEST(NativeClientTest, WriteStampsSyncHintWithTruncateVer) {
  Fixture f;
  f.meta->statByPathResult = {makeFileInode(42, 4, 2, /*length=*/16, /*truncateVer=*/7)};
  auto fh = folly::coro::blockingWait(f.client.open(f.ui, "/f", 16));
  ASSERT_TRUE(fh.hasValue());
  std::vector<uint8_t> buf(8, 0xAB);
  f.storage->writeReturn = 8;
  auto w = folly::coro::blockingWait(f.client.write(f.ui, *fh, /*off=*/8, buf.data(), 8));
  ASSERT_TRUE(w.hasValue());
  EXPECT_EQ(*w, 8);
  auto s = folly::coro::blockingWait(f.client.sync(f.ui, *fh));
  ASSERT_TRUE(s.hasValue());
  ASSERT_EQ(f.meta->syncHints.size(), 1u);
  ASSERT_TRUE(f.meta->syncHints[0].has_value());
  EXPECT_EQ(f.meta->syncHints[0]->length, 16u);      // off + ret
  EXPECT_EQ(f.meta->syncHints[0]->truncateVer, 7u);  // begin-time snapshot
}

// T9: beginWrite failure (extendStripe RPC fails) — the storage write must
// not be called
TEST(NativeClientTest, BeginWriteFailureSkipsStorage) {
  Fixture f;
  // dynStripe=1, chunkSize=4, stripeSize=2: writing [8,16) needs stripe 2
  // (capped) > 1 -> extendStripe fires and fails
  f.meta->statByPathResult = {makeFileInode(42, 4, 2, 16, /*truncateVer=*/7, /*dynStripe=*/1)};
  f.meta->extendStripeShouldFail = true;
  auto fh = folly::coro::blockingWait(f.client.open(f.ui, "/f", 16));
  ASSERT_TRUE(fh.hasValue());
  std::vector<uint8_t> buf(8, 0xAB);
  auto w = folly::coro::blockingWait(f.client.write(f.ui, *fh, 8, buf.data(), 8));
  ASSERT_FALSE(w.hasValue());
  EXPECT_EQ(f.meta->extendStripeCalls, 1);
  EXPECT_EQ(f.storage->writeCalls, 0) << "beginWrite failure must not reach storage";
}

// T10: storage failure still runs finishWrite — observable as the hint being
// cleared (a prior successful write's hint must not survive a failed write)
TEST(NativeClientTest, StorageFailureStillFinishesWrite) {
  Fixture f;
  f.meta->statByPathResult = {makeFileInode(42, 4, 2, 16, /*truncateVer=*/7)};
  auto fh = folly::coro::blockingWait(f.client.open(f.ui, "/f", 16));
  ASSERT_TRUE(fh.hasValue());
  std::vector<uint8_t> buf(8, 0xAB);
  f.storage->writeReturn = 8;
  auto w1 = folly::coro::blockingWait(f.client.write(f.ui, *fh, 8, buf.data(), 8));
  ASSERT_TRUE(w1.hasValue());
  f.storage->writeShouldFail = true;
  auto w2 = folly::coro::blockingWait(f.client.write(f.ui, *fh, 0, buf.data(), 4));
  ASSERT_FALSE(w2.hasValue());
  auto s = folly::coro::blockingWait(f.client.sync(f.ui, *fh));
  ASSERT_TRUE(s.hasValue());
  ASSERT_EQ(f.meta->syncHints.size(), 1u);
  EXPECT_FALSE(f.meta->syncHints[0].has_value()) << "failed write must clear the hint";
}

// T11: extendStripe fires only when the write outgrows the current stripe
// count; the snapshot refreshes from the extendStripe response
TEST(NativeClientTest, ExtendStripeOnlyWhenNeeded) {
  // dynStripe == 0 (not enabled): pure local fast path, no RPC ever
  Fixture f;
  f.meta->statByPathResult = {makeFileInode(42, 4, 2, 16, 7)};
  auto fh = folly::coro::blockingWait(f.client.open(f.ui, "/f", 16));
  ASSERT_TRUE(fh.hasValue());
  std::vector<uint8_t> buf(8, 0xAB);
  f.storage->writeReturn = 8;
  ASSERT_TRUE(folly::coro::blockingWait(f.client.write(f.ui, *fh, 8, buf.data(), 8)).hasValue());
  EXPECT_EQ(f.meta->extendStripeCalls, 0) << "dynStripe == 0 must take the local fast path";

  // dynStripe=1, chunkSize=4, stripeSize=4: writing [8,16) needs stripe 4 > 1
  Fixture g;
  g.meta->statByPathResult = {makeFileInode(43, 4, 4, 16, /*truncateVer=*/7, /*dynStripe=*/1)};
  g.meta->extendStripeResult = makeFileInode(43, 4, 4, 16, /*truncateVer=*/9, /*dynStripe=*/4);
  auto fh2 = folly::coro::blockingWait(g.client.open(g.ui, "/f", 16));
  ASSERT_TRUE(fh2.hasValue());
  g.storage->writeReturn = 8;
  ASSERT_TRUE(folly::coro::blockingWait(g.client.write(g.ui, *fh2, 8, buf.data(), 8)).hasValue());
  EXPECT_EQ(g.meta->extendStripeCalls, 1);
  EXPECT_EQ(g.meta->lastExtendStripe, 4u);
  // snapshot refreshed from the extendStripe response (truncateVer 7 -> 9)
  ASSERT_TRUE(folly::coro::blockingWait(g.client.sync(g.ui, *fh2)).hasValue());
  ASSERT_EQ(g.meta->syncHints.size(), 1u);
  ASSERT_TRUE(g.meta->syncHints[0].has_value());
  EXPECT_EQ(g.meta->syncHints[0]->truncateVer, 9u);
}

// T12: batch_write merges the furthest extent into one hint (one beginWrite
// snapshot covers the whole single-file batch)
TEST(NativeClientTest, BatchWriteMergesHintMaxExtent) {
  Fixture f;
  f.meta->statByPathResult = {makeFileInode(42, 4, 2, 16, /*truncateVer=*/7)};
  auto fh = folly::coro::blockingWait(f.client.open(f.ui, "/f", 16));
  ASSERT_TRUE(fh.hasValue());
  std::vector<uint8_t> buf(16, 0xAB);
  std::vector<NativeClient::ConstBatchIO> ios = {{4, buf.data(), 4}, {12, buf.data(), 4}, {0, buf.data(), 2}};
  f.storage->writeReturn = 4;
  auto w = folly::coro::blockingWait(f.client.batch_write(f.ui, *fh, ios));
  ASSERT_TRUE(w.hasValue());
  ASSERT_EQ(w->size(), 3u);
  auto s = folly::coro::blockingWait(f.client.sync(f.ui, *fh));
  ASSERT_TRUE(s.hasValue());
  ASSERT_EQ(f.meta->syncHints.size(), 1u);
  ASSERT_TRUE(f.meta->syncHints[0].has_value());
  EXPECT_EQ(f.meta->syncHints[0]->length, 16u);      // max(off + ret) over entries
  EXPECT_EQ(f.meta->syncHints[0]->truncateVer, 7u);
}

// T13: sync consumes the hint — a second sync with no intervening writes
// sends the neutral {0, 0} hint
TEST(NativeClientTest, SyncConsumesHint) {
  Fixture f;
  f.meta->statByPathResult = {makeFileInode(42, 4, 2, 16, 7)};
  auto fh = folly::coro::blockingWait(f.client.open(f.ui, "/f", 16));
  ASSERT_TRUE(fh.hasValue());
  std::vector<uint8_t> buf(8, 0xAB);
  f.storage->writeReturn = 8;
  ASSERT_TRUE(folly::coro::blockingWait(f.client.write(f.ui, *fh, 8, buf.data(), 8)).hasValue());
  ASSERT_TRUE(folly::coro::blockingWait(f.client.sync(f.ui, *fh)).hasValue());
  ASSERT_TRUE(folly::coro::blockingWait(f.client.sync(f.ui, *fh)).hasValue());
  ASSERT_EQ(f.meta->syncHints.size(), 2u);
  ASSERT_TRUE(f.meta->syncHints[0].has_value());
  EXPECT_EQ(f.meta->syncHints[0]->length, 16u);
  ASSERT_TRUE(f.meta->syncHints[1].has_value());
  EXPECT_EQ(f.meta->syncHints[1]->length, 0u) << "hint consumed by the first sync";
  EXPECT_EQ(f.meta->syncHints[1]->truncateVer, 0u);
}

// T14: batch_write storage failure clears the accumulated hint
TEST(NativeClientTest, BatchWriteFailureClearsHint) {
  Fixture f;
  f.meta->statByPathResult = {makeFileInode(42, 4, 2, 16, 7)};
  auto fh = folly::coro::blockingWait(f.client.open(f.ui, "/f", 16));
  ASSERT_TRUE(fh.hasValue());
  std::vector<uint8_t> buf(8, 0xAB);
  f.storage->writeReturn = 8;
  ASSERT_TRUE(folly::coro::blockingWait(f.client.write(f.ui, *fh, 8, buf.data(), 8)).hasValue());
  std::vector<NativeClient::ConstBatchIO> ios = {{0, buf.data(), 4}};
  f.storage->batchWriteShouldFail = true;
  auto w = folly::coro::blockingWait(f.client.batch_write(f.ui, *fh, ios));
  ASSERT_FALSE(w.hasValue());
  auto s = folly::coro::blockingWait(f.client.sync(f.ui, *fh));
  ASSERT_TRUE(s.hasValue());
  ASSERT_EQ(f.meta->syncHints.size(), 1u);
  EXPECT_FALSE(f.meta->syncHints[0].has_value()) << "failed batch must clear the hint";
}

}  // namespace
}  // namespace hf3fs::native
