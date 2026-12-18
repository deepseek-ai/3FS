#include <algorithm>
#include <atomic>
#include <cstring>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/Collect.h>
#include <folly/experimental/coro/GtestHelpers.h>
#include <folly/experimental/coro/Timeout.h>
#include <folly/lang/Bits.h>
#include <gtest/gtest.h>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "client/blobdir/BlobDirectory.h"
#include "client/blobdir/Internal.h"
#include "client/blobdir/PutSession.h"
#include "client/storage/StorageClientImpl.h"
#include "client/storage/blob/StorageClientBlobImpl.h"
#include "common/net/ib/RDMABuf.h"
#include "common/utils/StatusCode.h"
#include "common/utils/Uuid.h"
#include "fbs/meta/Schema.h"
#include "fuse/BlobDir.h"
#include "lib/api/fuse.h"
#include "tests/GtestHelpers.h"
#include "tests/blobdir/Helpers.h"
#include "tests/common/net/ib/SetupIB.h"
#include "tests/lib/UnitTestFabric.h"

// Blob-granular BlobDirectory operations over a REAL storage cluster, parameterized
// over StorageClientImpl and StorageClientBlobImpl (via UnitTestFabric). These targets
// use CR chains; direct-EC coverage lives in tests/storage/blob/TestBlobClientInterface.cc.
// The InMem test client is deliberately not used here:
// it now models etag round-trips (enough for the meta mock-cluster GC tests in
// tests/meta), but the engine-only behaviors under test — the atomic combined
// [chunk 0, index] commit batch, the server-side conditional-write scope and replica
// quorum — are exactly what an in-memory map cannot reproduce. The pure
// chunk-id encoding unit tests, which touch no storage, stay in tests/client.

namespace hf3fs::blobdir {

struct PutSessionTestAccess {
  static size_t headBufferCapacity(const BlobDirectory::PutSession &session) { return session.chunk0Buf_.capacity(); }
};

namespace {

using hf3fs::test::SystemSetupConfig;
using hf3fs::test::UnitTestFabric;
using storage::ChunkId;
using StorageImpl = storage::client::StorageClient::ImplementationType;

const meta::InodeId kDir(0x1122334455667788);

storage::ETag versionedTag(const Uuid &uuid, uint64_t seq) {
  const auto bigEndian = folly::Endian::big(seq);
  auto bytes = uuid.asString();
  bytes.append(reinterpret_cast<const char *>(&bigEndian), sizeof(bigEndian));
  return bytes;
}

class TestBlobDirectoryIO : public UnitTestFabric, public ::testing::TestWithParam<StorageImpl> {
 protected:
  static constexpr uint32_t kChunkSize = 4096;

  TestBlobDirectoryIO()
      : UnitTestFabric(SystemSetupConfig{
            kChunkSize /*chunkSize: the storage target's size classes span kChunkSize*/,
            4 /*numChains: the layout below stripes over chain indexes 1..4*/,
            1 /*numReplicas*/,
            1 /*numStorageNodes*/,
            {folly::fs::temp_directory_path()} /*dataPaths*/,
        }) {}

  void SetUp() override {
    net::test::SetupIB::SetUpTestSuite();
    setupConfig_.set_client_impl_type(GetParam());
    ASSERT_TRUE(setUpStorageSystem());
    if (GetParam() == StorageImpl::Blob) {
      auto *blob = dynamic_cast<storage::client::blob::StorageClientBlobImpl *>(storageClient_.get());
      ASSERT_NE(blob, nullptr);
      indexStorage_ = &blob->getRawClient();
      for (auto &config : serverConfigs_) {
        config.storage().set_reject_non_blob_client(true);
      }
    } else {
      ASSERT_NE(dynamic_cast<storage::client::StorageClientImpl *>(storageClient_.get()), nullptr);
      indexStorage_ = storageClient_.get();
    }
    // pool buffers must fit a chunk and the largest single IO below; it doubles as the
    // directory's put-commit staging pool.
    bufPool_ = net::RDMABufPool::create(64 << 10, 16);
    dir_ = std::make_unique<BlobDirectory>(storageClient_, bufPool_);
    // the caller-owned registered IO memory the buffer-taking APIs require (the FUSE
    // role); one pool buffer covers every IO in these tests
    ioRdma_ = folly::coro::blockingWait(bufPool_->allocate());
    ASSERT_TRUE(ioRdma_.valid());
    ioBuf_ = std::make_unique<storage::client::IOBuffer>(ioRdma_);
  }

  void TearDown() override {
    ioBuf_.reset();
    ioRdma_ = {};
    dir_.reset();
    bufPool_.reset();
    indexStorage_ = nullptr;
    tearDownStorageSystem();
  }

  uint8_t *io() { return ioRdma_.ptr(); }

  /* The buffer-taking APIs staged through the leased IO memory. */

  CoTryTask<void> putT(std::string_view name, BlobDirectory::PutMode mode, const std::vector<uint8_t> &data) {
    std::memcpy(io(), data.data(), data.size());
    co_return co_await hf3fs::tests::putBlob(*dir_, user_, kDir, layout_, name, mode, io(), data.size(), ioBuf_.get());
  }

  // pinned read against `attr`, the FUSE stat-at-open / read-against-the-pin pattern
  CoTryTask<uint64_t> readT(std::string_view name,
                            const BlobDirectory::BlobAttr &attr,
                            uint64_t offset,
                            uint8_t *out,
                            uint64_t len) {
    auto n = co_await dir_->readBlob(user_, kDir, layout_, name, attr, offset, io(), len, ioBuf_.get());
    CO_RETURN_ON_ERROR(n);
    std::memcpy(out, io(), *n);
    co_return *n;
  }

  CoTryTask<void> writeT(BlobDirectory::PutSession &session, uint64_t offset, const uint8_t *data, size_t size) {
    std::memcpy(io(), data, size);
    co_return co_await session.write(offset, io(), size, ioBuf_.get());
  }

  static std::vector<uint8_t> pattern(size_t size, uint8_t salt = 0) {
    std::vector<uint8_t> data(size);
    for (size_t i = 0; i < size; i++) {
      data[i] = uint8_t(i * 131 + 7 + salt);
    }
    return data;
  }

  // open-time attr: stat once, read against it afterwards (the FUSE lookup/open pattern)
  CoTask<void> statExisting(std::string_view name, BlobDirectory::BlobAttr &out) {
    auto attr = co_await dir_->statBlob(user_, kDir, layout_, name);
    CO_ASSERT_OK(attr);
    CO_ASSERT_TRUE(attr->has_value());
    out = **attr;
  }

  CoTask<void> putAndVerify(std::string_view name, const std::vector<uint8_t> &payload) {
    CO_ASSERT_OK(co_await putT(name, BlobDirectory::PutMode::kFailIfExists, payload));

    BlobDirectory::BlobAttr attr;
    co_await statExisting(name, attr);
    CO_ASSERT_EQ(attr.length, payload.size());
    CO_ASSERT_NE(attr.putUuid, Uuid::zero());  // every generation carries its put uuid (from the etag)

    // the stat'd generation serves pinned reads
    std::vector<uint8_t> readBuf(payload.size() + 16, 0);
    auto n = co_await readT(name, attr, 0, readBuf.data(), readBuf.size());
    CO_ASSERT_OK(n);
    CO_ASSERT_EQ(*n, payload.size());
    CO_ASSERT_TRUE(std::equal(payload.begin(), payload.end(), readBuf.begin()));
  }

  // stat + pinned read of an existing blob, the FUSE lookup-then-read shape in one call
  CoTryTask<uint64_t> readExisting(std::string_view name, uint64_t offset, uint8_t *out, uint64_t len) {
    BlobDirectory::BlobAttr attr;
    co_await statExisting(name, attr);
    co_return co_await readT(name, attr, offset, out, len);
  }

  /* Out-of-band chunk writes, simulating a committed generation the directory did not
     see itself write — a concurrent writer, or the session's own earlier attempt whose
     response was lost. They replicate the put path's raw form (same codec, flags and
     routing as putIndexRecord / the chunk 0 put). */

  CoTask<void> indexChainIdOf(std::string_view name, flat::ChainId &out) {
    auto ref = BlobDirectory::indexChain(layout_, name);
    CO_ASSERT_OK(ref);
    auto routing = storageClient_->getMgmtdClient().getRoutingInfo();
    CO_ASSERT_TRUE(routing && routing->raw());
    auto chainId = routing->raw()->getChainId(*ref);
    CO_ASSERT_TRUE(chainId.has_value());
    out = *chainId;
  }

  CoTask<void> plantIndex(std::string_view name,
                          uint64_t blobLength,
                          const storage::ETag &desiredTag,
                          const storage::ETag &expectedTag = {}) {
    co_await plantRecord(name, detail::makeIndex(blobLength), desiredTag, expectedTag);
  }

  CoTask<void> plantRecord(std::string_view name,
                           const detail::BlobIndex &index,
                           const storage::ETag &desiredTag,
                           const storage::ETag &expectedTag = {}) {
    auto indexId = BlobDirectory::indexChunkId(kDir, name);
    CO_ASSERT_OK(indexId);
    flat::ChainId chainId;
    co_await indexChainIdOf(name, chainId);
    auto record = detail::encodeIndex(index);
    std::memcpy(io(), record.data(), record.size());
    auto flags = storage::UpdateFlags::PutChunk | storage::UpdateFlags::InlineChunk;
    if (GetParam() == StorageImpl::Blob) {
      flags = flags | storage::UpdateFlags::FromBlobClient;
    }
    flags = flags | (expectedTag.empty() ? storage::UpdateFlags::FailIfExists : storage::UpdateFlags::TagMatchOrCreate);
    // Index chunks are raw CR even when data goes through StorageClientBlobImpl.
    auto writeIO = indexStorage_->createWriteIO(chainId,
                                                *indexId,
                                                0 /*offset*/,
                                                uint32_t(record.size()),
                                                BlobDirectory::kIndexChunkSize,
                                                io(),
                                                ioBuf_.get(),
                                                flags,
                                                expectedTag,
                                                desiredTag);
    CO_ASSERT_OK(co_await indexStorage_->write(writeIO, user_));
    CO_ASSERT_OK(writeIO.result.lengthInfo);
  }

  CoTask<void> plantVersionedIndex(std::string_view name,
                                   const BlobDirectory::BlobAttr &previous,
                                   uint64_t length,
                                   uint64_t seq) {
    auto index = detail::makeIndex(length, previous.dataLayout);
    index.formatVersion = BlobDirectory::kBlobFormatVersionedETag;
    const auto expected = previous.versionedETag() ? versionedTag(previous.putUuid, previous.seq)
                                                   : detail::generationTag(previous.putUuid);
    co_await plantRecord(name, index, versionedTag(previous.putUuid, seq), expected);
  }

  // whole-chunk write of a generation's data chunk 0 (shares the index chain)
  CoTask<void> plantChunk0(std::string_view name, const Uuid &putUuid, const std::vector<uint8_t> &payload) {
    auto dataId = BlobDirectory::dataChunkId(kDir, putUuid, 0);
    CO_ASSERT_OK(dataId);
    flat::ChainId chainId;
    co_await indexChainIdOf(name, chainId);
    std::memcpy(io(), payload.data(), payload.size());
    auto writeIO = storageClient_->createWriteIO(chainId,
                                                 *dataId,
                                                 0 /*offset*/,
                                                 uint32_t(payload.size()),
                                                 kChunkSize,
                                                 io(),
                                                 ioBuf_.get(),
                                                 storage::UpdateFlags::PutChunk,
                                                 {} /*expectedTag*/,
                                                 {} /*desiredTag*/);
    CO_ASSERT_OK(co_await storageClient_->write(writeIO, user_));
    CO_ASSERT_OK(writeIO.result.lengthInfo);
  }

  const flat::UserInfo user_{};
  // stripes over chain indexes 1..4 of the fabric's chain table (kTableId at version 1)
  meta::Layout layout_ = meta::Layout::newChainList(kTableId(), flat::ChainTableVersion(1), kChunkSize, {1, 2, 3, 4});

  std::shared_ptr<net::RDMABufPool> bufPool_;
  storage::client::StorageClient *indexStorage_ = nullptr;  // owned by storageClient_
  std::unique_ptr<BlobDirectory> dir_;
  net::RDMABuf ioRdma_;
  std::unique_ptr<storage::client::IOBuffer> ioBuf_;
};

INSTANTIATE_TEST_SUITE_P(StorageBackends,
                         TestBlobDirectoryIO,
                         ::testing::Values(StorageImpl::RPC, StorageImpl::Blob),
                         [](const ::testing::TestParamInfo<StorageImpl> &info) {
                           return info.param == StorageImpl::RPC ? "RPC" : "Blob";
                         });

TEST_P(TestBlobDirectoryIO, RejectUnmarkedRawIndexUpdate) {
  if (GetParam() != StorageImpl::Blob) {
    GTEST_SKIP() << "Admission checks apply to the blob backend";
  }
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto indexId = BlobDirectory::indexChunkId(kDir, "admission");
    CO_ASSERT_OK(indexId);
    flat::ChainId chainId;
    co_await indexChainIdOf("admission", chainId);
    auto record = detail::encodeIndex(detail::makeIndex(0));
    std::memcpy(io(), record.data(), record.size());
    auto write = indexStorage_->createWriteIO(chainId,
                                              *indexId,
                                              0,
                                              uint32_t(record.size()),
                                              BlobDirectory::kIndexChunkSize,
                                              io(),
                                              ioBuf_.get(),
                                              storage::UpdateFlags::PutChunk | storage::UpdateFlags::InlineChunk,
                                              {},
                                              {});
    co_await indexStorage_->write(write, user_);
    CO_ASSERT_ERROR(write.result.lengthInfo, StorageClientCode::kInvalidArg);

    // The same index, committed through BlobDirectory with a fused data chunk, is accepted.
    co_await putAndVerify("admission", pattern(37));
    CO_ASSERT_OK(co_await dir_->removeBlob(user_, kDir, layout_, "admission"));
    auto swept = co_await dir_->removeDirChunks(user_, kDir, layout_);
    CO_ASSERT_OK(swept);
    CO_ASSERT_EQ(*swept, 0);
  }());
}

