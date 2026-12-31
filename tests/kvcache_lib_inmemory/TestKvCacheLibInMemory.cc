#include <gtest/gtest.h>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "client/kvcache/lib/Conv.h"
#include "client/kvcache/lib/IoBufHandle.h"
#include "client/kvcache/lib/KvCacheLibInMemory.h"
#include "common/utils/StatusCode.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::kvcache::lib {
namespace {

// Helper: build a SmallBytesKey from a string literal (zero-padded to 16B).
inline SmallBytesKey toKey(const char *s) {
  uint8_t buf[16]{};
  for (size_t i = 0; s[i] && i < 16; ++i) buf[i] = static_cast<uint8_t>(s[i]);
  return SmallBytesKey(buf, 16);
}

inline SmallBytesKey toVarKey(std::string_view s) {
  return SmallBytesKey(reinterpret_cast<const uint8_t *>(s.data()), s.size());
}

// Find a tag value in a flat userAttrs vector; nullptr if the key is absent.
inline const std::string *findTag(const std::vector<std::pair<std::string, std::string>> &tags, std::string_view key) {
  for (const auto &[k, v] : tags) {
    if (k == key) {
      return &v;
    }
  }
  return nullptr;
}

class KvCacheLibInMemoryTest : public ::testing::Test {
 protected:
  void SetUp() override {
    client_ = KvCacheLibClient::createInMemory(0);
    auto table = client_->open_table("test_table");
    ASSERT_TRUE(table);
    table_ = std::move(*table);
  }

