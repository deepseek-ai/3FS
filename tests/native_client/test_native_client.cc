// Unit tests for NativeClientImpl (TDD, no live cluster needed).
//
//   open:    T1 resolve existing, T1b truncate on size mismatch, T2 create+truncate,
//            T2b create race -> re-stat, T2c create error propagates
//   bounds:  T3a read beyond EOF rejected, T3b write beyond EOF rejected, T3c len==0 ok
//   delegate: T4 read delegates, T5 write delegates
//   meta:    T6 sync calls meta sync, T7 close is a no-op success

#include <folly/experimental/coro/BlockingWait.h>
#include <gtest/gtest.h>

#include "lib/native_client/NativeClientImpl.h"

namespace hf3fs::native {
namespace {

using namespace hf3fs::meta;

Inode makeFileInode(uint64_t inodeId, uint32_t chunkSize, uint32_t stripe, uint64_t length = 0) {
  auto layout = Layout::newChainRange(ChainTableId(1), ChainTableVersion(1), chunkSize, stripe, /*baseChainIndex=*/0);
  File f(layout);
  f.length = length;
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

  int statByPathCalls = 0;
  int createCalls = 0;
  int truncateCalls = 0;
  int syncCalls = 0;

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
  CoTryTask<Inode> sync(const UserInfo &, Inode inode, bool, bool, std::optional<VersionedLength>) override {
    ++syncCalls;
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

  CoTryTask<ssize_t> read(const UserInfo &, const Inode &, uint64_t off, uint8_t *, size_t len) override {
    ++readCalls;
    lastReadOff = off;
    lastReadLen = len;
    co_return readReturn;
  }
  CoTryTask<ssize_t> write(const UserInfo &, const Inode &, uint64_t off, const uint8_t *, size_t) override {
    ++writeCalls;
    lastWriteOff = off;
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

}  // namespace
}  // namespace hf3fs::native