TEST_P(TestBlobDirectoryIO, PutGetSingleChunk) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    size_t i = 0;
    // up to and including exactly one full chunk (index + data 0)
    for (size_t size : {size_t(1), size_t(100), size_t(kChunkSize - 1), size_t(kChunkSize)}) {
      co_await putAndVerify(fmt::format("small-{}", i++), pattern(size));
    }

    // ranged read at a non-zero offset
    auto payload = pattern(1000);
    co_await putAndVerify("ranged", payload);
    BlobDirectory::BlobAttr attr;
    co_await statExisting("ranged", attr);
    std::vector<uint8_t> buf(200, 0);
    auto n = co_await readT("ranged", attr, 100, buf.data(), 200);
    CO_ASSERT_OK(n);
    CO_ASSERT_EQ(*n, 200);
    CO_ASSERT_TRUE(std::equal(payload.begin() + 100, payload.begin() + 300, buf.begin()));
    // reads at / beyond the end
    n = co_await readT("ranged", attr, 990, buf.data(), 200);
    CO_ASSERT_OK(n);
    CO_ASSERT_EQ(*n, 10);
    n = co_await readT("ranged", attr, 1000, buf.data(), 200);
    CO_ASSERT_OK(n);
    CO_ASSERT_EQ(*n, 0);

    // missing blob
    auto missing = co_await dir_->statBlob(user_, kDir, layout_, "missing");
    CO_ASSERT_OK(missing);
    CO_ASSERT_FALSE(missing->has_value());
  }());
}

TEST_P(TestBlobDirectoryIO, PutGetMultiChunk) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    size_t i = 0;
    for (size_t size : {size_t(kChunkSize + 1),        // 2 chunks, second holds 1 byte
                        size_t(2 * kChunkSize),        // exact chunk boundary
                        size_t(2 * kChunkSize + 17)})  // 3 chunks, last partial
    {
      co_await putAndVerify(fmt::format("big-{}", i++), pattern(size, uint8_t(size)));
    }

    // ranged reads crossing chunk boundaries
    auto payload = pattern(2 * kChunkSize + 17, 3);
    co_await putAndVerify("cross", payload);
    BlobDirectory::BlobAttr attr;
    co_await statExisting("cross", attr);
    for (auto [offset, len] : std::vector<std::pair<uint64_t, uint64_t>>{
             {kChunkSize - 10, 20},      // chunk 0 → chunk 1
             {2 * kChunkSize - 10, 20},  // chunk 1 → chunk 2
             {0, payload.size()},        // everything
             {kChunkSize, kChunkSize},   // exactly chunk 1
             {payload.size() - 5, 100},  // blob end, short read
         }) {
      std::vector<uint8_t> buf(len, 0);
      auto n = co_await readT("cross", attr, offset, buf.data(), len);
      CO_ASSERT_OK(n);
      auto expected = std::min<uint64_t>(len, payload.size() - offset);
      CO_ASSERT_EQ(*n, expected);
      CO_ASSERT_TRUE(std::equal(payload.begin() + offset, payload.begin() + offset + expected, buf.begin()));
    }
  }());
}

TEST_P(TestBlobDirectoryIO, CreateConflictAndReplace) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto gen1 = pattern(100, 1);
    CO_ASSERT_OK(co_await putT("blob", BlobDirectory::PutMode::kFailIfExists, gen1));

    // create again → normalized "already exists" (a different generation lost the race)
    auto conflict = co_await putT("blob", BlobDirectory::PutMode::kFailIfExists, gen1);
    CO_ASSERT_TRUE(conflict.hasError());
    CO_ASSERT_TRUE(BlobDirectory::isAlreadyExists(conflict.error().code()));

    // replace single-chunk → multi-chunk
    auto gen2 = pattern(kChunkSize + 5, 2);
    CO_ASSERT_OK(co_await putT("blob", BlobDirectory::PutMode::kReplace, gen2));
    std::vector<uint8_t> buf(gen2.size(), 0);
    auto n = co_await readExisting("blob", 0, buf.data(), buf.size());
    CO_ASSERT_OK(n);
    CO_ASSERT_EQ(*n, gen2.size());
    CO_ASSERT_TRUE(std::equal(gen2.begin(), gen2.end(), buf.begin()));

    // replace multi-chunk → single-chunk: the replaced generation's data must be cleaned up
    auto gen3 = pattern(50, 3);
    CO_ASSERT_OK(co_await putT("blob", BlobDirectory::PutMode::kReplace, gen3));
    n = co_await readExisting("blob", 0, buf.data(), buf.size());  // a fresh stat sees the new generation
    CO_ASSERT_OK(n);
    CO_ASSERT_EQ(*n, gen3.size());
    CO_ASSERT_TRUE(std::equal(gen3.begin(), gen3.end(), buf.begin()));

    // after removing the one remaining blob the directory must be fully empty —
    // i.e. gen1/gen2's chunks did not leak (the CAS replace cleaned each displaced
    // generation right away)
    auto removed = co_await dir_->removeBlob(user_, kDir, layout_, "blob");
    CO_ASSERT_OK(removed);
    CO_ASSERT_TRUE(*removed);
    auto swept = co_await dir_->removeDirChunks(user_, kDir, layout_);
    CO_ASSERT_OK(swept);
    CO_ASSERT_EQ(*swept, 0);

    // replace may also create
    CO_ASSERT_OK(co_await putT("fresh", BlobDirectory::PutMode::kReplace, gen1));
  }());
}

TEST_P(TestBlobDirectoryIO, StaleGenerationRead) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    std::vector<uint8_t> buf(kChunkSize, 0);

    // a replaced blob: the replace reclaimed the old generation's data chunks, so reads
    // through the stale pin report StaleVersion — and never mix generations
    co_await putAndVerify("b", pattern(kChunkSize + 9, 1));
    BlobDirectory::BlobAttr stale;
    co_await statExisting("b", stale);
    auto gen2 = pattern(kChunkSize + 9, 2);
    CO_ASSERT_OK(co_await putT("b", BlobDirectory::PutMode::kReplace, gen2));
    auto r = co_await readT("b", stale, 0, buf.data(), 10);
    CO_ASSERT_TRUE(r.hasError());
    CO_ASSERT_EQ(r.error().code(), StorageClientCode::kStaleVersion);
    // a fresh stat pins the complete new generation
    BlobDirectory::BlobAttr fresh;
    co_await statExisting("b", fresh);
    CO_ASSERT_NE(fresh.putUuid, stale.putUuid);
    std::vector<uint8_t> full(gen2.size(), 0);
    auto n = co_await readT("b", fresh, 0, full.data(), full.size());
    CO_ASSERT_OK(n);
    CO_ASSERT_EQ(*n, gen2.size());
    CO_ASSERT_TRUE(std::equal(gen2.begin(), gen2.end(), full.begin()));

    // deleted blob: reads through the stale pin report StaleVersion, and the name is gone
    co_await putAndVerify("d", pattern(kChunkSize + 5, 1));
    co_await statExisting("d", stale);
    auto removed = co_await dir_->removeBlob(user_, kDir, layout_, "d");
    CO_ASSERT_OK(removed);
    CO_ASSERT_TRUE(*removed);
    r = co_await readT("d", stale, 0, buf.data(), 10);
    CO_ASSERT_TRUE(r.hasError());
    CO_ASSERT_EQ(r.error().code(), StorageClientCode::kStaleVersion);
    auto gone = co_await dir_->statBlob(user_, kDir, layout_, "d");
    CO_ASSERT_OK(gone);
    CO_ASSERT_FALSE(gone->has_value());
  }());
}

TEST_P(TestBlobDirectoryIO, LazyReadRevalidatesBeforeEof) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    // Empty -> nonempty, offset at the old EOF, growth, shrinkage and new EOF.
    for (const auto &[oldSize, newSize, offset] :
         std::vector<std::tuple<size_t, size_t, size_t>>{{0, 100, 0},
                                                         {100, 200, 100},
                                                         {100, 200, 0},
                                                         {200, 100, 0},
                                                         {200, 100, 100},
                                                         {100, 0, 0},
                                                         {kChunkSize + 10, 2 * kChunkSize + 20, kChunkSize + 10}}) {
      CO_ASSERT_OK(co_await putT("lazy", BlobDirectory::PutMode::kReplace, pattern(oldSize, 1)));
      BlobDirectory::BlobAttr hint;
      co_await statExisting("lazy", hint);
      BlobDirectory::ReadSession reader(hint, true);
      // A zero-byte read must not pin the old generation, even at old EOF.
      auto noop = co_await reader.read(*dir_, user_, kDir, layout_, "lazy", offset, io(), 0, ioBuf_.get());
      CO_ASSERT_OK(noop);
      CO_ASSERT_EQ(*noop, 0);
      auto replacement = pattern(newSize, 2);
      CO_ASSERT_OK(co_await putT("lazy", BlobDirectory::PutMode::kReplace, replacement));
      auto read = co_await reader.read(*dir_, user_, kDir, layout_, "lazy", offset, io(), 3 * kChunkSize, ioBuf_.get());
      CO_ASSERT_OK(read);
      const size_t expected = offset >= newSize ? 0 : newSize - offset;
      CO_ASSERT_EQ(*read, expected);
      CO_ASSERT_TRUE(std::equal(io(), io() + *read, replacement.begin() + std::min(offset, newSize)));
      // Confirmed EOF is also a pin; later growth must not switch this handle.
      CO_ASSERT_OK(co_await putT("lazy", BlobDirectory::PutMode::kReplace, pattern(newSize + 10, 3)));
      auto eof = co_await reader.read(*dir_, user_, kDir, layout_, "lazy", newSize, io(), 1, ioBuf_.get());
      CO_ASSERT_OK(eof);
      CO_ASSERT_EQ(*eof, 0);
    }
  }());
}

TEST_P(TestBlobDirectoryIO, SameUuidNewSequenceExtendsOnlyRevalidatedReaders) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    constexpr size_t oldLength = 63;
    const auto payload = pattern(oldLength + 37);
    CO_ASSERT_OK(co_await putT("growing", BlobDirectory::PutMode::kFailIfExists, pattern(oldLength)));
    BlobDirectory::BlobAttr old;
    co_await statExisting("growing", old);
    CO_ASSERT_EQ(old.seq, 0u);

    auto versions = std::make_shared<ReadVersions>();
    auto hint = [&] { return BlobDirectory::ReadHint{old}; };
    BlobDirectory::ReadSession pinned(hint, versions, true), reopened(hint, versions, true);
    auto expectRead = [&](BlobDirectory::ReadSession &reader, size_t offset, size_t expected) -> CoTask<void> {
      std::fill_n(io(), payload.size(), 0);
      auto n = co_await reader.read(*dir_, user_, kDir, layout_, "growing", offset, io(), payload.size(), ioBuf_.get());
      CO_ASSERT_OK(n);
      CO_ASSERT_EQ(*n, expected);
      CO_ASSERT_TRUE(std::equal(io(), io() + *n, payload.begin() + offset));
    };
    co_await expectRead(pinned, 0, oldLength);

    // Extend the same physical chunk, preserving every previously published byte, then publish the index.
    co_await plantChunk0("growing", old.putUuid, payload);
    co_await plantVersionedIndex("growing", old, payload.size(), 1);
    BlobDirectory::BlobAttr current;
    co_await statExisting("growing", current);
    CO_ASSERT_EQ(current.version(), (BlobVersion{old.putUuid, 1}));
    const auto oldVersion = versions->get(old.version());
    auto mismatch =
        co_await dir_->readBlob(user_, kDir, layout_, "growing", current, 0, io(), 1, ioBuf_.get(), {}, oldVersion);
    CO_ASSERT_ERROR(mismatch, StorageClientCode::kFoundBug);

    co_await expectRead(pinned, oldLength - 2, 2);
    co_await expectRead(pinned, oldLength, 0);
    co_await expectRead(reopened, oldLength - 2, payload.size() - oldLength + 2);

    ReadVersions::invalidate(oldVersion);
    CO_ASSERT_ERROR(co_await pinned.read(*dir_, user_, kDir, layout_, "growing", 0, io(), 1, ioBuf_.get()),
                    StorageClientCode::kStaleVersion);
    co_await expectRead(reopened, oldLength, payload.size() - oldLength);
  }());
}