  std::shared_ptr<KvCacheLibClient> client_;
  std::shared_ptr<KvCacheLibTable> table_;
};

// Helper: create an IoBufHandle wrapping a raw buffer (works without IBManager).
std::shared_ptr<IoBufHandle> makeBuf(uint8_t *data, uint64_t size) {
  auto result = registerIoBuf(data, size, -1);
  EXPECT_TRUE(result.hasValue());
  return std::move(*result);
}

TEST_F(KvCacheLibInMemoryTest, WriteAndRead) {
  // Prepare data.
  std::vector<uint8_t> writeData(1024);
  for (size_t i = 0; i < writeData.size(); ++i) writeData[i] = static_cast<uint8_t>(i & 0xFF);

  auto writeBuf = makeBuf(writeData.data(), writeData.size());

  // Write.
  BlobKey key{.key = toKey("blob1"), .root = toKey("root1")};
  WriteRequest wreq;
  wreq.key = key;
  wreq.buf = writeBuf;
  wreq.dataLength = writeData.size();
  wreq.userAttrs = {{"k1", "v1"}};

  auto writeResults = table_->write(std::span<WriteRequest>(&wreq, 1), 0);
  ASSERT_EQ(writeResults.size(), 1u);
  ASSERT_OK(writeResults[0]);

  // write() only copies userAttrs — the WriteRequest (and its tags) must stay intact so a failed
  // write can be retried with the same request instead of silently writing empty attributes.
  ASSERT_EQ(wreq.userAttrs.size(), 1u);
  ASSERT_EQ(wreq.userAttrs[0].first, "k1");
  ASSERT_EQ(wreq.userAttrs[0].second, "v1");

  // Read back.
  std::vector<uint8_t> readData(1024, 0);
  auto readBuf = makeBuf(readData.data(), readData.size());

  ReadRequest rreq;
  rreq.key = key;
  rreq.buf = readBuf;
  rreq.dataLength = readData.size();

  auto readResults = table_->read(std::span<ReadRequest>(&rreq, 1), ReadOptions::withTimeout(0));
  ASSERT_EQ(readResults.size(), 1u);
  ASSERT_OK(readResults[0]);

  auto &resp = *readResults[0];
  ASSERT_EQ(resp.dataLength, writeData.size());
  // ASSERT_EQ(resp.meta.userAttrs.at("k1"), "v1");
  ASSERT_EQ(readData, writeData);
}

// Zero-length blob: written and read with a null buffer (no data at all).
TEST_F(KvCacheLibInMemoryTest, WriteZeroLengthAndRead) {
  BlobKey key{.key = toKey("zero"), .root = toKey("root0")};

  WriteRequest wreq;
  wreq.key = key;
  wreq.buf = nullptr;  // a zero-length blob needs no buffer
  wreq.dataLength = 0;
  wreq.userAttrs = {{"k1", "v1"}};

  auto writeResults = table_->write(std::span<WriteRequest>(&wreq, 1), 0);
  ASSERT_EQ(writeResults.size(), 1u);
  ASSERT_OK(writeResults[0]);

  auto checkResults = table_->check(std::span<const BlobKey>(&key, 1), 0);
  ASSERT_EQ(checkResults.size(), 1u);
  ASSERT_OK(checkResults[0]);
  ASSERT_EQ(checkResults[0]->dataLength, 0u);

  ReadRequest rreq;
  rreq.key = key;
  rreq.buf = nullptr;
  rreq.dataLength = 0;

  auto readResults = table_->read(std::span<ReadRequest>(&rreq, 1), ReadOptions::withTimeout(0));
  ASSERT_EQ(readResults.size(), 1u);
  ASSERT_OK(readResults[0]);
  ASSERT_EQ(readResults[0]->dataLength, 0u);

  // Reading with a real buffer must also work — a reader generally doesn't know in advance that
  // the blob is zero-length. Nothing gets copied and the reported length is 0.
  {
    std::vector<uint8_t> scratch(64, 0xEE);
    auto scratchBuf = makeBuf(scratch.data(), scratch.size());
    ReadRequest bufReq;
    bufReq.key = key;
    bufReq.buf = scratchBuf;
    bufReq.dataLength = scratch.size();
    auto bufResults = table_->read(std::span<ReadRequest>(&bufReq, 1), ReadOptions::withTimeout(0));
    ASSERT_EQ(bufResults.size(), 1u);
    ASSERT_OK(bufResults[0]);
    ASSERT_EQ(bufResults[0]->dataLength, 0u);
    ASSERT_EQ(scratch[0], 0xEE) << "buffer must be untouched for a zero-length blob";
  }

  // Overwrite the zero-length blob with real data and read it back.
  std::vector<uint8_t> data(128);
  for (size_t i = 0; i < data.size(); ++i) data[i] = static_cast<uint8_t>(i);
  auto buf = makeBuf(data.data(), data.size());

  WriteRequest wreq2;
  wreq2.key = key;
  wreq2.buf = buf;
  wreq2.dataLength = data.size();
  auto wr2 = table_->write(std::span<WriteRequest>(&wreq2, 1), 0);
  ASSERT_EQ(wr2.size(), 1u);
  ASSERT_OK(wr2[0]);

  std::vector<uint8_t> readData(data.size(), 0);
  auto rbuf = makeBuf(readData.data(), readData.size());

  ReadRequest rreq2;
  rreq2.key = key;
  rreq2.buf = rbuf;
  rreq2.dataLength = readData.size();
  auto rd2 = table_->read(std::span<ReadRequest>(&rreq2, 1), ReadOptions::withTimeout(0));
  ASSERT_EQ(rd2.size(), 1u);
  ASSERT_OK(rd2[0]);
  ASSERT_EQ(rd2[0]->dataLength, data.size());
  ASSERT_EQ(readData, data);
}

TEST_F(KvCacheLibInMemoryTest, NullBufferNonZeroLengthRejected) {
  // Write a non-empty blob first.
  std::vector<uint8_t> data(64);
  for (size_t i = 0; i < data.size(); ++i) data[i] = static_cast<uint8_t>(i);
  auto buf = makeBuf(data.data(), data.size());

  BlobKey key{.key = toKey("nullbuf"), .root = toKey("root0")};
  WriteRequest wreq{.key = key, .buf = buf, .dataLength = data.size()};
  auto wr = table_->write(std::span<WriteRequest>(&wreq, 1), 0);
  ASSERT_EQ(wr.size(), 1u);
  ASSERT_OK(wr[0]);

  // A null buffer is only allowed when there is nothing to copy — same contract as the RDMA
  // implementation, which rejects these with kInvalidArg instead of dereferencing nullptr.
  WriteRequest badWrite{.key = key, .buf = nullptr, .dataLength = 16};
  auto badWr = table_->write(std::span<WriteRequest>(&badWrite, 1), 0);
  ASSERT_EQ(badWr.size(), 1u);
  ASSERT_ERROR(badWr[0], StatusCode::kInvalidArg);

  ReadRequest badRead{.key = key, .buf = nullptr, .dataLength = data.size()};
  auto badRd = table_->read(std::span<ReadRequest>(&badRead, 1), ReadOptions::withTimeout(0));
  ASSERT_EQ(badRd.size(), 1u);
  ASSERT_ERROR(badRd[0], StatusCode::kInvalidArg);

  // The rejected write must not have clobbered the blob.
  std::vector<uint8_t> readData(data.size(), 0);
  auto rbuf = makeBuf(readData.data(), readData.size());
  ReadRequest rreq{.key = key, .buf = rbuf, .dataLength = readData.size()};
  auto rd = table_->read(std::span<ReadRequest>(&rreq, 1), ReadOptions::withTimeout(0));
  ASSERT_EQ(rd.size(), 1u);
  ASSERT_OK(rd[0]);
  ASSERT_EQ(rd[0]->dataLength, data.size());
  ASSERT_EQ(readData, data);
}

TEST_F(KvCacheLibInMemoryTest, VariableLengthBlobKeysDoNotCollide) {
  // These collided with the old "key + root + depth" store key encoding.
  BlobKey key1{.key = toVarKey("ab"), .root = toVarKey("c"), .depth = 1};
  BlobKey key2{.key = toVarKey("a"), .root = toVarKey("bc"), .depth = 1};

  std::vector<uint8_t> data1{1, 2, 3, 4};
  std::vector<uint8_t> data2{5, 6, 7, 8, 9};
  auto buf1 = makeBuf(data1.data(), data1.size());
  auto buf2 = makeBuf(data2.data(), data2.size());

  std::vector<WriteRequest> writes = {
      {.key = key1, .buf = buf1, .dataLength = data1.size()},
      {.key = key2, .buf = buf2, .dataLength = data2.size()},
  };
  auto writeResults = table_->write(writes, 0);
  ASSERT_EQ(writeResults.size(), 2u);
  ASSERT_OK(writeResults[0]);
  ASSERT_OK(writeResults[1]);

  std::vector<uint8_t> readData1(data1.size(), 0);
  std::vector<uint8_t> readData2(data2.size(), 0);
  auto readBuf1 = makeBuf(readData1.data(), readData1.size());
  auto readBuf2 = makeBuf(readData2.data(), readData2.size());
  std::vector<ReadRequest> reads = {
      {.key = key1, .buf = readBuf1, .dataLength = readData1.size()},
      {.key = key2, .buf = readBuf2, .dataLength = readData2.size()},
  };

  auto readResults = table_->read(reads, ReadOptions::withTimeout(0));
  ASSERT_EQ(readResults.size(), 2u);
  ASSERT_OK(readResults[0]);
  ASSERT_OK(readResults[1]);
  ASSERT_EQ(readResults[0]->dataLength, data1.size());
  ASSERT_EQ(readResults[1]->dataLength, data2.size());
  ASSERT_EQ(readData1, data1);
  ASSERT_EQ(readData2, data2);
}

TEST_F(KvCacheLibInMemoryTest, CheckMetadata) {
  // Write a blob.
  std::vector<uint8_t> data(64, 0xAB);
  auto buf = makeBuf(data.data(), data.size());

  BlobKey key{.key = toKey("meta_blob"), .root = toKey("root")};
  WriteRequest wreq;
  wreq.key = key;
  wreq.buf = buf;
  wreq.dataLength = data.size();
  wreq.userAttrs = {{"author", "test"}};

  auto wr = table_->write(std::span<WriteRequest>(&wreq, 1), 0);
  ASSERT_EQ(wr.size(), 1u);
  ASSERT_OK(wr[0]);

  // Check (metadata only).
  auto checkResults = table_->check(std::span<const BlobKey>(&key, 1), 0);
  ASSERT_EQ(checkResults.size(), 1u);
  ASSERT_OK(checkResults[0]);
  ASSERT_EQ(checkResults[0]->dataLength, data.size());
  const auto *author = findTag(checkResults[0]->meta.userAttrs, "author");
  ASSERT_NE(author, nullptr);
  ASSERT_EQ(*author, "test");
}

TEST(KvCacheLibConversionTest, MovesMetadataStorage) {
  hf3fs::kvcache::KvCacheBlobMeta meta;
  meta.length = 1024;
  meta.parentKey = std::string(128, 'p');
  meta.userAttrs.emplace("attr", std::string(128, 'v'));

  hf3fs::kvcache::KvBlobReadRsp response{std::move(meta), 0};
  const auto *parentData = response.meta.parentKey.data();
  const auto *attrValueData = response.meta.userAttrs.at("attr").data();

  auto converted = toLibType(std::move(response));

  ASSERT_TRUE(converted.meta.parentKey.has_value());
  EXPECT_EQ(converted.dataLength, 1024);
  EXPECT_EQ(converted.meta.parentKey->data(), parentData);
  const auto *attr = findTag(converted.meta.userAttrs, "attr");
  ASSERT_NE(attr, nullptr);
  EXPECT_EQ(attr->data(), attrValueData);
}

TEST_F(KvCacheLibInMemoryTest, ReadNotFound) {
  BlobKey key{.key = toKey("nonexistent"), .root = toKey("root")};
  std::vector<uint8_t> data(64, 0);
  auto buf = makeBuf(data.data(), data.size());

  ReadRequest rreq;
  rreq.key = key;
  rreq.buf = buf;
  rreq.dataLength = data.size();

  auto results = table_->read(std::span<ReadRequest>(&rreq, 1), ReadOptions::withTimeout(0));
  ASSERT_EQ(results.size(), 1u);
  ASSERT_ERROR(results[0], StorageClientCode::kChunkNotFound);
}

TEST_F(KvCacheLibInMemoryTest, CheckNotFound) {
  BlobKey key{.key = toKey("nonexistent"), .root = toKey("root")};
  auto results = table_->check(std::span<const BlobKey>(&key, 1), 0);
  ASSERT_EQ(results.size(), 1u);
  ASSERT_ERROR(results[0], StorageClientCode::kChunkNotFound);
}

TEST_F(KvCacheLibInMemoryTest, Remove) {
  // Write.
  std::vector<uint8_t> data(32, 0xCD);
  auto buf = makeBuf(data.data(), data.size());

  BlobKey key{.key = toKey("to_remove"), .root = toKey("root")};
  WriteRequest wreq;
  wreq.key = key;
  wreq.buf = buf;
  wreq.dataLength = data.size();

  auto wr = table_->write(std::span<WriteRequest>(&wreq, 1), 0);
  ASSERT_OK(wr[0]);

  // Verify exists.
  auto check1 = table_->check(std::span<const BlobKey>(&key, 1), 0);
  ASSERT_OK(check1[0]);

  // Remove.
  auto rmResults = table_->remove(std::span<const BlobKey>(&key, 1), 0);
  ASSERT_EQ(rmResults.size(), 1u);
  ASSERT_OK(rmResults[0]);

  // Verify gone.
  auto check2 = table_->check(std::span<const BlobKey>(&key, 1), 0);
  ASSERT_ERROR(check2[0], StorageClientCode::kChunkNotFound);
}

TEST_F(KvCacheLibInMemoryTest, RemoveNotFound) {
  BlobKey key{.key = toKey("nonexistent"), .root = toKey("root")};
  auto results = table_->remove(std::span<const BlobKey>(&key, 1), 0);
  ASSERT_EQ(results.size(), 1u);
  ASSERT_ERROR(results[0], StorageClientCode::kChunkNotFound);
}

TEST_F(KvCacheLibInMemoryTest, WriteOverwrite) {
  BlobKey key{.key = toKey("overwrite_me"), .root = toKey("root")};

  // First write.
  std::vector<uint8_t> data1(16, 0x11);
  auto buf1 = makeBuf(data1.data(), data1.size());
  WriteRequest w1{.key = key, .buf = buf1, .dataLength = data1.size()};
  auto wr1 = table_->write(std::span<WriteRequest>(&w1, 1), 0);
  ASSERT_OK(wr1[0]);

  // Overwrite with different data.
  std::vector<uint8_t> data2(32, 0x22);
  auto buf2 = makeBuf(data2.data(), data2.size());
  WriteRequest w2{.key = key, .buf = buf2, .dataLength = data2.size()};
  auto wr2 = table_->write(std::span<WriteRequest>(&w2, 1), 0);
  ASSERT_OK(wr2[0]);

  // Read back — should get data2.
  std::vector<uint8_t> readData(32, 0);
  auto readBuf = makeBuf(readData.data(), readData.size());
  ReadRequest rreq{.key = key, .buf = readBuf, .dataLength = readData.size()};
  auto rr = table_->read(std::span<ReadRequest>(&rreq, 1), ReadOptions::withTimeout(0));
  ASSERT_OK(rr[0]);
  ASSERT_EQ(rr[0]->dataLength, data2.size());
  ASSERT_EQ(readData, data2);
}

TEST_F(KvCacheLibInMemoryTest, BatchOperations) {
  BlobKey k1{.key = toKey("batch1"), .root = toKey("r")};
  BlobKey k2{.key = toKey("batch2"), .root = toKey("r")};

  std::vector<uint8_t> d1(8, 0xAA);
  std::vector<uint8_t> d2(8, 0xBB);
  auto b1 = makeBuf(d1.data(), d1.size());
  auto b2 = makeBuf(d2.data(), d2.size());

  // Batch write.
  std::vector<WriteRequest> wreqs = {
      {.key = k1, .buf = b1, .dataLength = d1.size()},
      {.key = k2, .buf = b2, .dataLength = d2.size()},
  };
  auto wr = table_->write(wreqs, 0);
  ASSERT_EQ(wr.size(), 2u);
  ASSERT_OK(wr[0]);
  ASSERT_OK(wr[1]);

  // Batch read.
  std::vector<uint8_t> r1(8, 0), r2(8, 0);
  auto rb1 = makeBuf(r1.data(), r1.size());
  auto rb2 = makeBuf(r2.data(), r2.size());
  std::vector<ReadRequest> rreqs = {
      {.key = k1, .buf = rb1, .dataLength = r1.size()},
      {.key = k2, .buf = rb2, .dataLength = r2.size()},
  };
  auto rr = table_->read(rreqs, ReadOptions::withTimeout(0));
  ASSERT_EQ(rr.size(), 2u);
  ASSERT_OK(rr[0]);
  ASSERT_OK(rr[1]);
  ASSERT_EQ(r1, d1);
  ASSERT_EQ(r2, d2);

  // Batch remove.
  std::vector<BlobKey> keys = {k1, k2};
  auto rm = table_->remove(keys, 0);
  ASSERT_EQ(rm.size(), 2u);
  ASSERT_OK(rm[0]);
  ASSERT_OK(rm[1]);
}

TEST_F(KvCacheLibInMemoryTest, BatchReadPreservesOrderAcrossMiss) {
  BlobKey first{.key = toKey("first"), .root = toKey("r")};
  BlobKey missing{.key = toKey("missing"), .root = toKey("r")};
  BlobKey last{.key = toKey("last"), .root = toKey("r")};
  std::vector<uint8_t> a(8, 0xAA), b(16, 0xBB);
  std::vector<WriteRequest> writes = {
      {.key = first, .buf = makeBuf(a.data(), a.size()), .dataLength = a.size()},
      {.key = last, .buf = makeBuf(b.data(), b.size()), .dataLength = b.size()},
  };
  auto written = table_->write(writes, 0);
  ASSERT_EQ(written.size(), 2u);
  ASSERT_OK(written[0]);
  ASSERT_OK(written[1]);

  // The miss has a result slot but no copy task. The next hit must still populate slot 2.
  std::vector<uint8_t> outA(a.size()), outMissing(16, 0xCC), outB(b.size());
  std::vector<ReadRequest> reads = {
      {.key = first, .buf = makeBuf(outA.data(), outA.size()), .dataLength = outA.size()},
      {.key = missing, .buf = makeBuf(outMissing.data(), outMissing.size()), .dataLength = outMissing.size()},
      {.key = last, .buf = makeBuf(outB.data(), outB.size()), .dataLength = outB.size()},
  };
  auto results = table_->read(reads, ReadOptions::withTimeout(0));
  ASSERT_EQ(results.size(), 3u);
  ASSERT_OK(results[0]);
  ASSERT_ERROR(results[1], StorageClientCode::kChunkNotFound);
  ASSERT_OK(results[2]);
  EXPECT_EQ(results[0]->dataLength, a.size());
  EXPECT_EQ(results[2]->dataLength, b.size());
  EXPECT_EQ(outA, a);
  EXPECT_EQ(outMissing, std::vector<uint8_t>(16, 0xCC));
  EXPECT_EQ(outB, b);
}

TEST_F(KvCacheLibInMemoryTest, ParentKey) {
  BlobKey parent{.key = toKey("parent"), .root = toKey("root")};
  BlobKey child{.key = toKey("child"), .root = toKey("root")};

  std::vector<uint8_t> data(16, 0x42);
  auto buf = makeBuf(data.data(), data.size());

  // Write parent.
  WriteRequest wp{.key = parent, .buf = buf, .dataLength = data.size()};
  auto wpResult = table_->write(std::span<WriteRequest>(&wp, 1), 0);
  ASSERT_OK(wpResult[0]);

  // Write child with parentKey.
  WriteRequest wc{.key = child, .buf = buf, .dataLength = data.size(), .parentKey = parent};
  auto wcResult = table_->write(std::span<WriteRequest>(&wc, 1), 0);
  ASSERT_OK(wcResult[0]);

  // Check child metadata has parentKey.
  auto check = table_->check(std::span<const BlobKey>(&child, 1), 0);
  ASSERT_OK(check[0]);
  ASSERT_TRUE(check[0]->meta.parentKey.has_value());
  // parentKey is stored as the raw 16 bytes of parent.key
  auto expectedParentKey = std::string(reinterpret_cast<const char *>(parent.key.data()), parent.key.size());
  ASSERT_EQ(*check[0]->meta.parentKey, expectedParentKey);
}

TEST_F(KvCacheLibInMemoryTest, TablesAreIsolated) {
  BlobKey key{.key = toKey("blob"), .root = toKey("root")};
  std::vector<uint8_t> data(16, 0x42);
  WriteRequest wreq{.key = key, .buf = makeBuf(data.data(), data.size()), .dataLength = data.size()};
  auto written = table_->write(std::span<WriteRequest>(&wreq, 1), 0);
  ASSERT_OK(written[0]);

  // Another handle of the same table sees the blob; another table does not.
  auto same = client_->open_table("test_table");
  ASSERT_TRUE(same);
  EXPECT_EQ((*same)->name(), "test_table");
  auto sameCheck = (*same)->check(std::span<const BlobKey>(&key, 1), 0);
  ASSERT_OK(sameCheck[0]);

  auto other = client_->open_table("other_table");
  ASSERT_TRUE(other);
  auto otherCheck = (*other)->check(std::span<const BlobKey>(&key, 1), 0);
  ASSERT_FALSE(otherCheck[0]);
  EXPECT_EQ(otherCheck[0].error().code(), static_cast<int32_t>(StorageClientCode::kChunkNotFound));
}

TEST_F(KvCacheLibInMemoryTest, TableIoFailsAfterShutdown) {
  BlobKey key{.key = toKey("blob"), .root = toKey("root")};
  client_->shutdown();
  auto check = table_->check(std::span<const BlobKey>(&key, 1), 0);
  ASSERT_FALSE(check[0]);
  EXPECT_EQ(check[0].error().code(), static_cast<int32_t>(StorageClientCode::kNotInitialized));

  // Tables keep the client alive, so dropping the caller's reference changes nothing.
  client_.reset();
  EXPECT_FALSE(table_->remove(std::span<const BlobKey>(&key, 1), 0)[0].isOK());
}

TEST_F(KvCacheLibInMemoryTest, ReadOptionsModes) {
  BlobKey key{.key = toKey("opt_blob"), .root = toKey("opt_root")};
  std::vector<uint8_t> writeData(64, 0xAB);
  WriteRequest wreq{.key = key, .buf = makeBuf(writeData.data(), writeData.size()), .dataLength = writeData.size()};
  auto written = table_->write(std::span<WriteRequest>(&wreq, 1), 0);
  ASSERT_EQ(written.size(), 1u);
  ASSERT_OK(written[0]);

  std::vector<uint8_t> readData(writeData.size(), 0);
  ReadRequest rreq{.key = key, .buf = makeBuf(readData.data(), readData.size()), .dataLength = readData.size()};

  // ReadOptions::withTimeout().
  auto normalRes = table_->read(std::span<ReadRequest>(&rreq, 1), ReadOptions::withTimeout(1000));
  ASSERT_EQ(normalRes.size(), 1u);
  ASSERT_OK(normalRes[0]);
  EXPECT_EQ(readData, writeData);

  // ReadOptions::withoutTouch().
  std::fill(readData.begin(), readData.end(), 0);
  auto withoutTouchRes = table_->read(std::span<ReadRequest>(&rreq, 1), ReadOptions::withoutTouch(1000));
  ASSERT_EQ(withoutTouchRes.size(), 1u);
  ASSERT_OK(withoutTouchRes[0]);
  EXPECT_EQ(readData, writeData);
}

}  // namespace
}  // namespace hf3fs::kvcache::lib