TEST_P(TestBlobDirectoryIO, LazyReadPinsGenerationAndReadsFullRange) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto payload = pattern(2 * kChunkSize + 11, 7);
    CO_ASSERT_OK(co_await putT("lazy", BlobDirectory::PutMode::kReplace, payload));
    BlobDirectory::BlobAttr hint;
    co_await statExisting("lazy", hint);
    BlobDirectory::ReadSession reader(hint, true);
    auto first = co_await reader.read(*dir_, user_, kDir, layout_, "lazy", 0, io(), payload.size(), ioBuf_.get());
    CO_ASSERT_OK(first);
    CO_ASSERT_EQ(*first, payload.size());
    CO_ASSERT_TRUE(std::equal(io(), io() + *first, payload.begin()));
    auto rest =
        co_await reader.read(*dir_, user_, kDir, layout_, "lazy", kChunkSize - 3, io(), payload.size(), ioBuf_.get());
    CO_ASSERT_OK(rest);
    CO_ASSERT_EQ(*rest, payload.size() - kChunkSize + 3);
    CO_ASSERT_TRUE(std::equal(io(), io() + *rest, payload.begin() + kChunkSize - 3));
    BlobDirectory::ReadSession unaligned(hint, true);
    auto range = co_await unaligned
                     .read(*dir_, user_, kDir, layout_, "lazy", kChunkSize - 3, io(), payload.size(), ioBuf_.get());
    CO_ASSERT_OK(range);
    CO_ASSERT_EQ(*range, payload.size() - kChunkSize + 3);
    CO_ASSERT_TRUE(std::equal(io(), io() + *range, payload.begin() + kChunkSize - 3));
    CO_ASSERT_OK(co_await putT("lazy", BlobDirectory::PutMode::kReplace, pattern(payload.size(), 9)));
    auto stale = co_await reader.read(*dir_, user_, kDir, layout_, "lazy", 0, io(), 1, ioBuf_.get());
    CO_ASSERT_TRUE(stale.hasError());
    CO_ASSERT_EQ(stale.error().code(), StorageClientCode::kStaleVersion);
    // A new handle with the same stale hint reads the replacement.
    BlobDirectory::ReadSession reopened(hint, true);
    auto fresh = co_await reopened.read(*dir_, user_, kDir, layout_, "lazy", 0, io(), 1, ioBuf_.get());
    CO_ASSERT_OK(fresh);
    CO_ASSERT_EQ(*fresh, 1);
    CO_ASSERT_EQ(io()[0], pattern(1, 9)[0]);
    CO_ASSERT_OK(co_await dir_->removeBlob(user_, kDir, layout_, "lazy"));
    BlobDirectory::ReadSession deleted(hint, true);
    auto missing = co_await deleted.read(*dir_, user_, kDir, layout_, "lazy", hint.length, io(), 1, ioBuf_.get());
    CO_ASSERT_TRUE(missing.hasError());
    CO_ASSERT_EQ(missing.error().code(), StorageClientCode::kStaleVersion);
  }());
}

TEST_P(TestBlobDirectoryIO, ReadValidationPolicyIsFixedAtConstruction) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    for (size_t oldSize : {size_t(0), size_t(100)}) {
      CO_ASSERT_OK(co_await putT("policy", BlobDirectory::PutMode::kReplace, pattern(oldSize, 1)));
      BlobDirectory::BlobAttr hint;
      co_await statExisting("policy", hint);
      bool revalidate = false;
      BlobDirectory::ReadSession cached(hint, revalidate);
      revalidate = true;
      BlobDirectory::ReadSession checked(hint, revalidate);
      revalidate = false;  // existing sessions retain their own selection
      auto payload = pattern(kChunkSize + 9, 2);
      CO_ASSERT_OK(co_await putT("policy", BlobDirectory::PutMode::kReplace, payload));
      auto old = co_await cached.read(*dir_, user_, kDir, layout_, "policy", 0, io(), payload.size(), ioBuf_.get());
      if (oldSize == 0) {
        CO_ASSERT_OK(old);
        CO_ASSERT_EQ(*old, 0);  // disabled validation deliberately trusts the old length
      } else {
        CO_ASSERT_OK(old);
        CO_ASSERT_EQ(*old, payload.size());
        CO_ASSERT_TRUE(std::equal(io(), io() + *old, payload.begin()));
      }
      auto current =
          co_await checked.read(*dir_, user_, kDir, layout_, "policy", 0, io(), payload.size(), ioBuf_.get());
      CO_ASSERT_OK(current);
      CO_ASSERT_EQ(*current, payload.size());
      CO_ASSERT_TRUE(std::equal(io(), io() + *current, payload.begin()));
    }
  }());
}

TEST_P(TestBlobDirectoryIO, LazyReadConcurrentInitialization) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    CO_ASSERT_OK(co_await putT("lazy", BlobDirectory::PutMode::kReplace, pattern(kChunkSize, 1)));
    BlobDirectory::BlobAttr hint;
    co_await statExisting("lazy", hint);
    BlobDirectory::ReadSession reader(hint, true);
    auto payload = pattern(kChunkSize, 2);
    CO_ASSERT_OK(co_await putT("lazy", BlobDirectory::PutMode::kReplace, payload));
    auto reads = co_await folly::coro::collectAll(
        reader.read(*dir_, user_, kDir, layout_, "lazy", 0, io(), 32, ioBuf_.get()),
        reader.read(*dir_, user_, kDir, layout_, "lazy", 32, io() + 32, 32, ioBuf_.get()));
    CO_ASSERT_OK(std::get<0>(reads));
    CO_ASSERT_OK(std::get<1>(reads));
    CO_ASSERT_EQ(*std::get<0>(reads), 32);
    CO_ASSERT_EQ(*std::get<1>(reads), 32);
    CO_ASSERT_TRUE(std::equal(io(), io() + 64, payload.begin()));
  }());
}

TEST_P(TestBlobDirectoryIO, FirstReadPublishesOriginalInodeBeforeConcurrentReadersReturn) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    CO_ASSERT_OK(co_await putT("attrs", BlobDirectory::PutMode::kReplace, pattern(0, 1)));
    BlobDirectory::BlobAttr hint;
    co_await statExisting("attrs", hint);
    hf3fs::fuse::BlobDirTable table;
    auto inode = table.bindObserved(kDir, layout_, "attrs", hint, {}, table.observation()).first;
    BlobDirectory::ReadSession reader(hint, true);
    auto payload = pattern(200, 2);
    CO_ASSERT_OK(co_await putT("attrs", BlobDirectory::PutMode::kReplace, payload));
    folly::coro::Baton publishing, allowReply;
    bool notified = false;
    unsigned publications = 0;
    std::atomic<unsigned> returned{0};
    auto stat = [&]() -> CoTryTask<std::optional<BlobDirectory::BlobAttr>> {
      const auto before = table.observation();
      auto attr = co_await dir_->statBlob(user_, kDir, layout_, "attrs");
      CO_RETURN_ON_ERROR(attr);
      if (!*attr) co_return makeError(MetaCode::kNotFound, "missing first-read test blob");
      table.observe(kDir, "attrs", **attr, before);
      ++publications;
      auto state = table.get(inode->vino);
      EXPECT_NE(state, nullptr);
      if (state) EXPECT_EQ(table.attrs(*state).attr->length, payload.size());
      publishing.post();
      co_await allowReply;
      notified = true;
      co_return attr;
    };
    auto read = [&](uint64_t off) -> CoTask<void> {
      auto result =
          co_await reader.read(*dir_, user_, kDir, layout_, "attrs", off, io() + off, 100, ioBuf_.get(), stat);
      ++returned;
      if (result.hasError()) {
        publishing.post();
        allowReply.post();  // fail cleanly rather than leaving the test controller blocked
      }
      CO_ASSERT_OK(result);
      CO_ASSERT_EQ(*result, 100);
      CO_ASSERT_TRUE(notified);
      CO_ASSERT_EQ(table.attrs(*inode).attr->length, payload.size());
    };
    auto notification = [&]() -> CoTask<void> {
      co_await publishing;
      CO_ASSERT_EQ(returned.load(), 0);
      allowReply.post();
    };
    co_await folly::coro::collectAll(read(0), read(100), notification());
    CO_ASSERT_EQ(publications, 1);
    CO_ASSERT_TRUE(std::equal(io(), io() + payload.size(), payload.begin()));
    table.release(inode->vino, 1);
  }());
}

TEST_P(TestBlobDirectoryIO, FirstReadCallbackDoesNotRunForRetryOrPinnedReads) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    CO_ASSERT_OK(co_await putT("attrs", BlobDirectory::PutMode::kReplace, pattern(100, 1)));
    BlobDirectory::BlobAttr hint;
    co_await statExisting("attrs", hint);
    BlobDirectory::ReadSession reader(hint, false);
    CO_ASSERT_OK(co_await putT("attrs", BlobDirectory::PutMode::kReplace, pattern(200, 2)));
    unsigned queries = 0;
    auto stat = [&]() -> CoTryTask<std::optional<BlobDirectory::BlobAttr>> {
      ++queries;
      auto attr = co_await dir_->statBlob(user_, kDir, layout_, "attrs");
      CO_RETURN_ON_ERROR(attr);
      // Reclaim the selected generation before its one data retry.
      CO_RETURN_ON_ERROR(co_await putT("attrs", BlobDirectory::PutMode::kReplace, pattern(300, 3)));
      co_return attr;
    };
    auto failed = co_await reader.read(*dir_, user_, kDir, layout_, "attrs", 0, io(), 100, ioBuf_.get(), stat);
    CO_ASSERT_TRUE(failed.hasError());
    CO_ASSERT_EQ(failed.error().code(), StorageClientCode::kStaleVersion);
    CO_ASSERT_EQ(queries, 1);  // the retry's diagnosis does not publish attributes
    auto stale = co_await reader.read(*dir_, user_, kDir, layout_, "attrs", 0, io(), 100, ioBuf_.get(), stat);
    CO_ASSERT_TRUE(stale.hasError());
    CO_ASSERT_EQ(stale.error().code(), StorageClientCode::kStaleVersion);
    CO_ASSERT_EQ(queries, 1);  // pinned reads also diagnose without the callback
  }());
}

TEST_P(TestBlobDirectoryIO, FailedFirstReadQueryKeepsInitializationRetryable) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    for (bool revalidate : {false, true}) {
      for (auto error : {StorageClientCode::kTimeout, StorageClientCode::kStaleVersion}) {
        CO_ASSERT_OK(co_await putT("query-error", BlobDirectory::PutMode::kReplace, pattern(100, 1)));
        BlobDirectory::BlobAttr hint;
        co_await statExisting("query-error", hint);
        BlobDirectory::ReadSession reader(hint, revalidate);
        auto payload = pattern(200, 2);
        CO_ASSERT_OK(co_await putT("query-error", BlobDirectory::PutMode::kReplace, payload));
        bool failQuery = true;
        auto stat = [&]() -> CoTryTask<std::optional<BlobDirectory::BlobAttr>> {
          if (failQuery) co_return makeError(error);
          co_return co_await dir_->statBlob(user_, kDir, layout_, "query-error");
        };
        auto failed =
            co_await reader.read(*dir_, user_, kDir, layout_, "query-error", 0, io(), 200, ioBuf_.get(), stat);
        CO_ASSERT_TRUE(failed.hasError());
        CO_ASSERT_EQ(failed.error().code(), error);
        failQuery = false;
        auto recovered =
            co_await reader.read(*dir_, user_, kDir, layout_, "query-error", 0, io(), 200, ioBuf_.get(), stat);
        CO_ASSERT_OK(recovered);
        CO_ASSERT_EQ(*recovered, payload.size());
        CO_ASSERT_TRUE(std::equal(io(), io() + *recovered, payload.begin()));
      }
    }
  }());
}

TEST_P(TestBlobDirectoryIO, RemoveBlob) {
  dir_->setBatchSizes(1, 1024);
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto payload = pattern(2 * kChunkSize + 1);  // index + 3 data chunks
    co_await putAndVerify("blob", payload);

    auto removed = co_await dir_->removeBlob(user_, kDir, layout_, "blob");
    CO_ASSERT_OK(removed);
    CO_ASSERT_TRUE(*removed);
    auto attr = co_await dir_->statBlob(user_, kDir, layout_, "blob");
    CO_ASSERT_OK(attr);
    CO_ASSERT_FALSE(attr->has_value());

    removed = co_await dir_->removeBlob(user_, kDir, layout_, "blob");
    CO_ASSERT_OK(removed);
    CO_ASSERT_FALSE(*removed);

    // the data chunks went with the index — nothing left for the GC sweep
    auto swept = co_await dir_->removeDirChunks(user_, kDir, layout_);
    CO_ASSERT_OK(swept);
    CO_ASSERT_EQ(*swept, 0);
  }());
}

TEST_P(TestBlobDirectoryIO, CommitMarkerLifecycle) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    for (size_t size : {size_t(0), size_t(37), size_t(kChunkSize), size_t(kChunkSize + 37)}) {
      std::memset(ioRdma_.ptr(), 'm', size);
      CO_ASSERT_OK(co_await hf3fs::tests::putBlob(*dir_,
                                                  user_,
                                                  kDir,
                                                  layout_,
                                                  "marked",
                                                  BlobDirectory::PutMode::kFailIfExists,
                                                  ioRdma_.ptr(),
                                                  size,
                                                  ioBuf_.get(),
                                                  true));
      BlobDirectory::BlobAttr attr;
      co_await statExisting("marked", attr);
      std::vector<uint8_t> actual(size);
      auto read = co_await readT("marked", attr, 0, actual.data(), size);
      CO_ASSERT_OK(read);
      CO_ASSERT_EQ(actual, std::vector<uint8_t>(size, 'm'));
      auto listed = co_await dir_->listBlobs(user_, kDir, layout_);
      CO_ASSERT_OK(listed);
      CO_ASSERT_EQ(listed->size(), 1);  // receipt is outside readdir's index range
      auto rejected = co_await hf3fs::tests::putBlob(*dir_,
                                                     user_,
                                                     kDir,
                                                     layout_,
                                                     "marked",
                                                     BlobDirectory::PutMode::kFailIfExists,
                                                     nullptr,
                                                     0,
                                                     nullptr,
                                                     true);
      CO_ASSERT_TRUE(rejected.hasError());
      CO_ASSERT_TRUE(BlobDirectory::isAlreadyExists(rejected.error().code()));
      CO_ASSERT_OK(co_await dir_->removeBlob(user_, kDir, layout_, "marked"));
      auto any = co_await dir_->containsAnyBlob(user_, kDir, layout_);
      CO_ASSERT_OK(any);
      CO_ASSERT_FALSE(*any);  // receipts must not prevent nonrecursive rmdir
      listed = co_await dir_->listBlobs(user_, kDir, layout_);
      CO_ASSERT_OK(listed);
      CO_ASSERT_TRUE(listed->empty());
      auto generation = co_await hf3fs::tests::sweepGeneration(*storageClient_, user_, kDir, layout_, attr.putUuid);
      CO_ASSERT_OK(generation);
      CO_ASSERT_EQ(*generation, 0);
      auto swept = co_await dir_->removeDirChunks(user_, kDir, layout_);
      CO_ASSERT_OK(swept);
      CO_ASSERT_EQ(*swept, 0);  // successful receipt was cleaned; rejected batch created none
      swept = co_await dir_->removeDirChunks(user_, kDir, layout_);
      CO_ASSERT_OK(swept);
      CO_ASSERT_EQ(*swept, 0);
    }
  }());
}

TEST_P(TestBlobDirectoryIO, EmptyBlob) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    // an empty blob is just its index chunk — no data chunk at all: a create with no
    // writes (touch) commits it, and it exists as a name like any other blob
    CO_ASSERT_OK(co_await hf3fs::tests::putBlob(*dir_,
                                                user_,
                                                kDir,
                                                layout_,
                                                "empty",
                                                BlobDirectory::PutMode::kFailIfExists,
                                                nullptr,
                                                0,
                                                nullptr));

    BlobDirectory::BlobAttr attr;
    co_await statExisting("empty", attr);
    CO_ASSERT_EQ(attr.length, 0);
    CO_ASSERT_NE(attr.putUuid, Uuid::zero());

    // pinned reads of the empty generation return 0 bytes
    uint8_t buf[16];
    auto n = co_await readT("empty", attr, 0, buf, sizeof(buf));
    CO_ASSERT_OK(n);
    CO_ASSERT_EQ(*n, 0);

    // the name is taken: a second exclusive create conflicts
    auto conflict = co_await hf3fs::tests::putBlob(*dir_,
                                                   user_,
                                                   kDir,
                                                   layout_,
                                                   "empty",
                                                   BlobDirectory::PutMode::kFailIfExists,
                                                   nullptr,
                                                   0,
                                                   nullptr);
    CO_ASSERT_TRUE(conflict.hasError());
    CO_ASSERT_TRUE(BlobDirectory::isAlreadyExists(conflict.error().code()));

    // listBlobs reports it with its exact (zero) length
    auto listed = co_await dir_->listBlobs(user_, kDir, layout_);
    CO_ASSERT_OK(listed);
    CO_ASSERT_EQ(listed->size(), 1);
    CO_ASSERT_EQ((*listed)[0].name, "empty");
    CO_ASSERT_EQ((*listed)[0].length, 0);

    // replacing a non-empty blob with an empty one (open('wb') then close) works too
    auto payload = pattern(100);
    CO_ASSERT_OK(co_await putT("truncated", BlobDirectory::PutMode::kFailIfExists, payload));
    CO_ASSERT_OK(co_await hf3fs::tests::putBlob(*dir_,
                                                user_,
                                                kDir,
                                                layout_,
                                                "truncated",
                                                BlobDirectory::PutMode::kReplace,
                                                nullptr,
                                                0,
                                                nullptr));
    co_await statExisting("truncated", attr);
    CO_ASSERT_EQ(attr.length, 0);

    auto removed = co_await dir_->removeBlob(user_, kDir, layout_, "empty");
    CO_ASSERT_OK(removed);
    CO_ASSERT_TRUE(*removed);
    removed = co_await dir_->removeBlob(user_, kDir, layout_, "truncated");
    CO_ASSERT_OK(removed);
    CO_ASSERT_TRUE(*removed);
    auto swept = co_await dir_->removeDirChunks(user_, kDir, layout_);
    CO_ASSERT_OK(swept);
    CO_ASSERT_EQ(*swept, 0);
  }());
}

TEST_P(TestBlobDirectoryIO, ContainsAnyBlob) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto occupied = co_await dir_->containsAnyBlob(user_, kDir, layout_);
    CO_ASSERT_OK(occupied);
    CO_ASSERT_FALSE(*occupied);

    // even an empty blob makes the directory non-empty for rmdir
    CO_ASSERT_OK(co_await hf3fs::tests::putBlob(*dir_,
                                                user_,
                                                kDir,
                                                layout_,
                                                "e",
                                                BlobDirectory::PutMode::kFailIfExists,
                                                nullptr,
                                                0,
                                                nullptr));
    occupied = co_await dir_->containsAnyBlob(user_, kDir, layout_);
    CO_ASSERT_OK(occupied);
    CO_ASSERT_TRUE(*occupied);

    auto removed = co_await dir_->removeBlob(user_, kDir, layout_, "e");
    CO_ASSERT_OK(removed);
    CO_ASSERT_TRUE(*removed);
    occupied = co_await dir_->containsAnyBlob(user_, kDir, layout_);
    CO_ASSERT_OK(occupied);
    CO_ASSERT_FALSE(*occupied);

    // an abandoned generation (data chunks without an index) must not count as content
    auto session = co_await dir_->beginPut(user_, kDir, layout_, "g", BlobDirectory::PutMode::kFailIfExists);
    CO_ASSERT_OK(session);
    auto payload = pattern(kChunkSize + 100);  // chunk 1's tail goes direct: data hits storage before commit
    CO_ASSERT_OK(co_await writeT(*session, 0, payload.data(), payload.size()));
    occupied = co_await dir_->containsAnyBlob(user_, kDir, layout_);
    CO_ASSERT_OK(occupied);
    CO_ASSERT_FALSE(*occupied);
    CO_ASSERT_OK(co_await session->abort());
  }());
}

TEST_P(TestBlobDirectoryIO, ListBlobs) {
  // Force pagination on every chain with multiple entries using a non-default batch size.
  dir_->setBatchSizes(2, 1);
  folly::coro::blockingWait([&]() -> CoTask<void> {
    std::map<std::string, uint64_t> expected;
    for (int i = 0; i < 10; i++) {
      auto name = fmt::format("small-{:02}", i);
      co_await putAndVerify(name, pattern(10 + i));
      expected[name] = 10 + i;
    }
    auto bigName = std::string("big");
    auto bigSize = 2 * kChunkSize + 33;
    co_await putAndVerify(bigName, pattern(bigSize));
    expected[bigName] = bigSize;  // exact length must come from the index record

    auto listed = co_await dir_->listBlobs(user_, kDir, layout_);
    CO_ASSERT_OK(listed);
    std::map<std::string, uint64_t> actual;
    for (auto &entry : *listed) {
      CO_ASSERT_TRUE(actual.emplace(entry.name, entry.length).second);  // no duplicates
      CO_ASSERT_NE(entry.putUuid, Uuid::zero());                        // the uuid comes from the listed etag
    }
    CO_ASSERT_EQ(actual, expected);
  }());
}

TEST_P(TestBlobDirectoryIO, ListBlobsWithRepeatedChain) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    const auto layout = meta::Layout::newChainList(kTableId(), flat::ChainTableVersion(1), kChunkSize, {1, 1});
    CO_ASSERT_OK(layout.valid(false));
    const auto payload = pattern(37);
    std::memcpy(io(), payload.data(), payload.size());
    CO_ASSERT_OK(co_await hf3fs::tests::putBlob(*dir_,
                                                user_,
                                                kDir,
                                                layout,
                                                "blob",
                                                BlobDirectory::PutMode::kFailIfExists,
                                                io(),
                                                payload.size(),
                                                ioBuf_.get()));

    auto listed = co_await dir_->listBlobs(user_, kDir, layout);
    CO_ASSERT_OK(listed);
    CO_ASSERT_EQ(listed->size(), 1);
    CO_ASSERT_EQ(listed->front().name, "blob");
    CO_ASSERT_EQ(listed->front().length, payload.size());
  }());
}

TEST_P(TestBlobDirectoryIO, CommitReleasesHeadBufferWhileSessionLives) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    for (bool marker : {false, true}) {
      auto payload = pattern(kChunkSize, 7);
      auto session =
          co_await dir_
              ->beginPut(user_, kDir, layout_, "head-buffer", BlobDirectory::PutMode::kReplace, std::nullopt, marker);
      CO_ASSERT_OK(session);
      CO_ASSERT_OK(co_await writeT(*session, 0, payload.data(), payload.size()));
      CO_ASSERT_TRUE(PutSessionTestAccess::headBufferCapacity(*session) >= payload.size());
      CO_ASSERT_OK(co_await session->commit());
      CO_ASSERT_EQ(PutSessionTestAccess::headBufferCapacity(*session), 0);
      CO_ASSERT_EQ(session->size(), payload.size());
      std::vector<uint8_t> buf(payload.size());
      auto read = co_await readExisting("head-buffer", 0, buf.data(), buf.size());
      CO_ASSERT_OK(read);
      CO_ASSERT_EQ(*read, payload.size());
      CO_ASSERT_EQ(buf, payload);
      CO_ASSERT_OK(co_await session->abort());
      CO_ASSERT_EQ(PutSessionTestAccess::headBufferCapacity(*session), 0);
    }
  }());
}

TEST_P(TestBlobDirectoryIO, CommitWholeUsesCallerBuffer) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    // The only staging buffer is taken: commitWhole must commit chunk 0 straight from the
    // caller's buffer (a staging lease would wait for the pool until the timeout).
    auto pool = net::RDMABufPool::create(64 << 10, 1);
    BlobDirectory dir(storageClient_, pool);
    auto held = co_await pool->allocate();
    CO_ASSERT_TRUE(held.valid());
    for (size_t size : {size_t(0), size_t(1), size_t(kChunkSize), size_t(2 * kChunkSize + 5)}) {
      for (auto mode : {BlobDirectory::PutMode::kFailIfExists, BlobDirectory::PutMode::kReplace}) {
        auto payload = pattern(size, uint8_t(size + int(mode)));
        std::memcpy(io(), payload.data(), size);
        auto session = co_await dir.beginPut(user_, kDir, layout_, fmt::format("whole-{}", size), mode);
        CO_ASSERT_OK(session);
        auto committed =
            co_await folly::coro::timeout(session->commitWhole(io(), size, ioBuf_.get()), std::chrono::seconds(30));
        CO_ASSERT_OK(committed);
        CO_ASSERT_TRUE(std::holds_alternative<BlobDirectory::PutSession::Published>(*committed));
        CO_ASSERT_EQ(PutSessionTestAccess::headBufferCapacity(*session), 0);
        std::vector<uint8_t> buf(size);
        auto read = co_await readExisting(fmt::format("whole-{}", size), 0, buf.data(), buf.size());
        CO_ASSERT_OK(read);
        CO_ASSERT_EQ(*read, size);
        CO_ASSERT_EQ(buf, payload);
      }
    }
    // Only a fresh session takes a whole blob.
    auto session = co_await dir.beginPut(user_, kDir, layout_, "whole-used", BlobDirectory::PutMode::kReplace);
    CO_ASSERT_OK(session);
    CO_ASSERT_OK(co_await writeT(*session, kChunkSize, io(), 1));
    auto refused = co_await session->commitWhole(io(), 1, ioBuf_.get());
    CO_ASSERT_TRUE(refused.hasError());
    CO_ASSERT_EQ(refused.error().code(), StatusCode::kInvalidArg);
    CO_ASSERT_OK(co_await session->abort());
  }());
}

TEST_P(TestBlobDirectoryIO, StagingSmallerThanChunk) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    // A staging buffer smaller than (and not dividing) the chunk size: commit writes chunk
    // 0 in buffer-sized pieces through the single lease instead of refusing the put.
    constexpr uint32_t kStagingSize = 1536;
    static_assert(kChunkSize % kStagingSize != 0);
    auto pool = net::RDMABufPool::create(kStagingSize, 1);
    BlobDirectory dir(storageClient_, pool);
    for (size_t size : {size_t(1),
                        size_t(kStagingSize),
                        size_t(kStagingSize + 1),
                        size_t(kChunkSize - 1),
                        size_t(kChunkSize),
                        size_t(2 * kChunkSize + 5)}) {
      const auto name = fmt::format("small-staging-{}", size);
      for (auto mode : {BlobDirectory::PutMode::kFailIfExists, BlobDirectory::PutMode::kReplace}) {
        auto payload = pattern(size, uint8_t(size + int(mode)));
        auto session = co_await dir.beginPut(user_, kDir, layout_, name, mode);
        CO_ASSERT_OK(session);
        for (size_t off = 0; off < size;) {
          auto piece = std::min<size_t>(701, size - off);
          CO_ASSERT_OK(co_await writeT(*session, off, payload.data() + off, piece));
          off += piece;
        }
        auto committed = co_await folly::coro::timeout(session->commit(), std::chrono::seconds(30));
        CO_ASSERT_OK(committed);
        CO_ASSERT_TRUE(std::holds_alternative<BlobDirectory::PutSession::Published>(*committed));
        // the lease is back in the pool
        CO_ASSERT_TRUE(pool->tryAllocate().has_value());
        std::vector<uint8_t> buf(size);
        auto read = co_await readExisting(name, 0, buf.data(), buf.size());
        CO_ASSERT_OK(read);
        CO_ASSERT_EQ(*read, size);
        CO_ASSERT_EQ(buf, payload);
      }
    }

    // sparse chunk 0: unwritten holes still read back as zeros
    auto expected = std::vector<uint8_t>(kChunkSize + 8, 0);
    auto tail = pattern(13, 3);
    std::copy(tail.begin(), tail.end(), expected.begin() + kStagingSize + 100);
    auto beyond = pattern(8, 5);
    std::copy(beyond.begin(), beyond.end(), expected.begin() + kChunkSize);
    {
      auto session =
          co_await dir.beginPut(user_, kDir, layout_, "small-staging-sparse", BlobDirectory::PutMode::kFailIfExists);
      CO_ASSERT_OK(session);
      CO_ASSERT_OK(co_await writeT(*session, kStagingSize + 100, tail.data(), tail.size()));
      CO_ASSERT_OK(co_await writeT(*session, kChunkSize, beyond.data(), beyond.size()));
      CO_ASSERT_OK(co_await session->commit());
    }
    std::vector<uint8_t> buf(expected.size(), 0xff);
    auto read = co_await readExisting("small-staging-sparse", 0, buf.data(), buf.size());
    CO_ASSERT_OK(read);
    CO_ASSERT_EQ(*read, expected.size());
    CO_ASSERT_EQ(buf, expected);
  }());
}

TEST_P(TestBlobDirectoryIO, StreamingPutSession) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    // a multi-chunk blob streamed in odd-sized pieces: chunk 0 stays buffered, bytes
    // beyond it are merge-written as they arrive, close (commit) writes chunk 0 and the
    // index
    auto payload = pattern(2 * kChunkSize + 123, 7);
    {
      auto session = co_await dir_->beginPut(user_, kDir, layout_, "streamed", BlobDirectory::PutMode::kFailIfExists);
      CO_ASSERT_OK(session);
      size_t off = 0;
      while (off < payload.size()) {
        auto piece = std::min<size_t>(701, payload.size() - off);
        CO_ASSERT_OK(co_await writeT(*session, off, payload.data() + off, piece));  // offset-checked
        off += piece;
      }
      CO_ASSERT_EQ(session->size(), payload.size());
      CO_ASSERT_OK(co_await session->commit());
      // the session is sealed after commit
      CO_ASSERT_TRUE((co_await writeT(*session, payload.size(), payload.data(), 1)).hasError());
    }
    std::vector<uint8_t> buf(payload.size(), 0);
    auto n = co_await readExisting("streamed", 0, buf.data(), buf.size());
    CO_ASSERT_OK(n);
    CO_ASSERT_EQ(*n, payload.size());
    CO_ASSERT_TRUE(std::equal(payload.begin(), payload.end(), buf.begin()));

    // a single-chunk blob streamed in two pieces
    auto small = pattern(80, 9);
    {
      auto session = co_await dir_->beginPut(user_, kDir, layout_, "small", BlobDirectory::PutMode::kFailIfExists);
      CO_ASSERT_OK(session);
      CO_ASSERT_OK(co_await writeT(*session, 0, small.data(), 30));
      CO_ASSERT_OK(co_await writeT(*session, 30, small.data() + 30, 50));
      CO_ASSERT_OK(co_await session->commit());
    }
    n = co_await readExisting("small", 0, buf.data(), buf.size());
    CO_ASSERT_OK(n);
    CO_ASSERT_EQ(*n, small.size());
    CO_ASSERT_TRUE(std::equal(small.begin(), small.end(), buf.begin()));

    // aborted session: the written data chunks are cleaned up, the name never appears
    {
      auto session = co_await dir_->beginPut(user_, kDir, layout_, "aborted", BlobDirectory::PutMode::kFailIfExists);
      CO_ASSERT_OK(session);
      CO_ASSERT_OK(co_await writeT(*session, 0, payload.data(), payload.size()));  // chunks 1..2 on storage
      CO_ASSERT_OK(co_await session->abort());
      CO_ASSERT_TRUE((co_await session->commit()).hasError());  // sealed
    }
    auto attr = co_await dir_->statBlob(user_, kDir, layout_, "aborted");
    CO_ASSERT_OK(attr);
    CO_ASSERT_FALSE(attr->has_value());
    // only the two committed blobs remain in the directory:
    // "streamed" = index + 3 data chunks, "small" = index + 1 data chunk
    auto swept = co_await dir_->removeDirChunks(user_, kDir, layout_);
    CO_ASSERT_OK(swept);
    CO_ASSERT_EQ(*swept, 6);
  }());
}

TEST_P(TestBlobDirectoryIO, AbortReplacementPreservesCommittedGeneration) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    const auto old = pattern(kChunkSize + 71, 11);
    CO_ASSERT_OK(co_await putT("abort-replace", BlobDirectory::PutMode::kFailIfExists, old));
    BlobDirectory::BlobAttr before;
    co_await statExisting("abort-replace", before);
    // Empty, memory-only head, and multi-chunk puts take different abort paths.
    for (size_t size : {size_t(0), size_t(123), size_t(3 * kChunkSize + 19)}) {
      auto session =
          co_await dir_->beginPut(user_, kDir, layout_, "abort-replace", BlobDirectory::PutMode::kReplace, before);
      CO_ASSERT_OK(session);
      const auto generation = session->putUuid();
      const auto data = pattern(size, 37);
      if (size) {
        CO_ASSERT_OK(co_await writeT(*session, 0, data.data(), size));
      }
      CO_ASSERT_OK(co_await session->abort());
      CO_ASSERT_OK(co_await session->abort());  // duplicate closes cannot remove anything else
      CO_ASSERT_TRUE((co_await session->commit()).hasError());
      auto leftovers = co_await hf3fs::tests::sweepGeneration(*storageClient_, user_, kDir, layout_, generation);
      CO_ASSERT_OK(leftovers);
      CO_ASSERT_EQ(*leftovers, 0);
      BlobDirectory::BlobAttr after;
      co_await statExisting("abort-replace", after);
      CO_ASSERT_EQ(after.putUuid, before.putUuid);
      std::vector<uint8_t> readBuf(old.size());
      auto n = co_await readT("abort-replace", before, 0, readBuf.data(), readBuf.size());
      CO_ASSERT_OK(n);
      CO_ASSERT_EQ(*n, old.size());
      CO_ASSERT_EQ(readBuf, old);  // previously pinned readers still see the old bytes
    }
  }());
}

TEST_P(TestBlobDirectoryIO, PutContextCommitModeAndSealedResults) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto session = co_await dir_->beginPut(user_, kDir, layout_, "mode", BlobDirectory::PutMode::kFailIfExists);
    CO_ASSERT_OK(session);
    fuse::BlobPutContext ctx(std::move(*session));
    const auto autoMode = static_cast<uint32_t>(lib::fuse::BlobCommitMode::Auto);
    const auto manualMode = static_cast<uint32_t>(lib::fuse::BlobCommitMode::Manual);
    CO_ASSERT_FALSE(ctx.manualCommit);
    auto invalid = co_await ctx.setCommitMode(2);
    CO_ASSERT_TRUE(invalid.hasError());
    CO_ASSERT_EQ(invalid.error().code(), StatusCode::kInvalidArg);
    CO_ASSERT_FALSE(ctx.manualCommit);
    CO_ASSERT_OK(co_await ctx.setCommitMode(manualMode));
    CO_ASSERT_TRUE(ctx.manualCommit);
    CO_ASSERT_OK(co_await ctx.setCommitMode(manualMode));
    CO_ASSERT_OK(co_await ctx.setCommitMode(autoMode));
    CO_ASSERT_FALSE(ctx.manualCommit);
    CO_ASSERT_OK(co_await ctx.setCommitMode(manualMode));
    // Empty publication does not freeze the policy for the later replacement.
    ctx.emptyPublished = true;
    CO_ASSERT_OK(co_await ctx.setCommitMode(autoMode));
    CO_ASSERT_FALSE(ctx.manualCommit);
    CO_ASSERT_OK(co_await ctx.setCommitMode(manualMode));
    CO_ASSERT_TRUE(ctx.manualCommit);
    // A first write, a racing finalization, or an explicit seal freezes
    // the policy independently. A failed setter must leave the choice intact.
    for (int state = 0; state < 3; state++) {
      ctx.owner = state == 0 ? std::optional<uint64_t>(1) : std::nullopt;
      ctx.finalizing = state == 1;
      ctx.finalResult = state == 2 ? std::optional<Result<Void>>(Void{}) : std::nullopt;
      auto late = co_await ctx.setCommitMode(autoMode);
      CO_ASSERT_TRUE(late.hasError());
      CO_ASSERT_EQ(late.error().code(), MetaCode::kNoPermission);
      CO_ASSERT_TRUE(ctx.manualCommit);
    }
    CO_ASSERT_OK(ctx.syncResult(true));  // successful commit is replayed
    ctx.aborted = true;
    CO_ASSERT_OK(ctx.syncResult(false));  // successful abort closes are OK
    auto sync = ctx.syncResult(true);
    CO_ASSERT_TRUE(sync.hasError());
    CO_ASSERT_EQ(sync.error().code(), MetaCode::kNoPermission);
    ctx.finalResult = makeError(StatusCode::kIOError, "failed write");
    for (bool isFsync : {false, true}) {
      auto failed = ctx.syncResult(isFsync);
      CO_ASSERT_TRUE(failed.hasError());
      CO_ASSERT_EQ(failed.error().code(), StatusCode::kIOError);  // preserve poison
    }
    CO_ASSERT_OK(co_await ctx.session.abort());
  }());
}

TEST_P(TestBlobDirectoryIO, AtomicPutContextRequiresExplicitCommit) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto session = co_await dir_->beginPut(user_, kDir, layout_, "atomic-mode", BlobDirectory::PutMode::kReplace);
    CO_ASSERT_OK(session);
    fuse::BlobPutContext ctx(std::move(*session), fuse::BlobPutContext::Origin::AtomicPut);
    CO_ASSERT_TRUE(ctx.manualCommit);
    CO_ASSERT_OK(co_await ctx.setCommitMode(static_cast<uint32_t>(lib::fuse::BlobCommitMode::Manual)));
    auto result = co_await ctx.setCommitMode(static_cast<uint32_t>(lib::fuse::BlobCommitMode::Auto));
    CO_ASSERT_TRUE(result.hasError());
    CO_ASSERT_EQ(result.error().code(), MetaCode::kNoPermission);
    CO_ASSERT_TRUE(ctx.manualCommit);
    CO_ASSERT_OK(co_await ctx.session.abort());
  }());
}

TEST_P(TestBlobDirectoryIO, ReadPutSessionHeadAndClosed) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto session = co_await dir_->beginPut(user_, kDir, layout_, "read-put", BlobDirectory::PutMode::kReplace);
    CO_ASSERT_OK(session);
    auto n = co_await session->read(0, io(), 16, ioBuf_.get());
    CO_ASSERT_OK(n);
    CO_ASSERT_EQ(*n, 0);
    auto expected = pattern(40);
    CO_ASSERT_OK(co_await writeT(*session, 0, expected.data(), expected.size()));
    n = co_await session->read(10, io(), UINT64_MAX, ioBuf_.get());
    CO_ASSERT_OK(n);
    CO_ASSERT_EQ(*n, 30);
    CO_ASSERT_TRUE(std::equal(expected.begin() + 10, expected.end(), io()));
    n = co_await session->read(UINT64_MAX, io(), 1, ioBuf_.get());
    CO_ASSERT_OK(n);
    CO_ASSERT_EQ(*n, 0);
    auto attr = co_await dir_->statBlob(user_, kDir, layout_, "read-put");
    CO_ASSERT_OK(attr);
    CO_ASSERT_FALSE(attr->has_value());  // reads neither publish nor seal
    CO_ASSERT_OK(co_await session->commit());
    CO_ASSERT_ERROR(co_await session->read(0, io(), 1, ioBuf_.get()), StatusCode::kInvalidArg);
    session = co_await dir_->beginPut(user_, kDir, layout_, "read-abort", BlobDirectory::PutMode::kReplace);
    CO_ASSERT_OK(session);
    CO_ASSERT_OK(co_await writeT(*session, 0, expected.data(), expected.size()));
    CO_ASSERT_OK(co_await session->abort());
    CO_ASSERT_ERROR(co_await session->read(0, io(), 1, ioBuf_.get()), StatusCode::kInvalidArg);
  }());
}

TEST_P(TestBlobDirectoryIO, RandomOrderSparsePut) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    // blob spans chunks 0..4; chunk 3 is a hole (never written) and must read as zeros
    const uint64_t blobLen = 4 * kChunkSize + 200;
    std::vector<uint8_t> expected(blobLen, 0);
    auto session = co_await dir_->beginPut(user_, kDir, layout_, "sparse", BlobDirectory::PutMode::kFailIfExists);
    CO_ASSERT_OK(session);

    auto writeSegment = [&](uint64_t offset, size_t len, uint8_t salt) -> CoTask<void> {
      auto piece = pattern(len, salt);
      std::memcpy(expected.data() + offset, piece.data(), len);
      CO_ASSERT_OK(co_await writeT(*session, offset, piece.data(), piece.size()));
      for (uint64_t start : {uint64_t(0), uint64_t(kChunkSize - 3), uint64_t(kChunkSize + 20), blobLen, blobLen + 1}) {
        std::memset(io(), 0xee, blobLen + 16);
        auto n = co_await session->read(start, io(), blobLen + 16, ioBuf_.get());
        CO_ASSERT_OK(n);
        CO_ASSERT_EQ(*n, start < blobLen ? blobLen - start : 0);
        CO_ASSERT_TRUE(*n == 0 || std::equal(expected.begin() + start, expected.end(), io()));
        CO_ASSERT_EQ(io()[*n], 0xee);  // a short read never touches bytes past EOF
      }
    };

    co_await writeSegment(blobLen - 100, 100, 1);        // the very end first → the extent is fixed
    co_await writeSegment(10, 20, 2);                    // chunk 0 (buffered)
    co_await writeSegment(kChunkSize - 5, 10, 3);        // crosses chunk 0 / chunk 1
    co_await writeSegment(2 * kChunkSize - 50, 100, 4);  // crosses chunk 1 / chunk 2
    co_await writeSegment(12, 6, 5);                     // rewrite already-written bytes
    CO_ASSERT_EQ(session->size(), blobLen);
    CO_ASSERT_OK(co_await session->commit());

    std::vector<uint8_t> buf(blobLen, 0xee);
    auto n = co_await readExisting("sparse", 0, buf.data(), buf.size());
    CO_ASSERT_OK(n);
    CO_ASSERT_EQ(*n, blobLen);
    CO_ASSERT_TRUE(buf == expected);  // holes (incl. the untouched chunk 3) read back as zeros
  }());
}

TEST_P(TestBlobDirectoryIO, Chunk0RewriteBeforeCommit) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    // chunk 0 coalesces in the session buffer until commit: a whole-chunk write and a
    // later partial rewrite merge locally, storage sees only the final content
    const uint64_t blobLen = kChunkSize + 40;
    auto expected = pattern(blobLen, 1);
    auto session = co_await dir_->beginPut(user_, kDir, layout_, "rewrite", BlobDirectory::PutMode::kFailIfExists);
    CO_ASSERT_OK(session);
    CO_ASSERT_OK(co_await writeT(*session, 0, expected.data(), expected.size()));  // chunk 0 whole, buffered
    auto piece = pattern(20, 9);
    std::memcpy(expected.data() + 10, piece.data(), piece.size());
    CO_ASSERT_OK(co_await writeT(*session, 10, piece.data(), piece.size()));  // partial rewrite in the buffer
    CO_ASSERT_EQ(session->size(), blobLen);
    CO_ASSERT_OK(co_await session->commit());

    std::vector<uint8_t> buf(blobLen, 0xee);
    auto n = co_await readExisting("rewrite", 0, buf.data(), buf.size());
    CO_ASSERT_OK(n);
    CO_ASSERT_EQ(*n, blobLen);
    CO_ASSERT_TRUE(buf == expected);
  }());
}

TEST_P(TestBlobDirectoryIO, RemoveDirChunks) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    // Put both indexes on one physical chain to force pagination with a limit of 1.
    // Repeated stripes must still sweep that chain only once per round.
    layout_ = meta::Layout::newChainList(layout_.tableId, layout_.tableVersion, kChunkSize, {1, 1});
    co_await putAndVerify("small", pattern(128));           // index + data 0
    co_await putAndVerify("big", pattern(kChunkSize + 1));  // index + data 0..1

    auto swept = co_await dir_->removeDirChunks(user_, kDir, layout_, 1);
    CO_ASSERT_OK(swept);
    CO_ASSERT_EQ(*swept, 5);

    auto attr = co_await dir_->statBlob(user_, kDir, layout_, "small");
    CO_ASSERT_OK(attr);
    CO_ASSERT_FALSE(attr->has_value());
    attr = co_await dir_->statBlob(user_, kDir, layout_, "big");
    CO_ASSERT_OK(attr);
    CO_ASSERT_FALSE(attr->has_value());

    swept = co_await dir_->removeDirChunks(user_, kDir, layout_);
    CO_ASSERT_OK(swept);
    CO_ASSERT_EQ(*swept, 0);
  }());
}

TEST_P(TestBlobDirectoryIO, RemoveDirChunksBatched) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    layout_ = meta::Layout::newChainList(layout_.tableId, layout_.tableVersion, kChunkSize, {1, 2, 1, 2});
    for (uint32_t batchSize : {1u, 2u, 4u}) {
      clientConfig_.set_remove_batch_size(batchSize);
      // More indexes than fit in one page on both physical chains combined.
      // A page of five also exercises a partial final update batch for sizes 2/4.
      for (uint32_t i = 0; i < 13; ++i) {
        co_await putAndVerify(fmt::format("batched-{}", i), pattern(128));
      }
      auto swept = co_await dir_->removeDirChunks(user_, kDir, layout_, 5);
      CO_ASSERT_OK(swept);
      CO_ASSERT_EQ(*swept, 26);
      auto entries = co_await dir_->listBlobs(user_, kDir, layout_);
      CO_ASSERT_OK(entries);
      CO_ASSERT_TRUE(entries->empty());
      swept = co_await dir_->removeDirChunks(user_, kDir, layout_, 5);
      CO_ASSERT_OK(swept);
      CO_ASSERT_EQ(*swept, 0);
    }
  }());
}

/* CAS behaviors that only a real etag-carrying backend exercises. */

TEST_P(TestBlobDirectoryIO, IndexEtagIsGenerationUuid) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    // The generation uuid is the index chunk's etag: stat and list must agree, and each
    // new generation of the same name gets a fresh uuid (fresh etag).
    co_await putAndVerify("blob", pattern(kChunkSize + 3, 1));
    BlobDirectory::BlobAttr gen1;
    co_await statExisting("blob", gen1);
    CO_ASSERT_EQ(gen1.seq, 0u);
    CO_ASSERT_TRUE(gen1.hasPersistedMtime);
    CO_ASSERT_NE(gen1.timestamp, UtcTime{});

    auto listed = co_await dir_->listBlobs(user_, kDir, layout_);
    CO_ASSERT_OK(listed);
    CO_ASSERT_EQ(listed->size(), 1);
    CO_ASSERT_EQ((*listed)[0].putUuid, gen1.putUuid);  // stat and list decode the same etag
    CO_ASSERT_EQ((*listed)[0].seq, 0u);
    CO_ASSERT_TRUE((*listed)[0].attr().hasPersistedMtime);
    CO_ASSERT_EQ((*listed)[0].timestamp, gen1.timestamp);

    CO_ASSERT_OK(co_await putT("blob", BlobDirectory::PutMode::kReplace, pattern(20, 2)));
    BlobDirectory::BlobAttr gen2;
    co_await statExisting("blob", gen2);
    CO_ASSERT_NE(gen2.putUuid, gen1.putUuid);  // replace minted a new generation etag
    CO_ASSERT_EQ(gen2.seq, 0u);
    CO_ASSERT_TRUE(gen2.hasPersistedMtime);
    CO_ASSERT_NE(gen2.timestamp, gen1.timestamp);
  }());
}

TEST_P(TestBlobDirectoryIO, ReplaceAdvancesMtimePastPredecessorWithFasterClock) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    const auto aheadUs = UtcClock::now().toMicroseconds() + 3600 * int64_t{1000000};
    for (bool withHint : {false, true}) {
      const auto name = withHint ? "hinted" : "unhinted";
      co_await plantRecord(name, detail::makeIndex(0, std::nullopt, aheadUs), detail::generationTag(Uuid::random()));
      BlobDirectory::BlobAttr previous;
      co_await statExisting(name, previous);
      CO_ASSERT_EQ(previous.timestamp.toMicroseconds(), aheadUs);
      auto session = co_await dir_->beginPut(user_,
                                             kDir,
                                             layout_,
                                             name,
                                             BlobDirectory::PutMode::kReplace,
                                             withHint ? std::optional(previous) : std::nullopt);
      CO_ASSERT_OK(session);
      CO_ASSERT_OK(co_await session->commit());
      BlobDirectory::BlobAttr current;
      co_await statExisting(name, current);
      CO_ASSERT_TRUE(current.hasPersistedMtime);
      CO_ASSERT_EQ(current.timestamp.toMicroseconds(), aheadUs + 1);
      CO_ASSERT_EQ(current.timestamp, session->attr().timestamp);
    }
  }());
}

TEST_P(TestBlobDirectoryIO, ConcurrentCreateExactlyOneWins) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    // Many exclusive creators of the same name race; the index FailIfExists lets exactly
    // one commit, and every loser gets a normalized already-exists — no double success,
    // and the losers leave no live blob behind but their own generation's data chunks
    // (cleaned by their definite-failure path).
    constexpr int kRacers = 8;
    auto attempt = [this](int i) -> CoTryTask<void> {
      // each racer writes through its own leased buffer so the concurrent puts do not
      // stamp on a shared IO region
      auto rdma = co_await bufPool_->allocate();
      if (!rdma.valid()) co_return makeError(StorageClientCode::kMemoryError);
      storage::client::IOBuffer buf(rdma);
      auto payload = pattern(200, uint8_t(i + 1));
      std::memcpy(rdma.ptr(), payload.data(), payload.size());
      co_return co_await hf3fs::tests::putBlob(*dir_,
                                               user_,
                                               kDir,
                                               layout_,
                                               "contended",
                                               BlobDirectory::PutMode::kFailIfExists,
                                               rdma.ptr(),
                                               payload.size(),
                                               &buf);
    };
    std::vector<folly::SemiFuture<Result<Void>>> futures;
    for (int i = 0; i < kRacers; i++) {
      futures.push_back(attempt(i).scheduleOn(&requestExe_).start());
    }
    auto results = co_await folly::coro::collectAllRange(std::move(futures));

    int wins = 0;
    for (auto &r : results) {
      if (r.hasError()) {
        CO_ASSERT_TRUE(BlobDirectory::isAlreadyExists(r.error().code()));
      } else {
        wins++;
      }
    }
    CO_ASSERT_EQ(wins, 1);  // exactly one creator committed

    auto attr = co_await dir_->statBlob(user_, kDir, layout_, "contended");
    CO_ASSERT_OK(attr);
    CO_ASSERT_TRUE(attr->has_value());

    // the winning blob is one index + one data chunk; the losers' data chunks were
    // cleaned on their definite-failure path, so after removing the winner the sweep is 0
    auto removed = co_await dir_->removeBlob(user_, kDir, layout_, "contended");
    CO_ASSERT_OK(removed);
    CO_ASSERT_TRUE(*removed);
    auto swept = co_await dir_->removeDirChunks(user_, kDir, layout_);
    CO_ASSERT_OK(swept);
    CO_ASSERT_EQ(*swept, 0);
  }());
}

TEST_P(TestBlobDirectoryIO, ConcurrentReplaceLastWriterWins) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    using Session = BlobDirectory::PutSession;
    for (const int kReplacers : {8, 32}) {
      co_await putAndVerify("blob", pattern(kChunkSize + 7, 0));
      // Input leases must not exhaust the commit staging pool under higher fan-in.
      auto inputs = net::RDMABufPool::create(64 << 10, kReplacers);
      std::vector<Uuid> generations(kReplacers);
      auto attempt = [&](int i) -> CoTryTask<Session::CommitResult> {
        auto rdma = co_await inputs->allocate();
        if (!rdma.valid()) co_return makeError(StorageClientCode::kMemoryError);
        storage::client::IOBuffer buffer(rdma);
        auto payload = pattern(100 + i * 37, uint8_t(i + 1));
        std::memcpy(rdma.ptr(), payload.data(), payload.size());
        auto session = co_await dir_->beginPut(user_, kDir, layout_, "blob", BlobDirectory::PutMode::kReplace);
        CO_RETURN_ON_ERROR(session);
        generations[i] = session->putUuid();
        CO_RETURN_ON_ERROR(co_await session->write(0, rdma.ptr(), payload.size(), &buffer));
        co_return co_await session->commit();
      };
      std::vector<folly::SemiFuture<Result<Session::CommitResult>>> futures;
      for (int i = 0; i < kReplacers; i++) {
        futures.push_back(attempt(i).scheduleOn(&requestExe_).start());
      }
      auto results = co_await folly::coro::collectAllRange(std::move(futures));
      size_t published = 0;
      for (auto &result : results) {
        CO_ASSERT_OK(result);  // a witnessed overwrite is also successful
        published += std::holds_alternative<Session::Published>(*result);
      }
      CO_ASSERT_GT(published, 0);  // all writers cannot simply preserve the initial blob

      BlobDirectory::BlobAttr attr;
      co_await statExisting("blob", attr);
      auto winner = std::find(generations.begin(), generations.end(), attr.putUuid);
      CO_ASSERT_NE(winner, generations.end());
      const auto i = size_t(winner - generations.begin());
      CO_ASSERT_TRUE(std::holds_alternative<Session::Published>(*results[i]));
      const auto expected = pattern(100 + i * 37, uint8_t(i + 1));
      std::vector<uint8_t> actual(attr.length);
      auto n = co_await readT("blob", attr, 0, actual.data(), actual.size());
      CO_ASSERT_OK(n);
      CO_ASSERT_EQ(*n, expected.size());
      CO_ASSERT_EQ(actual, expected);  // exact bytes of one complete generation

      auto removed = co_await dir_->removeBlob(user_, kDir, layout_, "blob");
      CO_ASSERT_OK(removed);
      CO_ASSERT_TRUE(*removed);
      auto swept = co_await dir_->removeDirChunks(user_, kDir, layout_);
      CO_ASSERT_OK(swept);
      CO_ASSERT_EQ(*swept, 0);  // both displaced and superseded generations were cleaned
    }
  }());
}

TEST_P(TestBlobDirectoryIO, GuardedDeleteRacesRebind) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    // delete then a re-create of the same name: the guarded delete removes exactly the
    // generation it read, so a delete + concurrent recreate can never delete the new
    // generation's data while the index says the old one. Sequential form: delete the
    // original, recreate, delete again — each delete cleans its own generation only.
    co_await putAndVerify("blob", pattern(kChunkSize + 1, 1));  // gen1: index + 2 data chunks
    BlobDirectory::BlobAttr gen1;
    co_await statExisting("blob", gen1);

    auto removed = co_await dir_->removeBlob(user_, kDir, layout_, "blob");
    CO_ASSERT_OK(removed);
    CO_ASSERT_TRUE(*removed);

    // recreate under the same name → a fresh generation
    co_await putAndVerify("blob", pattern(50, 2));  // gen2: index + 1 data chunk
    BlobDirectory::BlobAttr gen2;
    co_await statExisting("blob", gen2);
    CO_ASSERT_NE(gen2.putUuid, gen1.putUuid);

    removed = co_await dir_->removeBlob(user_, kDir, layout_, "blob");
    CO_ASSERT_OK(removed);
    CO_ASSERT_TRUE(*removed);

    // both generations' data chunks were cleaned by their own delete — nothing leaked
    auto swept = co_await dir_->removeDirChunks(user_, kDir, layout_);
    CO_ASSERT_OK(swept);
    CO_ASSERT_EQ(*swept, 0);
  }());
}

TEST_P(TestBlobDirectoryIO, ReplaceWithGenerationHint) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    // The FUSE open-existing shape: the caller pins the current generation at open and
    // hands it to beginPut — the commit CASes on it directly, no index read anywhere.
    co_await putAndVerify("blob", pattern(kChunkSize + 3, 1));
    BlobDirectory::BlobAttr gen1;
    co_await statExisting("blob", gen1);

    auto payload = pattern(200, 2);
    auto session = co_await dir_->beginPut(user_, kDir, layout_, "blob", BlobDirectory::PutMode::kReplace, gen1);
    CO_ASSERT_OK(session);
    CO_ASSERT_OK(co_await writeT(*session, 0, payload.data(), payload.size()));
    CO_ASSERT_OK(co_await session->commit());

    // the new generation is live; the displaced one was cleaned right away
    BlobDirectory::BlobAttr gen2;
    co_await statExisting("blob", gen2);
    CO_ASSERT_EQ(gen2.putUuid, session->putUuid());
    std::vector<uint8_t> buf(payload.size(), 0);
    auto n = co_await readT("blob", gen2, 0, buf.data(), buf.size());
    CO_ASSERT_OK(n);
    CO_ASSERT_EQ(*n, payload.size());
    CO_ASSERT_TRUE(std::equal(payload.begin(), payload.end(), buf.begin()));
    auto stale = co_await readT("blob", gen1, 0, buf.data(), 1);
    CO_ASSERT_TRUE(stale.hasError());
    CO_ASSERT_EQ(stale.error().code(), StorageClientCode::kStaleVersion);

    auto removed = co_await dir_->removeBlob(user_, kDir, layout_, "blob");
    CO_ASSERT_OK(removed);
    CO_ASSERT_TRUE(*removed);
    auto swept = co_await dir_->removeDirChunks(user_, kDir, layout_);
    CO_ASSERT_OK(swept);
    CO_ASSERT_EQ(*swept, 0);  // gen1 did not leak
  }());
}

TEST_P(TestBlobDirectoryIO, ReplaceWithStaleGenerationHint) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    // The name was rebound between the caller's pin and its commit: the first CAS loses
    // with the winner's etag in the rejection, then reads its length before retrying — the
    // commit still succeeds and cleans exactly the generation it displaced.
    co_await putAndVerify("blob", pattern(100, 1));
    BlobDirectory::BlobAttr gen1;
    co_await statExisting("blob", gen1);

    CO_ASSERT_OK(co_await putT("blob", BlobDirectory::PutMode::kReplace, pattern(kChunkSize + 9, 2)));  // → gen2

    auto payload = pattern(300, 3);
    auto session = co_await dir_->beginPut(user_, kDir, layout_, "blob", BlobDirectory::PutMode::kReplace, gen1);
    CO_ASSERT_OK(session);
    CO_ASSERT_OK(co_await writeT(*session, 0, payload.data(), payload.size()));
    CO_ASSERT_OK(co_await session->commit());  // stale hint: one conflicted round, then success

    BlobDirectory::BlobAttr gen3;
    co_await statExisting("blob", gen3);
    CO_ASSERT_EQ(gen3.putUuid, session->putUuid());
    CO_ASSERT_TRUE(session->attr().hasPersistedMtime);
    CO_ASSERT_EQ(gen3.timestamp, session->attr().timestamp);
    std::vector<uint8_t> buf(payload.size(), 0);
    auto n = co_await readT("blob", gen3, 0, buf.data(), buf.size());
    CO_ASSERT_OK(n);
    CO_ASSERT_EQ(*n, payload.size());
    CO_ASSERT_TRUE(std::equal(payload.begin(), payload.end(), buf.begin()));

    // gen2 (the generation our CAS actually displaced) was cleaned by our commit; gen1
    // was cleaned by gen2's replace — nothing leaks
    auto removed = co_await dir_->removeBlob(user_, kDir, layout_, "blob");
    CO_ASSERT_OK(removed);
    CO_ASSERT_TRUE(*removed);
    auto swept = co_await dir_->removeDirChunks(user_, kDir, layout_);
    CO_ASSERT_OK(swept);
    CO_ASSERT_EQ(*swept, 0);
  }());
}

TEST_P(TestBlobDirectoryIO, ReplaceHintDeletedMeanwhile) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    // The hinted generation was deleted before the commit: the CAS carries
    // TagMatchOrCreate, so the commit degrades to a creation (semantically delete+put).
    co_await putAndVerify("blob", pattern(80, 1));
    BlobDirectory::BlobAttr gen1;
    co_await statExisting("blob", gen1);
    auto removed = co_await dir_->removeBlob(user_, kDir, layout_, "blob");
    CO_ASSERT_OK(removed);
    CO_ASSERT_TRUE(*removed);

    auto payload = pattern(120, 2);
    auto session = co_await dir_->beginPut(user_, kDir, layout_, "blob", BlobDirectory::PutMode::kReplace, gen1);
    CO_ASSERT_OK(session);
    CO_ASSERT_OK(co_await writeT(*session, 0, payload.data(), payload.size()));
    CO_ASSERT_OK(co_await session->commit());

    BlobDirectory::BlobAttr fresh;
    co_await statExisting("blob", fresh);
    CO_ASSERT_EQ(fresh.putUuid, session->putUuid());
    CO_ASSERT_EQ(fresh.length, payload.size());
  }());
}

TEST_P(TestBlobDirectoryIO, CommitIdempotentAfterLostResponse) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    // The session's own earlier commit attempt landed but its response was
    // lost (the storage client retries internally, possibly through another target) —
    // the retry's conflict carries our own uuid as the current etag, so commit() must
    // report success idempotently and must NOT clean the generation's live data. The
    // landed attempt is simulated by planting the exact chunks the commit would write.
    auto scenario = [&](std::string_view name,
                        BlobDirectory::PutMode mode,
                        std::optional<BlobDirectory::BlobAttr> hint,
                        const storage::ETag &plantExpectedTag) -> CoTask<void> {
      auto payload = pattern(150, uint8_t(name.size()));
      auto session = co_await dir_->beginPut(user_, kDir, layout_, name, mode, hint);
      CO_ASSERT_OK(session);
      CO_ASSERT_OK(co_await writeT(*session, 0, payload.data(), payload.size()));

      // "the first attempt landed": data chunk 0 + the index bound to our uuid
      co_await plantChunk0(name, session->putUuid(), payload);
      co_await plantIndex(name, payload.size(), detail::generationTag(session->putUuid()), plantExpectedTag);

      auto committed = co_await session->commit();  // conflict resolves to our own uuid
      CO_ASSERT_OK(committed);
      CO_ASSERT_TRUE(std::holds_alternative<BlobDirectory::PutSession::Published>(*committed));

      BlobDirectory::BlobAttr attr;
      co_await statExisting(name, attr);
      CO_ASSERT_EQ(attr.putUuid, session->putUuid());
      CO_ASSERT_EQ(attr.length, payload.size());
      // the data survived — the idempotent success took the no-cleanup path
      std::vector<uint8_t> buf(payload.size(), 0);
      auto n = co_await readT(name, attr, 0, buf.data(), buf.size());
      CO_ASSERT_OK(n);
      CO_ASSERT_EQ(*n, payload.size());
      CO_ASSERT_TRUE(std::equal(payload.begin(), payload.end(), buf.begin()));
    };

    // create: the retry sees AlreadyExists with its own uuid
    co_await scenario("create", BlobDirectory::PutMode::kFailIfExists, std::nullopt, {});
    // replace of an absent name (no hint): same AlreadyExists shape
    co_await scenario("replace-fresh", BlobDirectory::PutMode::kReplace, std::nullopt, {});

    // replace over an existing generation with the hint: the landed CAS displaced the
    // hinted generation, and the idempotent success still cleans it
    co_await putAndVerify("replace-over", pattern(kChunkSize + 1, 9));
    BlobDirectory::BlobAttr old;
    co_await statExisting("replace-over", old);
    co_await scenario("replace-over", BlobDirectory::PutMode::kReplace, old, detail::generationTag(old.putUuid));
    std::vector<uint8_t> buf(1, 0);
    auto stale = co_await readT("replace-over", old, 0, buf.data(), 1);
    CO_ASSERT_TRUE(stale.hasError());
    CO_ASSERT_EQ(stale.error().code(), StorageClientCode::kStaleVersion);

    // everything above is exactly three live blobs; nothing leaked
    for (auto name : {"create", "replace-fresh", "replace-over"}) {
      auto removed = co_await dir_->removeBlob(user_, kDir, layout_, name);
      CO_ASSERT_OK(removed);
      CO_ASSERT_TRUE(*removed);
    }
    auto swept = co_await dir_->removeDirChunks(user_, kDir, layout_);
    CO_ASSERT_OK(swept);
    CO_ASSERT_EQ(*swept, 0);
  }());
}

TEST_P(TestBlobDirectoryIO, CreateLosesToForeignGeneration) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    // The mirror case of the idempotent success: the conflict carries a FOREIGN uuid —
    // the create definitely lost, gets the normalized already-exists, and cleans its own
    // generation's data without touching the winner's.
    auto winner = pattern(90, 1);
    auto session = co_await dir_->beginPut(user_, kDir, layout_, "contested", BlobDirectory::PutMode::kFailIfExists);
    CO_ASSERT_OK(session);
    auto payload = pattern(kChunkSize + 40, 2);  // chunks >= 1 hit storage before the commit
    CO_ASSERT_OK(co_await writeT(*session, 0, payload.data(), payload.size()));

    // another writer commits the name first
    CO_ASSERT_OK(co_await putT("contested", BlobDirectory::PutMode::kFailIfExists, winner));

    auto conflict = co_await session->commit();
    CO_ASSERT_TRUE(conflict.hasError());
    CO_ASSERT_TRUE(BlobDirectory::isAlreadyExists(conflict.error().code()));

    // the winner is untouched, the loser's data chunks were cleaned
    std::vector<uint8_t> buf(winner.size(), 0);
    auto n = co_await readExisting("contested", 0, buf.data(), buf.size());
    CO_ASSERT_OK(n);
    CO_ASSERT_EQ(*n, winner.size());
    CO_ASSERT_TRUE(std::equal(winner.begin(), winner.end(), buf.begin()));
    auto removed = co_await dir_->removeBlob(user_, kDir, layout_, "contested");
    CO_ASSERT_OK(removed);
    CO_ASSERT_TRUE(*removed);
    auto swept = co_await dir_->removeDirChunks(user_, kDir, layout_);
    CO_ASSERT_OK(swept);
    CO_ASSERT_EQ(*swept, 0);
  }());
}

TEST_P(TestBlobDirectoryIO, VersionedETagGuardsReplaceAndRemove) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    using Mode = BlobDirectory::PutMode;
    const auto payload = pattern(kChunkSize + 13, 1);
    CO_ASSERT_OK(co_await putT("guarded", Mode::kFailIfExists, payload));
    BlobDirectory::BlobAttr legacy;
    co_await statExisting("guarded", legacy);
    auto conditional = co_await dir_->beginPut(user_, kDir, layout_, "guarded", Mode::kReplaceIfMatchOrCreate, legacy);
    CO_ASSERT_OK(conditional);

    co_await plantVersionedIndex("guarded", legacy, payload.size(), 1);
    BlobDirectory::BlobAttr current;
    co_await statExisting("guarded", current);
    CO_ASSERT_EQ(current.version(), (BlobVersion{legacy.putUuid, 1}));
    CO_ASSERT_ERROR(co_await dir_->beginPut(user_, kDir, layout_, "guarded", Mode::kReplaceIfMatchOrCreate, current),
                    StatusCode::kNotSupported);
    CO_ASSERT_ERROR(co_await conditional->commit(), StatusCode::kNotSupported);
    for (const auto &hint : {std::optional(current), std::optional<BlobDirectory::BlobAttr>()}) {
      auto session = co_await dir_->beginPut(user_, kDir, layout_, "guarded", Mode::kReplace, hint);
      CO_ASSERT_OK(session);
      CO_ASSERT_ERROR(co_await session->commit(), StatusCode::kNotSupported);
    }
    auto create = co_await putT("guarded", Mode::kFailIfExists, payload);
    CO_ASSERT_TRUE(create.hasError());
    CO_ASSERT_TRUE(BlobDirectory::isAlreadyExists(create.error().code()));
    CO_ASSERT_ERROR(co_await dir_->removeBlob(user_, kDir, layout_, "guarded"), StatusCode::kNotSupported);

    BlobDirectory::BlobAttr after;
    co_await statExisting("guarded", after);
    CO_ASSERT_EQ(after.version(), current.version());
    CO_ASSERT_EQ(after.length, payload.size());
    std::vector<uint8_t> bytes(payload.size());
    auto read = co_await readT("guarded", after, 0, bytes.data(), bytes.size());
    CO_ASSERT_OK(read);
    CO_ASSERT_EQ(*read, payload.size());
    CO_ASSERT_EQ(bytes, payload);

    // Reuse the captured v2 hint after deletion, then again after the name has an ordinary binding.
    CO_ASSERT_OK(co_await dir_->removeDirChunks(user_, kDir, layout_));
    std::optional<Uuid> previous;
    for (int attempt = 0; attempt < 2; ++attempt) {
      auto session = co_await dir_->beginPut(user_, kDir, layout_, "guarded", Mode::kReplace, current);
      CO_ASSERT_OK(session);
      auto result = co_await session->commit();
      CO_ASSERT_OK(result);
      const auto *published = std::get_if<BlobDirectory::PutSession::Published>(&*result);
      CO_ASSERT_TRUE(published);
      const auto &displaced = published->displaced;
      CO_ASSERT_EQ(displaced ? std::optional(displaced->putUuid) : std::nullopt, previous);
      co_await statExisting("guarded", after);
      CO_ASSERT_EQ(after.version(), BlobVersion{session->putUuid()});
      previous = after.putUuid;
    }
  }());
}

// A generation written in a newer, incompatible blob format is refused on every
// path that interprets its record — never misread, replaced or half-deleted — while the
// rest of the directory keeps working and the GC sweep still reclaims it by id range.
TEST_P(TestBlobDirectoryIO, NewerBlobFormatRejected) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    co_await putAndVerify("current", pattern(100));
    auto future = detail::makeIndex(0);
    future.formatVersion = BlobDirectory::kMaxBlobFormatVersion + 1;
    co_await plantRecord("future", future, detail::generationTag(Uuid::random()));

    CO_ASSERT_ERROR(co_await dir_->statBlob(user_, kDir, layout_, "future"), StatusCode::kNotSupported);
    CO_ASSERT_ERROR(co_await dir_->listBlobs(user_, kDir, layout_), StatusCode::kNotSupported);
    CO_ASSERT_ERROR(co_await dir_->removeBlob(user_, kDir, layout_, "future"), StatusCode::kNotSupported);
    auto replaced = co_await putT("future", BlobDirectory::PutMode::kReplace, pattern(10));
    CO_ASSERT_ERROR(replaced, StatusCode::kNotSupported);
    auto created = co_await putT("future", BlobDirectory::PutMode::kFailIfExists, pattern(10));
    CO_ASSERT_TRUE(created.hasError());
    CO_ASSERT_TRUE(BlobDirectory::isAlreadyExists(created.error().code()));

    // other blobs are unaffected
    BlobDirectory::BlobAttr attr;
    co_await statExisting("current", attr);
    CO_ASSERT_EQ(attr.length, 100);

    auto swept = co_await dir_->removeDirChunks(user_, kDir, layout_);
    CO_ASSERT_OK(swept);
    CO_ASSERT_GE(*swept, 3);  // both indexes and the current blob's data chunk
    swept = co_await dir_->removeDirChunks(user_, kDir, layout_);
    CO_ASSERT_OK(swept);
    CO_ASSERT_EQ(*swept, 0);
  }());
}

/* Data layouts: the index stays on the directory layout, each generation's
   data on its own recorded layout. */

class TestBlobDirectoryDataLayout : public TestBlobDirectoryIO {
 protected:
  CoTryTask<BlobDirectory::PutSession::CommitResult> putWithLayout(std::string_view name,
                                                                   BlobDirectory::PutMode mode,
                                                                   const std::vector<uint8_t> &data,
                                                                   std::optional<meta::Layout> dataLayout) {
    auto session = co_await dir_->beginPut(user_, kDir, layout_, name, mode, std::nullopt, false, dataLayout);
    CO_RETURN_ON_ERROR(session);
    std::memcpy(io(), data.data(), data.size());
    CO_RETURN_ON_ERROR(co_await session->write(0, io(), data.size(), ioBuf_.get()));
    co_return co_await session->commit();
  }

  CoTask<void> verify(std::string_view name,
                      const std::vector<uint8_t> &payload,
                      const std::optional<meta::Layout> &dataLayout,
                      uint64_t seq = 0) {
    BlobDirectory::BlobAttr attr;
    co_await statExisting(name, attr);
    CO_ASSERT_EQ(attr.length, payload.size());
    CO_ASSERT_EQ(attr.dataLayout, dataLayout);
    CO_ASSERT_EQ(attr.seq, seq);
    std::vector<uint8_t> readBuf(payload.size() + 16, 0);
    auto n = co_await readT(name, attr, 0, readBuf.data(), readBuf.size());
    CO_ASSERT_OK(n);
    CO_ASSERT_EQ(*n, payload.size());
    CO_ASSERT_TRUE(std::equal(payload.begin(), payload.end(), readBuf.begin()));
  }

  meta::Layout chains(std::vector<uint32_t> indexes) const {
    return meta::Layout::newChainList(layout_.tableId, layout_.tableVersion, kChunkSize, std::move(indexes));
  }

  void SetUp() override {
    TestBlobDirectoryIO::SetUp();
    layout_ = chains({1, 2});  // the index layout; data layouts below use chains 3 and 4
  }
};

INSTANTIATE_TEST_SUITE_P(StorageBackends,
                         TestBlobDirectoryDataLayout,
                         ::testing::Values(StorageImpl::RPC, StorageImpl::Blob),
                         [](const ::testing::TestParamInfo<StorageImpl> &info) {
                           return info.param == StorageImpl::RPC ? "RPC" : "Blob";
                         });

TEST_P(TestBlobDirectoryDataLayout, ListAndReadMixedETagFormats) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    constexpr uint64_t seq = 0xf123456789abcdefULL;
    const auto striped = chains({3, 4});
    const auto payload = pattern(2 * kChunkSize + 37, 3);
    const auto mode = BlobDirectory::PutMode::kFailIfExists;
    CO_ASSERT_OK(co_await putT("base", mode, pattern(11, 1)));
    CO_ASSERT_OK(co_await putWithLayout("striped", mode, pattern(13, 2), striped));
    CO_ASSERT_OK(co_await putWithLayout("versioned", mode, payload, striped));
    BlobDirectory::BlobAttr original;
    co_await statExisting("versioned", original);
    co_await plantVersionedIndex("versioned", original, payload.size(), seq);
    co_await verify("versioned", payload, striped, seq);

    auto listed = co_await dir_->listBlobs(user_, kDir, layout_);
    CO_ASSERT_OK(listed);
    std::map<std::string, uint64_t> sequences;
    for (const auto &entry : *listed) {
      CO_ASSERT_TRUE(sequences.emplace(entry.name, entry.attr().seq).second);
    }
    const decltype(sequences) expected{{"base", 0}, {"striped", 0}, {"versioned", seq}};
    CO_ASSERT_EQ(sequences, expected);
  }());
}

TEST_P(TestBlobDirectoryDataLayout, PutReadListReplaceRemove) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    const auto dataA = chains({3, 4});
    const auto dataB = chains({4});
    for (size_t size : {size_t(100), size_t(kChunkSize), size_t(3 * kChunkSize + 5)}) {
      auto name = fmt::format("a-{}", size);
      auto payload = pattern(size, 1);
      CO_ASSERT_OK(co_await putWithLayout(name, BlobDirectory::PutMode::kFailIfExists, payload, dataA));
      co_await verify(name, payload, dataA);
    }
    // the index layout is never recorded, whether omitted or passed explicitly
    CO_ASSERT_OK(co_await putWithLayout("plain", BlobDirectory::PutMode::kFailIfExists, pattern(77), std::nullopt));
    co_await verify("plain", pattern(77), std::nullopt);
    CO_ASSERT_OK(co_await putWithLayout("same", BlobDirectory::PutMode::kFailIfExists, pattern(78), layout_));
    co_await verify("same", pattern(78), std::nullopt);

    auto listed = co_await dir_->listBlobs(user_, kDir, layout_);
    CO_ASSERT_OK(listed);
    CO_ASSERT_EQ(listed->size(), 5);
    for (const auto &entry : *listed) {
      CO_ASSERT_EQ(entry.dataLayout, entry.name.starts_with("a-") ? std::optional(dataA) : std::nullopt);
    }

    // Replacing switches the layout; the displaced generation is cleaned on its own layout.
    const auto name = fmt::format("a-{}", 3 * kChunkSize + 5);
    BlobDirectory::BlobAttr old;
    co_await statExisting(name, old);
    auto replacement = pattern(2 * kChunkSize + 9, 2);
    auto replaced = co_await putWithLayout(name, BlobDirectory::PutMode::kReplace, replacement, dataB);
    CO_ASSERT_OK(replaced);
    auto *published = std::get_if<BlobDirectory::PutSession::Published>(&*replaced);
    CO_ASSERT_TRUE(published && published->displaced);
    CO_ASSERT_EQ(published->displaced->dataLayout, dataA);
    co_await verify(name, replacement, dataB);
    auto leftover =
        co_await hf3fs::tests::sweepGeneration(*storageClient_, user_, kDir, chains({1, 2, 3, 4}), old.putUuid);
    CO_ASSERT_OK(leftover);
    CO_ASSERT_EQ(*leftover, 0);

    // Removal cleans the data on the recorded layout.
    BlobDirectory::BlobAttr current;
    co_await statExisting(name, current);
    auto removed = co_await dir_->removeBlob(user_, kDir, layout_, name);
    CO_ASSERT_OK(removed);
    CO_ASSERT_EQ(*removed, current.putUuid);
    leftover =
        co_await hf3fs::tests::sweepGeneration(*storageClient_, user_, kDir, chains({1, 2, 3, 4}), current.putUuid);
    CO_ASSERT_OK(leftover);
    CO_ASSERT_EQ(*leftover, 0);
  }());
}

TEST_P(TestBlobDirectoryDataLayout, CommitWholeOnAnotherChain) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    // chunk 0 of a data layout on other chains cannot join the index batch: commitWhole
    // writes it with the other chunks
    const auto data = chains({3, 4});
    for (size_t size : {size_t(1), size_t(kChunkSize), size_t(3 * kChunkSize + 5)}) {
      auto name = fmt::format("whole-{}", size);
      auto payload = pattern(size, 4);
      std::memcpy(io(), payload.data(), size);
      auto session =
          co_await dir_
              ->beginPut(user_, kDir, layout_, name, BlobDirectory::PutMode::kReplace, std::nullopt, false, data);
      CO_ASSERT_OK(session);
      auto committed = co_await session->commitWhole(io(), size, ioBuf_.get());
      CO_ASSERT_OK(committed);
      CO_ASSERT_TRUE(std::holds_alternative<BlobDirectory::PutSession::Published>(*committed));
      co_await verify(name, payload, data);
    }
  }());
}

TEST_P(TestBlobDirectoryDataLayout, AbortCleansDataLayout) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto session = co_await dir_->beginPut(user_,
                                           kDir,
                                           layout_,
                                           "aborted",
                                           BlobDirectory::PutMode::kFailIfExists,
                                           std::nullopt,
                                           false,
                                           chains({3, 4}));
    CO_ASSERT_OK(session);
    auto payload = pattern(3 * kChunkSize, 3);
    CO_ASSERT_OK(co_await writeT(*session, 0, payload.data(), payload.size()));
    CO_ASSERT_EQ(session->attr().dataLayout, chains({3, 4}));
    const auto uuid = session->putUuid();
    CO_ASSERT_OK(co_await session->abort());
    auto leftover = co_await hf3fs::tests::sweepGeneration(*storageClient_, user_, kDir, chains({1, 2, 3, 4}), uuid);
    CO_ASSERT_OK(leftover);
    CO_ASSERT_EQ(*leftover, 0);
  }());
}

TEST_P(TestBlobDirectoryDataLayout, RejectsUnusableDataLayout) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto progressive = chains({3, 4});
    progressive.stripeQuotaChunks = 8;
    progressive.stripeGrowthFactor = 4;
    for (const auto &bad : {meta::Layout(), progressive}) {
      auto session =
          co_await dir_
              ->beginPut(user_, kDir, layout_, "bad", BlobDirectory::PutMode::kReplace, std::nullopt, false, bad);
      CO_ASSERT_ERROR(session, StatusCode::kInvalidArg);
    }
    // a chunk size far above the staging pool's buffer size is usable: beginPut no longer refuses
    // it (the head chunk here still fits one pool buffer; the piecewise path is covered by
    // StagingSmallerThanChunk)
    auto huge = meta::Layout::newChainList(layout_.tableId, layout_.tableVersion, 1 << 20, {3});
    const std::vector<meta::Layout> dataLayouts{chains({3}), chains({4}), huge};
    const auto payload = pattern(2 * kChunkSize + 123, 21);
    CO_ASSERT_OK(co_await putWithLayout("huge-chunk", BlobDirectory::PutMode::kFailIfExists, payload, {huge}));
    co_await verify("huge-chunk", payload, huge);
    auto sweptHuge = co_await dir_->removeDirChunks(user_, kDir, layout_, 1, dataLayouts);
    CO_ASSERT_OK(sweptHuge);
    CO_ASSERT_EQ(*sweptHuge, 2);  // the index and huge-chunk's data chunk
  }());
}

// Directory GC sweeps data on every listed data layout; without them it would leak.
TEST_P(TestBlobDirectoryDataLayout, RemoveDirChunksCoversDataLayouts) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    const std::vector<meta::Layout> dataLayouts{chains({3}), chains({4}), layout_};
    CO_ASSERT_OK(
        co_await putWithLayout("x", BlobDirectory::PutMode::kFailIfExists, pattern(2 * kChunkSize), dataLayouts[0]));
    CO_ASSERT_OK(
        co_await putWithLayout("y", BlobDirectory::PutMode::kFailIfExists, pattern(2 * kChunkSize), dataLayouts[1]));
    CO_ASSERT_OK(co_await putWithLayout("z", BlobDirectory::PutMode::kFailIfExists, pattern(100), std::nullopt));

    // the index layout alone reaches the indexes and z's data only
    auto swept = co_await dir_->removeDirChunks(user_, kDir, layout_);
    CO_ASSERT_OK(swept);
    CO_ASSERT_EQ(*swept, 4);
    swept = co_await dir_->removeDirChunks(user_, kDir, layout_, 1, dataLayouts);
    CO_ASSERT_OK(swept);
    CO_ASSERT_EQ(*swept, 4);  // x and y: two data chunks each
    swept = co_await dir_->removeDirChunks(user_, kDir, chains({1, 2, 3, 4}));
    CO_ASSERT_OK(swept);
    CO_ASSERT_EQ(*swept, 0);
  }());
}

}  // namespace
}  // namespace hf3fs::blobdir
