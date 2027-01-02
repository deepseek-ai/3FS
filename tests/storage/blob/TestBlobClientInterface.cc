#include <algorithm>
#include <atomic>
#include <boost/core/ignore_unused.hpp>
#include <chrono>
#include <cstdint>
#include <folly/Random.h>
#include <folly/ScopeGuard.h>
#include <folly/container/Enumerate.h>
#include <folly/executors/CPUThreadPoolExecutor.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/GtestHelpers.h>
#include <folly/experimental/coro/Sleep.h>
#include <folly/logging/xlog.h>
#include <future>
#include <gtest/gtest.h>
#include <memory>
#include <numeric>
#include <optional>
#include <random>
#include <thread>
#include <vector>

#include "client/blob_kv/BlobKVTypes.h"
#include "client/blobdir/BlobDirectory.h"
#include "client/blobdir/PutSession.h"
#include "client/fs/Client.h"
#include "client/storage/StorageClient.h"
#include "client/storage/StorageClientImpl.h"
#include "client/storage/StorageClientTxn.h"
#include "client/storage/blob/Blob.h"
#include "client/storage/blob/ErasureCode.h"
#include "client/storage/blob/RotationShuffle.h"
#include "client/storage/blob/StorageClientBlobImpl.h"
#include "common/app/NodeId.h"
#include "common/serde/Serde.h"
#include "common/utils/Coroutine.h"
#include "common/utils/FaultInjection.h"
#include "common/utils/Result.h"
#include "common/utils/StatusCode.h"
#include "common/utils/UtcTime.h"
#include "erasure_coding/IErasureCode.h"
#include "fbs/mgmtd/ChainTable.h"
#include "fbs/mgmtd/MgmtdTypes.h"
#include "fbs/storage/Common.h"
#include "fmt/core.h"
#include "fmt/format.h"
#include "fuse/FuseConfig.h"
#include "tests/GtestHelpers.h"
#include "tests/blobdir/Helpers.h"
#include "tests/lib/Cluster.h"

#define STACK_TRACE "\n" << folly::symbolizer::getStackTraceStr()

#undef ASSERT_OK

#define ASSERT_OK(code_to_run)                                         \
  do {                                                                 \
    auto &&_status = code_to_run;                                      \
    ASSERT_TRUE(_status) << _status.error().describe() << STACK_TRACE; \
  } while (0)

DEFINE_uint32(num_blobs, 4, "numblobs");

#ifndef NDEBUG
namespace hf3fs::storage::client::blob {
extern bool EncodeTest_suppressChecksumMismatchDFatal;
}
#endif
namespace hf3fs::testing {

namespace {

void generateRandomData(std::vector<uint8_t> &buf, size_t offset, size_t length) {
  if (length == 0) return;
  if (buf.size() < offset + length) buf.resize(offset + length);
  for (size_t idx = 0; idx < length; idx++) {
    buf[offset + idx] = folly::Random::rand32();
  }
}

void verifyDataEquality(const std::vector<uint8_t> &expected,
                        const std::vector<uint8_t> &actual,
                        size_t offset,
                        size_t length) {
  for (size_t i = 0; i < length; ++i) {
    ASSERT_EQ(expected[offset + i], actual[i]) << "Data mismatch at position " << i << STACK_TRACE;
  }
}

void verifyRead(storage::client::blob::StorageClientBlobImpl *blobClient,
                flat::ChainId chainId,
                storage::ChunkId blobId,
                const std::vector<uint8_t> &blobData) {
  // Full read EC blob
  auto maxSize = std::max((size_t)(blobData.size() * 1.5), (size_t)64 << 10);
  size_t numReads = 5;

  std::vector<uint8_t> datas(maxSize * 5 + 1, 1);
  auto regRead = blobClient->registerIOBuffer(datas.data(), datas.size());
  storage::client::IOBuffer buffer = std::move(*regRead);
  auto readIO = blobClient->createReadIO(chainId, blobId, 0 /*offset*/, datas.size() /*length*/, datas.data(), &buffer);

  FAULT_INJECTION_SET(5, 2);
  folly::coro::blockingWait(blobClient->read(readIO, {}, {}));
  ASSERT_OK(readIO.result.lengthInfo);
  ASSERT_EQ(blobData.size(), *readIO.result.lengthInfo) << STACK_TRACE;
  verifyDataEquality(blobData, datas, 0, blobData.size());

  // Random partial reads
  std::vector<storage::client::ReadIO> reads;
  std::vector<size_t> offsets;
  std::vector<size_t> expectedLengths;
  for (size_t i = 0; i < numReads; i++) {  // Test 5 random partial reads
    size_t offset = folly::Random::rand32(0, maxSize);
    size_t length = folly::Random::rand32(offset, maxSize) - offset;
    size_t expectedLength = std::min(length, blobData.size() > offset ? blobData.size() - offset : 0);

    offsets.push_back(offset);
    expectedLengths.push_back(expectedLength);
    reads.push_back(blobClient->createReadIO(chainId, blobId, offset, length, datas.data() + i * maxSize, &buffer));
  }
  // read zero length
  reads.push_back(blobClient->createReadIO(chainId, blobId, 0, 0, datas.data() + datas.size() - 1, &buffer));

  FAULT_INJECTION_SET(5, 2);
  folly::coro::blockingWait(blobClient->batchRead({reads.begin(), reads.end()}, {}));

  for (size_t i = 0; i < numReads; i++) {
    auto &read = reads[i];
    auto offset = offsets[i];
    auto expectedLength = expectedLengths[i];
    ASSERT_OK(read.result.lengthInfo);
    ASSERT_EQ(expectedLength, *read.result.lengthInfo) << STACK_TRACE;
    verifyDataEquality(blobData,
                       std::vector<uint8_t>(datas.data() + i * maxSize, datas.data() + (i + 1) * maxSize),
                       offset,
                       expectedLength);
  }
  ASSERT_OK(reads.back().result.lengthInfo);

  // Small inline reads (no IOBuffer): the payload is copied into the plain destination.
  // Prefix and tail ranges, the way BlobDirectory reads 64-byte footers.
  if (!blobData.empty()) {
    size_t headLen = std::min<size_t>(4096, blobData.size());
    std::vector<uint8_t> headBuf(headLen, 0);
    auto headRead = blobClient->createReadIO(chainId, blobId, 0, headLen, headBuf.data(), nullptr /*buffer*/);
    FAULT_INJECTION_SET(5, 2);
    folly::coro::blockingWait(blobClient->read(headRead, {}, {}));
    ASSERT_OK(headRead.result.lengthInfo);
    ASSERT_EQ(headLen, *headRead.result.lengthInfo) << STACK_TRACE;
    verifyDataEquality(blobData, headBuf, 0, headLen);

    size_t tailLen = std::min<size_t>(64, blobData.size());
    size_t tailOffset = blobData.size() - tailLen;
    std::vector<uint8_t> tailBuf(tailLen, 0);
    auto tailRead = blobClient->createReadIO(chainId, blobId, tailOffset, tailLen, tailBuf.data(), nullptr /*buffer*/);
    FAULT_INJECTION_SET(5, 2);
    folly::coro::blockingWait(blobClient->read(tailRead, {}, {}));
    ASSERT_OK(tailRead.result.lengthInfo);
    ASSERT_EQ(tailLen, *tailRead.result.lengthInfo) << STACK_TRACE;
    verifyDataEquality(blobData, tailBuf, tailOffset, tailLen);
  }
}

void truncate(storage::client::blob::StorageClientBlobImpl *blobClient,
              flat::ChainId chainId,
              storage::ChunkId blobId,
              size_t length,
              size_t chunkSize) {
  FAULT_INJECTION_SET(5, 2);
  auto truncate = blobClient->createTruncateOp(chainId, blobId, length, chunkSize);
  folly::coro::blockingWait(blobClient->truncateChunks({&truncate, 1}, {}));
  ASSERT_TRUE(truncate.status()) << truncate.status().describe();
}

enum {
  WRITE_NO_SPLIT = 1,
  WRITE_NO_FAULT_INJECTION = 2,
};

void write(storage::client::StorageClient *blobClient,
           flat::ChainId chainId,
           storage::ChunkId blobId,
           size_t offset,
           std::span<uint8_t> data,
           size_t chunkSize,
           int flags = 0,
           std::optional<storage::client::blob::EncodeTest> testAction = std::nullopt) {
  boost::ignore_unused(testAction);
  auto regRes = blobClient->registerIOBuffer(&data[0], data.size());
  auto blobBuf = std::move(*regRes);
  if (folly::Random::oneIn(10) && !(flags & WRITE_NO_SPLIT)) {
    // split write to 2 IO
    auto mid = folly::Random::rand32(0, data.size());
    auto writes = std::vector<storage::client::WriteIO>();
    writes.push_back(blobClient->createWriteIO(chainId,
                                               blobId,
                                               offset /*offset*/,
                                               mid /*length*/,
                                               chunkSize /*chunkSize*/,
                                               &data[0],
                                               &blobBuf));
    writes.push_back(blobClient->createWriteIO(chainId,
                                               blobId,
                                               offset + mid /*offset*/,
                                               data.size() - mid /*length*/,
                                               chunkSize /*chunkSize*/,
                                               &data[0] + mid,
                                               &blobBuf));
    auto opts = storage::client::WriteOptions();
    opts.set_enableChecksum(true);
#ifndef NDEBUG
    ASSERT_EQ(testAction, std::nullopt);
#endif
    FAULT_INJECTION_SET(5, flags & WRITE_NO_FAULT_INJECTION ? 0 : 2);
    folly::coro::blockingWait(blobClient->batchWrite({writes.begin(), writes.end()}, {}, opts));
    ASSERT_OK(writes[0].result.lengthInfo);
    ASSERT_OK(writes[1].result.lengthInfo);
    ASSERT_EQ(*writes[0].result.lengthInfo, mid) << STACK_TRACE;
    ASSERT_EQ(*writes[1].result.lengthInfo, data.size() - mid) << STACK_TRACE;
  } else {
    // write in 1 IO
    auto writeIO = blobClient->createWriteIO(chainId,
                                             blobId,
                                             offset /*offset*/,
                                             data.size() /*length*/,
                                             chunkSize /*chunkSize*/,
                                             &data[0],
                                             &blobBuf);
    auto opts = storage::client::WriteOptions();
    opts.set_enableChecksum(true);
#ifndef NDEBUG
    if (testAction) {
      writeIO.testAction = *testAction;
      opts.retry().set_max_retry_time(150_s);
    }
#endif
    FAULT_INJECTION_SET(5, flags & WRITE_NO_FAULT_INJECTION ? 0 : 2);
    folly::coro::blockingWait(blobClient->write(writeIO, {}, opts));
    ASSERT_OK(writeIO.result.lengthInfo);
    ASSERT_EQ(data.size(), *writeIO.result.lengthInfo) << STACK_TRACE;
  }
}

// Write with put semantics: the blob content becomes zeros[0, offset) + data, any old
// content is discarded (the blob may shrink). Never splits the IO — splitting a put
// would change its semantics. `data` may be an empty span (put an empty blob), in which
// case it must still point into valid memory.
void putWrite(storage::client::StorageClient *blobClient,
              flat::ChainId chainId,
              storage::ChunkId blobId,
              size_t offset,
              std::span<uint8_t> data,
              size_t chunkSize,
              int flags = 0) {
  auto regRes = blobClient->registerIOBuffer(data.data(), std::max<size_t>(data.size(), 1));
  auto blobBuf = std::move(*regRes);
  auto writeIO = blobClient->createWriteIO(chainId,
                                           blobId,
                                           offset /*offset*/,
                                           data.size() /*length*/,
                                           chunkSize /*chunkSize*/,
                                           data.data(),
                                           &blobBuf,
                                           storage::UpdateFlags::PutChunk,
                                           "" /*expectedTag*/,
                                           "" /*desiredTag*/);
  auto opts = storage::client::WriteOptions();
  opts.set_enableChecksum(true);
  FAULT_INJECTION_SET(5, flags & WRITE_NO_FAULT_INJECTION ? 0 : 2);
  folly::coro::blockingWait(blobClient->write(writeIO, {}, opts));
  ASSERT_OK(writeIO.result.lengthInfo);
  ASSERT_EQ(data.size(), *writeIO.result.lengthInfo) << STACK_TRACE;
}

// Write with create semantics (FailIfExists): succeeds only if the blob does not exist,
// otherwise fails with kBlobAlreadyExists. Returns the write result so callers can assert
// either outcome. `extraFlags` lets tests combine create with put semantics.
Result<uint32_t> createWrite(storage::client::StorageClient *blobClient,
                             flat::ChainId chainId,
                             storage::ChunkId blobId,
                             size_t offset,
                             std::span<uint8_t> data,
                             size_t chunkSize,
                             int flags = 0,
                             storage::UpdateFlags extraFlags = storage::UpdateFlags{}) {
  auto regRes = blobClient->registerIOBuffer(data.data(), std::max<size_t>(data.size(), 1));
  auto blobBuf = std::move(*regRes);
  auto writeIO = blobClient->createWriteIO(chainId,
                                           blobId,
                                           offset /*offset*/,
                                           data.size() /*length*/,
                                           chunkSize /*chunkSize*/,
                                           data.data(),
                                           &blobBuf,
                                           storage::UpdateFlags::FailIfExists | extraFlags,
                                           "" /*expectedTag*/,
                                           "" /*desiredTag*/);
  auto opts = storage::client::WriteOptions();
  opts.set_enableChecksum(true);
  FAULT_INJECTION_SET(5, flags & WRITE_NO_FAULT_INJECTION ? 0 : 2);
  folly::coro::blockingWait(blobClient->write(writeIO, {}, opts));
  return writeIO.result.lengthInfo;
}

// Overwrite an existing EC fragment chunk with `newData`, tagging it with `desiredTag` so
// its etag matches the blob meta's while its content (and thus the stored fragment
// checksum) differs. Used to corrupt a data fragment's checksum in isolation: with the etag
// still aligned to the meta, checkBlobs reaches the CRC combine step instead of stopping at
// an etag mismatch.
void overwriteFragment(storage::client::StorageClient *client,
                       flat::ChainId chainId,
                       storage::ChunkId fragmentChunkId,
                       std::span<uint8_t> newData,
                       const storage::ETag &desiredTag) {
  auto reg = client->registerIOBuffer(newData.data(), newData.size());
  auto buf = std::move(*reg);
  auto writeIO = client->createWriteIO(chainId,
                                       fragmentChunkId,
                                       0 /*offset*/,
                                       newData.size() /*length*/,
                                       newData.size() /*chunkSize*/,
                                       newData.data(),
                                       &buf,
                                       storage::UpdateFlags{},
                                       "" /*expectedTag*/,
                                       desiredTag);
  auto opts = storage::client::WriteOptions();
  opts.set_enableChecksum(true);
  FAULT_INJECTION_SET(5, 0);
  folly::coro::blockingWait(client->batchWrite({&writeIO, 1}, {}, opts));
  ASSERT_OK(writeIO.result.lengthInfo);
  ASSERT_EQ(newData.size(), *writeIO.result.lengthInfo) << STACK_TRACE;
}

// Fetch the BlobMeta of a single EC blob via listBlobs.
void getBlobMeta(storage::client::blob::StorageClientBlobImpl *blobClient,
                 flat::ChainId chainId,
                 storage::ChunkId blobId,
                 storage::client::blob::BlobMeta &out) {
  auto range = storage::client::blob::blobIdRange();
  auto list = folly::coro::blockingWait(blobClient->listBlobs(chainId, range.first, range.second, 1000));
  ASSERT_OK(list);
  for (auto &blob : list->blobs) {
    if (blob.blobId == blobId) {
      ASSERT_TRUE(blob.blobMeta.has_value()) << fmt::format("blob {} has no meta", blobId) << STACK_TRACE;
      out = *blob.blobMeta;
      return;
    }
  }
  FAIL() << fmt::format("blob {} not found in listBlobs", blobId) << STACK_TRACE;
}

[[nodiscard]] Result<Void> encode(storage::client::blob::StorageClientBlobImpl *blobClient,
                                  flat::ChainId chainId,
                                  storage::ChunkId blobId,
                                  size_t blobSize,
                                  storage::client::blob::EncodingArgs &encodingArgs,
                                  flat::ChainTableId ecTableId,
                                  flat::ChainTableVersion ecTableVersion,
                                  std::optional<storage::client::blob::EncodeTest> testAction = std::nullopt) {
  boost::ignore_unused(testAction);
  size_t bufsize = ALIGN_UPPER(blobSize, encodingArgs.dataFragments) / encodingArgs.dataFragments *
                   (encodingArgs.dataFragments + encodingArgs.parityFragments);
  std::vector<uint8_t> encodeData(bufsize, 2);
  auto regEncodeRes = blobClient->registerIOBuffer(&encodeData[0], encodeData.size());
  auto encodeBuf = std::move(*regEncodeRes);
  auto encodeIO = blobClient->createEncodeIO(chainId,
                                             blobId,
                                             &encodeData[0],
                                             encodeData.size(),
                                             &encodeBuf,
                                             encodingArgs,
                                             ecTableId,
                                             ecTableVersion,
                                             folly::Random::rand32(0, 10));
#ifndef NDEBUG
  if (testAction) {
    encodeIO.testAction = *testAction;
  }
#endif
  FAULT_INJECTION_SET(5, 2);
  folly::coro::blockingWait(blobClient->batchEncode({&encodeIO, 1}, {}));
  if (encodeIO.status()) {
    return Void{};
  } else {
    return makeError(encodeIO.status());
  }
}

[[nodiscard]] Result<Void> reconstruct(storage::client::blob::StorageClientBlobImpl *blobClient,
                                       flat::ChainId chainId,
                                       storage::ChunkId blobId,
                                       storage::client::blob::BlobMeta blobMeta,
                                       size_t blobSize,
                                       storage::client::blob::EncodingArgs &encodingArgs,
                                       flat::ChainId origChainId,
                                       flat::ChainId targetChainId) {
  size_t bufsize = ALIGN_UPPER(blobSize, encodingArgs.dataFragments) / encodingArgs.dataFragments *
                   (encodingArgs.dataFragments + encodingArgs.parityFragments);
  std::vector<uint8_t> data(bufsize, 1);
  auto regRes = blobClient->registerIOBuffer(&data[0], data.size());
  auto buf = std::move(*regRes);
  auto reconstructIO =
      blobClient
          ->createReconstructIO(chainId, blobId, blobMeta, origChainId, targetChainId, data.data(), data.size(), &buf);

  auto options = storage::client::txn::TransactionOptions();
  options.read().set_enableChecksum(true);
  options.write().set_enableChecksum(true);
  FAULT_INJECTION_SET(5, 2);
  folly::coro::blockingWait(blobClient->batchReconstruct({&reconstructIO, 1}, flat::UserInfo{}, options));
  auto status = reconstructIO.status();
  if (status)
    return Void{};
  else
    return makeError(status);
}

const storage::ChunkIdRange dataChunkRange =
    storage::ChunkIdRange{storage::ChunkId(0, 0), storage::ChunkId(std::string(1, 0) + std::string(7, 0xff)), 1000};

std::vector<storage::ChunkId> listChunks(storage::client::StorageClient *blobClient,
                                         storage::client::ListChunksOp listOp,
                                         bool raw = false) {
  std::vector<storage::ChunkId> chunkids;
  while (true) {
    const_cast<storage::ChunkIdRange *>(&listOp.range)->maxNumChunkIdsToProcess = folly::Random::rand32(1, 10);
    if (!raw) {
      FAULT_INJECTION_SET(5, 2);
      folly::coro::blockingWait(blobClient->listChunks({&listOp, 1}, {}));
    } else {
      folly::coro::blockingWait(
          dynamic_cast<storage::client::blob::StorageClientBlobImpl *>(blobClient)->listRawChunks({&listOp, 1}, {}));
    }
    EXPECT_TRUE(listOp.status()) << fmt::format("{}", listOp.status());
    for (auto &chunk : listOp.result.chunkMetaVec) {
      if (!chunkids.empty() && !listOp.timestampRange) {
        EXPECT_LT(chunk.chunkId.data(), chunkids.back().data());
      }
      chunkids.push_back(chunk.chunkId);
    }
    if (!listOp.result.moreChunksInRange) break;
    if (!listOp.timestampRange) {
      const_cast<storage::ChunkIdRange *>(&listOp.range)->end = chunkids.back();
    } else {
      const_cast<std::optional<storage::TimestampRange> *>(&listOp.timestampRange)->value() =
          *listOp.nextTimestampRange;
    }
    listOp.resetResult();
  }

  std::sort(chunkids.begin(), chunkids.end(), [](auto &a, auto &b) { return a.data() < b.data(); });
  return chunkids;
}

// Lists all blobs on a chain via the bypass-txn listChunks path, paginating like listChunks() above.
// Fault injection is driven at the storage-client layer through ReadOptions debug flags, so the
// injected transient errors are retried by batchMultiListChunks itself and each call still succeeds
// (no caller-side retry needed) -- this exercises the real retry path the bypass design relies on.
std::vector<storage::ChunkId> listChunksBypass(storage::client::blob::StorageClientBlobImpl *blobClient,
                                               flat::ChainId chainId,
                                               const storage::client::ReadOptions &options) {
  std::vector<storage::ChunkId> chunkids;
  auto end = dataChunkRange.end;
  while (true) {
    auto listOp = blobClient->createListChunksOp(chainId, dataChunkRange.begin, end, folly::Random::rand32(1, 10));
    folly::coro::blockingWait(blobClient->listChunks({&listOp, 1}, {}, options));
    EXPECT_TRUE(listOp.status()) << fmt::format("{}", listOp.status());
    for (auto &chunk : listOp.result.chunkMetaVec) {
      if (!chunkids.empty()) {
        EXPECT_LT(chunk.chunkId.data(), chunkids.back().data());
      }
      chunkids.push_back(chunk.chunkId);
    }
    if (!listOp.result.moreChunksInRange) break;
    end = chunkids.back();
  }
  std::sort(chunkids.begin(), chunkids.end(), [](auto &a, auto &b) { return a.data() < b.data(); });
  return chunkids;
}

}  // namespace

class BlobClientTestBase : public ::testing::Test {
 protected:
  BlobClientTestBase(uint32_t cr = 2, uint32_t n = 0, uint32_t k = 0)
      : crServers_{cr} {
    if (!n || !k) {
      if (folly::Random::oneIn(2)) {
        n = 3;
        k = 2;
      } else {
        n = 2;
        k = 2;
      }
    }
    ecData_ = n;
    ecParity_ = k;
    ecServers_ = n + k;
  }

  void SetUp() override {
    clusterConfig_.set_num_storage_servers(crServers_ + ecServers_);
    clusterConfig_.set_num_disks_per_server(1);
    clusterConfig_.set_disable_meta(true);

    cluster_ = std::make_unique<Cluster>(clusterConfig_);
    ASSERT_OK(cluster_->start());
    ASSERT_TRUE(cluster_->waitStorageNodeStatus(cluster_->nodeIds())) << STACK_TRACE;

    crTableId_ = flat::ChainTableId(kChainTableId);
    ecTableId_ = flat::ChainTableId(kChainTableId + 1);
    rcTableId_ = flat::ChainTableId(kChainTableId + 2);  // chain table of standby targets for recovery

    ASSERT_OK(cluster_->createTargetsAndChainTable(crTableId_,
                                                   2 /*num_targets_per_disk*/,
                                                   2 /*num_targets_per_chain*/,
                                                   {0, crServers_}));
    ASSERT_OK(cluster_->createTargetsAndChainTable(ecTableId_,
                                                   1 /*num_targets_per_disk*/,
                                                   1 /*num_targets_per_chain*/,
                                                   {crServers_, crServers_ + ecServers_}));

    ASSERT_OK(
        cluster_->createTargetsAndChainTable(rcTableId_, 1 /*num_targets_per_disk*/, 1 /*num_targets_per_chain*/));
    ASSERT_TRUE(cluster_->waitStorageTargetStatus(cluster_->targetIds())) << STACK_TRACE;

    crChains_ = cluster_->chainIds(crTableId_);
    ecChains_ = cluster_->chainIds(ecTableId_);
    rcChains_ = cluster_->chainIds(rcTableId_);

    ASSERT_OK(cluster_->createCrEcMapping(crTableId_, ecTableId_, crChains_.size(), ecData_, ecParity_));

    client_ = cluster_->createFsClient();

    auto mgmtdClient = client_->mgmtd_client();
    blobClient_ = std::dynamic_pointer_cast<storage::client::blob::StorageClientBlobImpl>(
        storage::client::StorageClient::create(ClientId::random(), blobClientConfig_, *mgmtdClient, &exec_));
  }

  void TearDown() override {
    if (blobClient_) {
      blobClient_->stop();
    }
    if (client_) {
      client_->stop();
    }
    if (cluster_) {
      cluster_->stop();
    }
  }

  erasure_coding::EncodingArgs getEncodingArgs() const {
    return {.encodingType = erasure_coding::EncodingType::ISA_L_RS_CAUCHY,
            .dataFragments = ecData_,
            .parityFragments = ecParity_};
  }

  void stopStorage(flat::ChainId chain) {
    XLOGF(WARN, "TEST stop servers at chain {}", chain);
    for (auto node : cluster_->chainNodes(chain)) {
      stopStorage(node);
    }
  }

  void restartStorage(flat::ChainId chain) {
    XLOGF(WARN, "TEST restart servers at chain {}", chain);
    for (auto node : cluster_->chainNodes(chain)) {
      restartStorage(node);
    }
  }

  void stopStorage(uint32_t idx) { stopStorage(cluster_->nodeIds()[idx]); }

  void restartStorage(uint32_t idx) { restartStorage(cluster_->nodeIds()[idx]); }

  void stopStorage(flat::NodeId node) {
    XLOGF(WARN, "TEST stop server {}", node);
    ASSERT_TRUE(cluster_->stopStorage(node)) << STACK_TRACE;
    ASSERT_TRUE(cluster_->waitStorageNodeStatus({node}, flat::NodeStatus::HEARTBEAT_FAILED)) << STACK_TRACE;
    // ASSERT_OK(folly::coro::blockingWait(blobClient_->getMgmtdClient().refreshRoutingInfo(true)));
  }

  void restartStorage(flat::NodeId node) {
    XLOGF(WARN, "TEST restart server {}", node);
    ASSERT_TRUE(cluster_->restartStorage(node)) << STACK_TRACE;
    ASSERT_TRUE(cluster_->waitStorageNodeStatus({node})) << STACK_TRACE;
    ASSERT_TRUE(cluster_->waitStorageTargetStatus(cluster_->nodeTargets(node))) << STACK_TRACE;
    ASSERT_OK(folly::coro::blockingWait(blobClient_->getMgmtdClient().refreshRoutingInfo(true)));
  }

  ClusterConfig clusterConfig_;
  storage::client::StorageClient::Config blobClientConfig_ = []() {
    storage::client::StorageClient::Config blobClientConfig;
    blobClientConfig.set_implementation_type(storage::client::StorageClient::ImplementationType::Blob);
    blobClientConfig.set_fault_injection_ec_read(true);
    blobClientConfig.retry().set_init_wait_time(1_s);
    blobClientConfig.retry().set_max_wait_time(1_s);
    blobClientConfig.set_direct_write_ec(true);
    blobClientConfig.set_direct_wirte_ec_threshould(1);
    // The default is on; keep the base tests on the transaction read path so it does not
    // lose regression coverage. BlobClientFastReadTest turns the fast path back on.
    blobClientConfig.set_read_fast_path(false);
    return blobClientConfig;
  }();
  std::unique_ptr<Cluster> cluster_;
  flat::ChainTableId crTableId_;
  flat::ChainTableId ecTableId_;
  flat::ChainTableId rcTableId_;
  std::vector<flat::ChainId> crChains_;
  std::vector<flat::ChainId> ecChains_;
  std::vector<flat::ChainId> rcChains_;
  std::shared_ptr<client::fs::Client> client_;
  std::shared_ptr<storage::client::blob::StorageClientBlobImpl> blobClient_;
  uint32_t crServers_;
  uint32_t ecData_;
  uint32_t ecParity_;
  uint32_t ecServers_;
  folly::CPUThreadPoolExecutor exec_{1};
};

TEST_F(BlobClientTestBase, WriteEncodeAndReconstruct) {
  auto encodingArgs = getEncodingArgs();
  uint64_t crBlobSize = 2_MB;
  uint64_t numBlobs = FLAGS_num_blobs;

  // Generate random data for testing
  std::vector<std::vector<uint8_t>> testData;
  for (uint64_t i = 0; i < numBlobs; ++i) {
    auto buf = std::vector<uint8_t>();
    generateRandomData(buf, 0, folly::Random::rand32(1, crBlobSize));
    testData.push_back(buf);
  }

  for (const auto &[chainIdx, chainId] : folly::enumerate(crChains_)) {
    for (uint64_t blobIdx = 0; blobIdx < numBlobs; blobIdx++) {
      auto &blobData = testData[blobIdx];
      auto blobId = storage::ChunkId(chainIdx, blobIdx);

      write(blobClient_.get(), chainId, blobId, 0, blobData, crBlobSize);
      verifyRead(blobClient_.get(), chainId, blobId, blobData);

      ASSERT_OK(
          encode(blobClient_.get(), chainId, blobId, crBlobSize, encodingArgs, ecTableId_, flat::ChainTableVersion(1)));

      verifyRead(blobClient_.get(), chainId, blobId, blobData);

      // overwrite and read data
      if (folly::Random::oneIn(2)) {
        size_t offset = folly::Random::rand32(0, crBlobSize);
        size_t length = folly::Random::oneIn(5) ? 0 : folly::Random::rand32(offset, crBlobSize) - offset;
        generateRandomData(blobData, offset, length);
        write(blobClient_.get(), chainId, blobId, offset, {&blobData[offset], &blobData[offset + length]}, crBlobSize);
      } else {
        size_t length = folly::Random::oneIn(5) ? (uint32_t)0 : folly::Random::rand32(0, crBlobSize);
        blobData.resize(length, 0);
        truncate(blobClient_.get(), chainId, blobId, length, crBlobSize);
      }
      verifyRead(blobClient_.get(), chainId, blobId, blobData);
      ASSERT_OK(
          encode(blobClient_.get(), chainId, blobId, crBlobSize, encodingArgs, ecTableId_, flat::ChainTableVersion(1)));
      verifyRead(blobClient_.get(), chainId, blobId, blobData);
    }

    // list EC blobs
    auto listBlobs = blobClient_->createListECBlobs(chainId,
                                                    storage::ChunkId(chainIdx, 0),
                                                    storage::ChunkId(chainIdx, numBlobs),
                                                    numBlobs);
    folly::coro::blockingWait(blobClient_->listECBlobs({&listBlobs, 1}, {}));
    ASSERT_OK(listBlobs.result);
    ASSERT_EQ(numBlobs, listBlobs.result->blobs.size());

    for (const auto [idx, blob] : folly::enumerate(listBlobs.result->blobs)) {
      ASSERT_EQ(blob.blobMeta.totalFragments(), ecChains_.size());
      XLOGF(INFO, "chain: {} blob meta: {}", chainId, blob.blobMeta);

      // random stop two servers
      auto originChain = ecChains_[folly::Random::rand32(0, ecChains_.size())];
      stopStorage(originChain);

      // random stop another server
      auto randomChain = ecChains_[folly::Random::rand32(0, ecChains_.size())];
      if (randomChain != originChain) {
        stopStorage(randomChain);
      }

      auto targetChain = rcChains_[0];
      auto deleted = false;

      if (folly::Random::oneIn(2)) {
        // remove blob
        auto remove = blobClient_->createRemoveOp(chainId, blob.blobId, blob.blobId.incrementedAsBigEndian());
        auto result = folly::coro::blockingWait(blobClient_->removeChunks({&remove, 1}, {}));
        ASSERT_OK(result);
        deleted = true;
      }

      for (auto i = 0; i < 2; i++) {
        ASSERT_OK(reconstruct(blobClient_.get(),
                              chainId,
                              blob.blobId,
                              blob.blobMeta,
                              crBlobSize,
                              encodingArgs,
                              originChain,
                              targetChain));
      }

      // stop target server, reconstruct should fail
      if (idx == 0 && !deleted) {
        stopStorage(targetChain);
        ASSERT_FALSE(reconstruct(blobClient_.get(),
                                 chainId,
                                 blob.blobId,
                                 blob.blobMeta,
                                 crBlobSize,
                                 encodingArgs,
                                 originChain,
                                 targetChain));
        restartStorage(targetChain);
      }

      // restart all servers
      restartStorage(originChain);
      if (randomChain != originChain) {
        restartStorage(randomChain);
      }
    }
  }

  blobClient_->stop();
}

TEST_F(BlobClientTestBase, ReadWhenStorageFailed) {
  auto encodingArgs = getEncodingArgs();

  uint64_t crBlobSize = 2_MB;
  uint64_t numBlobs = FLAGS_num_blobs;

  // Generate random test data
  std::vector<std::vector<uint8_t>> testData;
  for (uint64_t i = 0; i < numBlobs; ++i) {
    auto buf = std::vector<uint8_t>();
    buf.reserve(buf.size());
    generateRandomData(buf, 0, folly::Random::rand32(1, crBlobSize));
    testData.push_back(buf);
  }

  for (const auto &[chainIdx, chainId] : folly::enumerate(crChains_)) {
    for (uint64_t blobIdx = 0; blobIdx < numBlobs; blobIdx++) {
      auto &blobData = testData[blobIdx];
      auto blobId = storage::ChunkId(chainIdx, blobIdx);
      write(blobClient_.get(), chainId, blobId, 0, blobData, crBlobSize);
      verifyRead(blobClient_.get(), chainId, blobId, blobData);

      ASSERT_OK(
          encode(blobClient_.get(), chainId, blobId, crBlobSize, encodingArgs, ecTableId_, flat::ChainTableVersion(1)));
      verifyRead(blobClient_.get(), chainId, blobId, blobData);

      // stop EC storage server
      auto ecChain = ecChains_[folly::Random::rand32(0, ecChains_.size())];
      stopStorage(ecChain);

      // stop another EC
      auto ecChain2 = ecChains_[folly::Random::rand32(0, ecChains_.size())];
      if (ecChain2 != ecChain) {
        stopStorage(ecChain2);
      }

      verifyRead(blobClient_.get(), chainId, blobId, blobData);

      // restart storage server
      restartStorage(ecChain);
      if (ecChain2 != ecChain) {
        restartStorage(ecChain2);
      }
      break;
    }
    break;
  }

  blobClient_->stop();
}

TEST_F(BlobClientTestBase, List) {
  auto encodingArgs = getEncodingArgs();

  uint64_t crBlobSize = 2_MB;
  uint64_t numBlobs = FLAGS_num_blobs;

  // Generate random test data
  std::vector<std::vector<uint8_t>> testData;
  for (uint64_t i = 0; i < numBlobs; ++i) {
    auto buf = std::vector<uint8_t>();
    buf.reserve(buf.size());
    generateRandomData(buf, 0, folly::Random::rand32(1, crBlobSize));
    testData.push_back(buf);
  }

  // test invalid args
  auto invalidList = blobClient_->createListChunksOp(crChains_[0],
                                                     storage::ChunkId(std::string(1, 0xf0)),
                                                     storage::ChunkId(std::string(1, 0xff)),
                                                     100);
  folly::coro::blockingWait(blobClient_->listChunks({&invalidList, 1}, {}));
  ASSERT_FALSE(invalidList.status());
  ASSERT_EQ(invalidList.statusCode(), StorageClientCode::kInvalidArg);

  for (const auto &[chainIdx, chainId] : folly::enumerate(crChains_)) {
    std::vector<storage::ChunkId> chunkids;
    for (uint64_t blobIdx = 0; blobIdx < numBlobs; blobIdx++) {
      auto &blobData = testData[blobIdx];
      auto blobId = storage::ChunkId(chainIdx, blobIdx);
      chunkids.push_back(blobId);
      write(blobClient_.get(), chainId, blobId, 0, blobData, crBlobSize);
    }

    {
      // list before write
      auto listall = listChunks(blobClient_.get(),
                                blobClient_->createListChunksOp(chainId, dataChunkRange.begin, dataChunkRange.end, 10));
      ASSERT_EQ(chunkids, listall);

      std::this_thread::sleep_for(100_ms);
      auto listcr = listChunks(blobClient_.get(),
                               blobClient_->createListCRChunksByTimestampOp(chainId, {UtcTime(), UtcTime::now()}, 100));
      ASSERT_EQ(chunkids, listcr);
    }

    // write
    std::vector<storage::ChunkId> crchunks;
    auto begin = UtcTime::now();
    for (uint64_t blobIdx = 0; blobIdx < numBlobs; blobIdx++) {
      auto blobId = storage::ChunkId(chainIdx, blobIdx);
      if (blobIdx % 2) {
        auto &blobData = testData[blobIdx];
        crchunks.push_back(blobId);
        write(blobClient_.get(), chainId, blobId, 0, blobData, crBlobSize);
      } else {
        ASSERT_OK(encode(blobClient_.get(),
                         chainId,
                         blobId,
                         crBlobSize,
                         encodingArgs,
                         ecTableId_,
                         flat::ChainTableVersion(1)));
      }
    }

    {
      // list after write
      std::this_thread::sleep_for(100_ms);
      auto listcr = listChunks(blobClient_.get(),
                               blobClient_->createListCRChunksByTimestampOp(chainId, {begin, UtcTime::now()}, 100));
      ASSERT_EQ(crchunks, listcr);
    }
  }

  blobClient_->stop();
}

// Exercises the bypass-txn listChunks path (the only chunk-id-range implementation): it lists the
// data and meta chunk ranges via a single atomic batchMultiListChunks RPC instead of a transaction.
// Writes a mix of CR and EC blobs and verifies the listing matches. Storage-client-layer fault
// injection is enabled so the underlying batchMultiListChunks retry path is exercised.
TEST_F(BlobClientTestBase, ListBypassTxn) {
  auto encodingArgs = getEncodingArgs();
  uint64_t crBlobSize = 2_MB;
  uint64_t numBlobs = FLAGS_num_blobs;

  // Inject transient client errors at the storage-client layer; batchMultiListChunks retries them.
  storage::client::ReadOptions listOptions;
  listOptions.debug().set_inject_random_client_error(true);

  std::vector<std::vector<uint8_t>> testData;
  for (uint64_t i = 0; i < numBlobs; ++i) {
    auto buf = std::vector<uint8_t>();
    generateRandomData(buf, 0, folly::Random::rand32(1, crBlobSize));
    testData.push_back(buf);
  }

  for (const auto &[chainIdx, chainId] : folly::enumerate(crChains_)) {
    // Write every blob as CR first, then encode the even-indexed ones to EC. The listing must
    // return all of them (CR data chunks + EC meta chunks combined).
    std::vector<storage::ChunkId> expected;
    for (uint64_t blobIdx = 0; blobIdx < numBlobs; blobIdx++) {
      auto blobId = storage::ChunkId(chainIdx, blobIdx);
      expected.push_back(blobId);
      write(blobClient_.get(), chainId, blobId, 0, testData[blobIdx], crBlobSize);
    }
    for (uint64_t blobIdx = 0; blobIdx < numBlobs; blobIdx += 2) {
      auto blobId = storage::ChunkId(chainIdx, blobIdx);
      ASSERT_OK(
          encode(blobClient_.get(), chainId, blobId, crBlobSize, encodingArgs, ecTableId_, flat::ChainTableVersion(1)));
    }

    std::sort(expected.begin(), expected.end(), [](auto &a, auto &b) { return a.data() < b.data(); });
    auto listed = listChunksBypass(blobClient_.get(), chainId, listOptions);
    ASSERT_EQ(expected, listed);
  }

  blobClient_->stop();
}

TEST_F(BlobClientTestBase, ListBlobKvTableRangeMergesCrAndEcBlobs) {
  blobClientConfig_.set_direct_write_ec(false);
  auto encodingArgs = getEncodingArgs();
  constexpr uint64_t blobSize = 2_MB;
  const auto table = Uuid::random();
  const auto otherTable = Uuid::random();
  const auto chainId = crChains_.front();

  auto makeId = [](const Uuid &owner, uint8_t value) {
    Uuid uuid;
    std::memset(uuid.data, value, sizeof(uuid.data));
    return blob_kv::makeBlobId(owner, uuid);
  };

  std::vector<uint8_t> data(64_KB, 0x5a);
  std::vector<storage::ChunkId> expected;
  for (uint8_t i = 1; i <= 4; ++i) {
    auto blobId = makeId(table, i);
    expected.push_back(blobId);
    write(blobClient_.get(), chainId, blobId, 0, data, blobSize);
    if (i % 2 == 0) {
      ASSERT_OK(
          encode(blobClient_.get(), chainId, blobId, blobSize, encodingArgs, ecTableId_, flat::ChainTableVersion(1)));
    }
  }
  write(blobClient_.get(), chainId, makeId(otherTable, 1), 0, data, blobSize);

  auto [begin, end] = blob_kv::blobIdRangeForTable(table);
  auto listed = listChunks(blobClient_.get(), blobClient_->createListChunksOp(chainId, begin, end, 100));
  std::sort(expected.begin(), expected.end(), [](const auto &a, const auto &b) { return a.data() < b.data(); });
  EXPECT_EQ(listed, expected);
  for (const auto &blobId : listed) {
    auto parsed = blob_kv::parseBlobKvBlobId(blobId);
    ASSERT_TRUE(parsed.hasValue()) << parsed.error().describe();
    EXPECT_EQ(parsed->table, table);
  }

  blobClient_->stop();
}

// One listChunks call must not mix timestamp-range and chunk-id-range ops: the whole batch is
// rejected with kInvalidArg and nothing is listed. A pure timestamp batch with multiple ops works.
TEST_F(BlobClientTestBase, ListRejectsMixedTimestampAndRangeOps) {
  blobClientConfig_.set_direct_write_ec(false);  // plain write() -> CR DataChunk (see BatchRemove)

  const uint64_t blobSize = 64_KB;
  const auto begin = UtcTime::now();
  for (const auto &[chainIdx, chainId] : folly::enumerate(crChains_)) {
    std::vector<uint8_t> blobData;
    generateRandomData(blobData, 0, blobSize);
    write(blobClient_.get(), chainId, storage::ChunkId(chainIdx, 0), 0, blobData, blobSize);
  }

  // Mixed batch: both ops rejected, results untouched.
  {
    std::vector<storage::client::ListChunksOp> ops;
    ops.push_back(blobClient_->createListChunksOp(crChains_[0], dataChunkRange.begin, dataChunkRange.end, 100));
    ops.push_back(blobClient_->createListCRChunksByTimestampOp(crChains_[0], {begin, UtcTime::now()}, 100));
    std::vector<storage::client::ListChunksOp *> failedOps;
    folly::coro::blockingWait(blobClient_->listChunks(ops, {}, {}, &failedOps));
    ASSERT_EQ(failedOps.size(), 2u);
    for (auto &op : ops) {
      ASSERT_EQ(op.statusCode(), StorageClientCode::kInvalidArg);
    }
  }

  // Pure timestamp batch across chains in one call: each op lists its own chain's CR blob.
  {
    std::this_thread::sleep_for(100_ms);
    std::vector<storage::client::ListChunksOp> ops;
    for (const auto &chainId : crChains_) {
      ops.push_back(blobClient_->createListCRChunksByTimestampOp(chainId, {begin, UtcTime::now()}, 100));
    }
    folly::coro::blockingWait(blobClient_->listChunks(ops, {}));
    for (const auto &[chainIdx, op] : folly::enumerate(ops)) {
      ASSERT_TRUE(op.status()) << op.status().describe();
      ASSERT_EQ(op.result.chunkMetaVec.size(), 1u);
      ASSERT_EQ(op.result.chunkMetaVec[0].chunkId, storage::ChunkId(chainIdx, 0));
      ASSERT_FALSE(op.result.moreChunksInRange);
    }
  }

  blobClient_->stop();
}

TEST_F(BlobClientTestBase, EncodeFail) {
  auto encodingArgs = getEncodingArgs();
  uint64_t crBlobSize = 2_MB;
  uint64_t numBlobs = FLAGS_num_blobs;

  // Generate random data for testing
  std::vector<std::vector<uint8_t>> testData;
  for (uint64_t i = 0; i < numBlobs; ++i) {
    auto buf = std::vector<uint8_t>();
    buf.reserve(buf.size());
    generateRandomData(buf, 0, folly::Random::rand32(1, crBlobSize));
    testData.push_back(buf);
  }

  for (const auto &[chainIdx, chainId] : folly::enumerate(crChains_)) {
    for (uint64_t blobIdx = 0; blobIdx < numBlobs; blobIdx++) {
      auto &blobData = testData[blobIdx];
      auto blobId = storage::ChunkId(chainIdx, blobIdx);
      write(blobClient_.get(), chainId, blobId, 0, blobData, crBlobSize);

      // stop a EC server
      auto ecChain = ecChains_[folly::Random::rand32(0, ecChains_.size())];
      stopStorage(ecChain);
      // encode should fail
      ASSERT_FALSE(
          encode(blobClient_.get(), chainId, blobId, crBlobSize, encodingArgs, ecTableId_, flat::ChainTableVersion(1)));
      // should still can read
      verifyRead(blobClient_.get(), chainId, blobId, blobData);

      // restart
      restartStorage(ecChain);

      {
        // overwrite and read data
        verifyRead(blobClient_.get(), chainId, blobId, blobData);
        if (folly::Random::oneIn(2)) {
          size_t offset = folly::Random::rand32(0, crBlobSize);
          size_t length = folly::Random::rand32(offset, crBlobSize) - offset;
          if (length) {
            generateRandomData(blobData, offset, length);
            write(blobClient_.get(),
                  chainId,
                  blobId,
                  offset,
                  {&blobData[offset], &blobData[offset + length]},
                  crBlobSize);
          }
        } else {
          size_t length = folly::Random::oneIn(5) ? (uint32_t)0 : folly::Random::rand32(0, crBlobSize);
          blobData.resize(length, 0);
          truncate(blobClient_.get(), chainId, blobId, length, crBlobSize);
        }

        verifyRead(blobClient_.get(), chainId, blobId, blobData);
      }

      // encode again should success
      ASSERT_OK(
          encode(blobClient_.get(), chainId, blobId, crBlobSize, encodingArgs, ecTableId_, flat::ChainTableVersion(1)));
      // encode a encoded blob should success
      ASSERT_OK(
          encode(blobClient_.get(), chainId, blobId, crBlobSize, encodingArgs, ecTableId_, flat::ChainTableVersion(1)));

      {
        // overwrite and read data
        verifyRead(blobClient_.get(), chainId, blobId, blobData);
        size_t offset = folly::Random::rand32(0, crBlobSize);
        size_t length = folly::Random::rand32(offset, crBlobSize) - offset;
        if (length) {
          generateRandomData(blobData, offset, length);
          write(blobClient_.get(),
                chainId,
                blobId,
                offset,
                {&blobData[offset], &blobData[offset + length]},
                crBlobSize);
        }
        verifyRead(blobClient_.get(), chainId, blobId, blobData);
      }
    }
  }
}

TEST_F(BlobClientTestBase, WriteGC) {
  auto encodingArgs = getEncodingArgs();
  uint64_t crBlobSize = 2_MB;
  uint64_t numBlobs = FLAGS_num_blobs;

  // Generate random data for testing
  std::vector<std::vector<uint8_t>> testData;
  for (uint64_t i = 0; i < numBlobs; ++i) {
    auto buf = std::vector<uint8_t>();
    buf.reserve(buf.size());
    generateRandomData(buf, 0, folly::Random::rand32(1, crBlobSize));
    testData.push_back(buf);
  }

  for (const auto &[chainIdx, chainId] : folly::enumerate(crChains_)) {
    uint32_t gcLeft = 0;
    for (uint64_t blobIdx = 0; blobIdx < numBlobs; blobIdx++) {
      auto &blobData = testData[blobIdx];
      auto blobId = storage::ChunkId(chainIdx, blobIdx);
      write(blobClient_.get(), chainId, blobId, 0, blobData, crBlobSize);
      ASSERT_OK(
          encode(blobClient_.get(), chainId, blobId, crBlobSize, encodingArgs, ecTableId_, flat::ChainTableVersion(1)));

      if (folly::Random::oneIn(2)) {
        // stop a EC server, write should success
        auto ecChain = ecChains_[folly::Random::rand32(0, ecChains_.size())];
        stopStorage(ecChain);

        size_t offset = folly::Random::rand32(0, crBlobSize);
        size_t length = folly::Random::rand32(offset, crBlobSize) - offset;
        if (length) {
          generateRandomData(blobData, offset, length);
          write(blobClient_.get(),
                chainId,
                blobId,
                offset,
                {&blobData[offset], &blobData[offset + length]},
                crBlobSize);
        }

        restartStorage(ecChain);
      } else {
        // stop all EC servers, full write should success
        for (uint32_t nodeIdx = crServers_; nodeIdx < crServers_ + ecServers_; nodeIdx++) stopStorage(nodeIdx);
        write(blobClient_.get(), chainId, blobId, 0, blobData, crBlobSize, WRITE_NO_SPLIT);
        for (uint32_t nodeIdx = crServers_; nodeIdx < crServers_ + ecServers_; nodeIdx++) restartStorage(nodeIdx);
      }

      auto gcChunks = listChunks(blobClient_.get(),
                                 blobClient_->createListChunksOp(
                                     chainId,
                                     storage::ChunkId(std::string(1, storage::client::blob::ChunkType::GcChunk)),
                                     storage::ChunkId(std::string(1, storage::client::blob::ChunkType::GcChunk + 1)),
                                     100),
                                 true);
      ASSERT_EQ(gcChunks.size(), 1 + gcLeft);

      if (folly::Random::oneIn(2)) {
        // encode
        ASSERT_OK(encode(blobClient_.get(),
                         chainId,
                         blobId,
                         crBlobSize,
                         encodingArgs,
                         ecTableId_,
                         flat::ChainTableVersion(1)));
        // remove
        auto end = blobId.data();
        end.back() += 1;
        auto remove = blobClient_->createRemoveOp(chainId, blobId, storage::ChunkId(end));
        folly::coro::blockingWait(blobClient_->removeChunks({&remove, 1}, {}));
        ASSERT_TRUE(remove.status()) << remove.status().describe();
      } else {
        // remove
        auto end = blobId.data();
        end.back() += 1;
        auto remove = blobClient_->createRemoveOp(chainId, blobId, storage::ChunkId(end));
        folly::coro::blockingWait(blobClient_->removeChunks({&remove, 1}, {}));
        ASSERT_TRUE(remove.status()) << remove.status().describe();
        gcLeft += 1;
      }

      gcChunks = listChunks(blobClient_.get(),
                            blobClient_->createListChunksOp(
                                chainId,
                                storage::ChunkId(std::string(1, storage::client::blob::ChunkType::GcChunk)),
                                storage::ChunkId(std::string(1, storage::client::blob::ChunkType::GcChunk + 1)),
                                100),
                            true);
      ASSERT_EQ(gcChunks.size(), gcLeft);
    }
  }
}

// Parameterized over remove_batch_size: 1 reproduces the legacy one-blob-per-RPC
// path, larger values coalesce several blobs (both plain CR and EC) into a single
// atomic multiUpdate.  All values must remove every blob and leave no data, meta or
// GC chunks behind.
class BlobClientRemoveBatchTest : public BlobClientTestBase, public ::testing::WithParamInterface<uint32_t> {};

INSTANTIATE_TEST_SUITE_P(RemoveBatchSize, BlobClientRemoveBatchTest, ::testing::Values(1u, 3u, 8u));

TEST_P(BlobClientRemoveBatchTest, BatchRemove) {
  blobClientConfig_.set_remove_batch_size(GetParam());
  // The base config enables direct_write_ec (threshold 1), which sends every full
  // write straight to EC and leaves no DataChunk.  Disable it so a plain write()
  // produces a CR DataChunk; we then encode half of the blobs to EC.  This gives a
  // deterministic mix: plain CR blobs (DataChunk -> remove loop 1) and EC blobs
  // (MetaChunk + fragments -> remove loop 2).
  blobClientConfig_.set_direct_write_ec(false);

  auto encodingArgs = getEncodingArgs();
  const uint64_t crBlobSize = 64_KB;
  const uint64_t numBlobs = 10;
  const uint32_t chainIdx = 0;
  const auto chainId = crChains_.front();

  uint32_t numCr = 0;
  uint32_t numEc = 0;
  for (uint64_t blobIdx = 0; blobIdx < numBlobs; ++blobIdx) {
    std::vector<uint8_t> blobData;
    generateRandomData(blobData, 0, crBlobSize);
    auto blobId = storage::ChunkId(chainIdx, blobIdx);
    write(blobClient_.get(), chainId, blobId, 0, blobData, crBlobSize);
    if (blobIdx % 2 == 0) {
      // EC blob: encode removes the DataChunk and writes a MetaChunk -> remove loop 2.
      ASSERT_OK(
          encode(blobClient_.get(), chainId, blobId, crBlobSize, encodingArgs, ecTableId_, flat::ChainTableVersion(1)));
      ++numEc;
    } else {
      // plain CR blob: keeps its DataChunk -> remove loop 1.
      ++numCr;
    }
  }

  // Raw, per-prefix physical counts.  Plain CR blobs keep a DataChunk; EC blobs keep
  // a MetaChunk.  Build the per-prefix ranges the way removeChunksImpl does.
  const auto metaRange =
      storage::client::blob::getChunkIdRange(dataChunkRange, storage::client::blob::ChunkType::MetaChunk);
  const auto gcRange =
      storage::client::blob::getChunkIdRange(dataChunkRange, storage::client::blob::ChunkType::GcChunk);
  auto countRaw = [&](const storage::ChunkId &begin, const storage::ChunkId &end) {
    return listChunks(blobClient_.get(), blobClient_->createListChunksOp(chainId, begin, end, 1000), true).size();
  };
  // EC fragments live on the EC chains (one per chain per EC blob), not on the CR
  // chain, so count them across all EC chains via the ECFragmentChunk prefix range.
  const auto fragBegin = storage::ChunkId(std::string(1, storage::client::blob::ChunkType::ECFragmentChunk));
  const auto fragEnd = storage::ChunkId(std::string(1, storage::client::blob::ChunkType::ECFragmentChunk + 1));
  auto countFragments = [&]() {
    size_t total = 0;
    for (const auto &ecChain : ecChains_) {
      total += listChunks(blobClient_.get(), blobClient_->createListChunksOp(ecChain, fragBegin, fragEnd, 1000), true)
                   .size();
    }
    return total;
  };

  // sanity: data range holds the plain CR blobs, meta range holds the EC blobs, and
  // every EC blob has one fragment on each EC chain.
  ASSERT_EQ(countRaw(dataChunkRange.begin, dataChunkRange.end), numCr);
  ASSERT_EQ(countRaw(metaRange.begin, metaRange.end), numEc);
  ASSERT_EQ(countFragments(), (size_t)numEc * ecChains_.size());

  // Remove every blob in one call.  Disable fault injection so numChunksRemoved is
  // deterministic: a mid-way retry would re-list and undercount across windows.
  auto remove = blobClient_->createRemoveOp(chainId, dataChunkRange.begin, dataChunkRange.end, 1000);
  FAULT_INJECTION_SET(5, 0);
  folly::coro::blockingWait(blobClient_->removeChunks({&remove, 1}, {}));
  ASSERT_TRUE(remove.status()) << remove.status().describe();
  ASSERT_EQ(remove.result.numChunksRemoved, numBlobs);
  ASSERT_FALSE(remove.result.moreChunksInRange);

  // Everything is gone: data, meta, GC chunks and EC fragments are all cleaned up.
  ASSERT_EQ(countRaw(dataChunkRange.begin, dataChunkRange.end), 0u);
  ASSERT_EQ(countRaw(metaRange.begin, metaRange.end), 0u);
  ASSERT_EQ(countRaw(gcRange.begin, gcRange.end), 0u);
  ASSERT_EQ(countFragments(), 0u);
}

// Combines batching with paging: maxNumChunkIdsToProcess is smaller than the blob
// count, so the caller must loop on moreChunksInRange (like RemoveChunksByPrefix)
// while each call still coalesces up to remove_batch_size blobs per multiUpdate.
TEST_P(BlobClientRemoveBatchTest, BatchRemoveWithPaging) {
  blobClientConfig_.set_remove_batch_size(GetParam());
  blobClientConfig_.set_direct_write_ec(false);  // plain write() -> CR DataChunk (see BatchRemove)

  auto encodingArgs = getEncodingArgs();
  const uint64_t crBlobSize = 64_KB;
  const uint64_t numBlobs = 10;
  const uint32_t chainIdx = 0;
  const auto chainId = crChains_.front();

  for (uint64_t blobIdx = 0; blobIdx < numBlobs; ++blobIdx) {
    std::vector<uint8_t> blobData;
    generateRandomData(blobData, 0, crBlobSize);
    auto blobId = storage::ChunkId(chainIdx, blobIdx);
    write(blobClient_.get(), chainId, blobId, 0, blobData, crBlobSize);
    if (blobIdx % 2 == 0) {
      ASSERT_OK(
          encode(blobClient_.get(), chainId, blobId, crBlobSize, encodingArgs, ecTableId_, flat::ChainTableVersion(1)));
    }
  }

  // A page smaller than the blob count forces multiple removeChunks calls.  Each
  // call removes at most kPageSize CR and kPageSize EC blobs, then reports
  // moreChunksInRange until the range is drained.  Fault injection is disabled so
  // the per-call numChunksRemoved stays deterministic.
  const uint32_t kPageSize = 3;
  uint32_t totalRemoved = 0;
  uint32_t iterations = 0;
  while (true) {
    auto remove = blobClient_->createRemoveOp(chainId, dataChunkRange.begin, dataChunkRange.end, kPageSize);
    FAULT_INJECTION_SET(5, 0);
    folly::coro::blockingWait(blobClient_->removeChunks({&remove, 1}, {}));
    ASSERT_TRUE(remove.status()) << remove.status().describe();
    totalRemoved += remove.result.numChunksRemoved;
    ++iterations;
    ASSERT_LT(iterations, numBlobs + 1) << "paging did not make progress";
    if (!remove.result.moreChunksInRange) break;
  }

  ASSERT_EQ(totalRemoved, numBlobs);
  ASSERT_GT(iterations, 1u);  // confirm paging actually kicked in

  // The whole range is drained (logical blob view counts both CR and EC blobs).
  ASSERT_EQ(listChunks(blobClient_.get(),
                       blobClient_->createListChunksOp(chainId, dataChunkRange.begin, dataChunkRange.end, 1000))
                .size(),
            0u);

  // EC fragments are cleaned up across every EC chain too.
  const auto fragBegin = storage::ChunkId(std::string(1, storage::client::blob::ChunkType::ECFragmentChunk));
  const auto fragEnd = storage::ChunkId(std::string(1, storage::client::blob::ChunkType::ECFragmentChunk + 1));
  for (const auto &ecChain : ecChains_) {
    ASSERT_EQ(
        listChunks(blobClient_.get(), blobClient_->createListChunksOp(ecChain, fragBegin, fragEnd, 1000), true).size(),
        0u);
  }
}

// Conditional-remove guards (expectedEtag / maxAccessTimestamp) are not supported by the blob
// client: ops that set them are rejected with kInvalidArg and remove nothing, while clean ops
// in the same call still proceed.
TEST_F(BlobClientTestBase, RemoveRejectsConditionalGuards) {
  const auto chainId = crChains_.front();
  const uint64_t blobSize = 64_KB;
  std::vector<uint8_t> blobData;
  generateRandomData(blobData, 0, blobSize);
  const auto blobId = storage::ChunkId(0, 0);
  write(blobClient_.get(), chainId, blobId, 0, blobData, blobSize);

  auto withEtag = blobClient_->createRemoveOp(chainId, dataChunkRange.begin, dataChunkRange.end, 1000, "stale-etag", 0);
  auto withTimestamp = blobClient_->createRemoveOp(chainId, dataChunkRange.begin, dataChunkRange.end, 1000, "", 1);
  folly::coro::blockingWait(blobClient_->removeChunks({&withEtag, 1}, {}));
  folly::coro::blockingWait(blobClient_->removeChunks({&withTimestamp, 1}, {}));
  ASSERT_EQ(withEtag.statusCode(), StorageClientCode::kInvalidArg);
  ASSERT_EQ(withTimestamp.statusCode(), StorageClientCode::kInvalidArg);

  // The rejected ops removed nothing.
  ASSERT_EQ(listChunks(blobClient_.get(),
                       blobClient_->createListChunksOp(chainId, dataChunkRange.begin, dataChunkRange.end, 1000))
                .size(),
            1u);

  // A guarded op only fails itself; the clean sibling in the same call still removes the blob.
  std::vector<storage::client::RemoveChunksOp> ops;
  ops.push_back(blobClient_->createRemoveOp(chainId, dataChunkRange.begin, dataChunkRange.end, 1000));
  ops.push_back(blobClient_->createRemoveOp(chainId, dataChunkRange.begin, dataChunkRange.end, 1000, "stale-etag", 1));
  folly::coro::blockingWait(blobClient_->removeChunks(ops, {}));
  ASSERT_TRUE(ops[0].status()) << ops[0].status().describe();
  ASSERT_EQ(ops[0].result.numChunksRemoved, 1u);
  ASSERT_EQ(ops[1].statusCode(), StorageClientCode::kInvalidArg);

  ASSERT_EQ(listChunks(blobClient_.get(),
                       blobClient_->createListChunksOp(chainId, dataChunkRange.begin, dataChunkRange.end, 1000))
                .size(),
            0u);
}

TEST_F(BlobClientTestBase, ListGC) {
  auto encodingArgs = getEncodingArgs();
  blobClient_->checkECChainsBeforeEncode = false;

  uint64_t crBlobSize = 2_MB;
  uint64_t numBlobs = FLAGS_num_blobs;

  // Generate random test data
  std::vector<std::vector<uint8_t>> testData;
  for (uint64_t i = 0; i < numBlobs; ++i) {
    auto buf = std::vector<uint8_t>();
    buf.reserve(buf.size());
    generateRandomData(buf, 0, folly::Random::rand32(1, crBlobSize));
    testData.push_back(buf);
  }

  auto chainIdx = 0;
  auto chainId = crChains_.front();

  for (uint64_t blobIdx = 0; blobIdx < numBlobs; blobIdx++) {
    auto &blobData = testData[blobIdx];
    auto blobId = storage::ChunkId(chainIdx, blobIdx);
    write(blobClient_.get(), chainId, blobId, 0, blobData, crBlobSize);
  }

  // shutdown a EC server and encode to generate GC chunks
  auto ecChain = ecChains_[folly::Random::rand32(0, ecChains_.size())];
  stopStorage(ecChain);
  // encode should fail
  for (uint64_t blobIdx = 0; blobIdx < numBlobs; blobIdx++) {
    auto blobId = storage::ChunkId(chainIdx, blobIdx);
    ASSERT_FALSE(
        encode(blobClient_.get(), chainId, blobId, crBlobSize, encodingArgs, ecTableId_, flat::ChainTableVersion(1)));
  }
  restartStorage(ecChain);

  auto listGC = blobClient_->createListGCInfos(chainId,
                                               storage::client::blob::blobIdRange().first,
                                               storage::client::blob::blobIdRange().second,
                                               UINT32_MAX);
  folly::coro::blockingWait(blobClient_->listGCInfos({&listGC, 1}, {}));
  ASSERT_OK(listGC.result);
  ASSERT_EQ(listGC.result->gcInfos.size(), numBlobs);

  for (size_t i = 0; i < 2; i++) {
    std::vector<storage::client::blob::GCIO> gcIOs;
    for (auto &gc : listGC.result->gcInfos) {
      gcIOs.push_back(blobClient_->createGCIO(chainId, gc.blobId, gc.gcInfo));
    }
    folly::coro::blockingWait(blobClient_->batchGC({gcIOs.begin(), gcIOs.end()}, {}));
    for (auto &gc : gcIOs) {
      ASSERT_TRUE(gc.status());
    }
  }

  auto listGC2 = blobClient_->createListGCInfos(chainId,
                                                storage::client::blob::blobIdRange().first,
                                                storage::client::blob::blobIdRange().second,
                                                UINT32_MAX);
  folly::coro::blockingWait(blobClient_->listGCInfos({&listGC2, 1}, {}));
  ASSERT_OK(listGC2.result);
  ASSERT_EQ(listGC2.result->gcInfos.size(), 0);

  blobClient_->stop();
}

TEST_F(BlobClientTestBase, OrphanFragment) {
  auto encodingArgs = getEncodingArgs();
  uint64_t chunkSize = ecData_ << 20;
  auto chainId = crChains_[0];

  auto blobId = storage::ChunkId(0, 1);
  for (auto ecChain : ecChains_) {
    std::vector<uint8_t> buf;
    generateRandomData(buf, 0, chunkSize);
    write(&blobClient_->getRawClient(),
          ecChain,
          storage::client::blob::getChunkId(blobId, storage::client::blob::ECFragmentChunk),
          0,
          buf,
          chunkSize,
          WRITE_NO_SPLIT);
  }
  // direct write
  {
    std::vector<uint8_t> buf;
    generateRandomData(buf, 0, chunkSize);
    write(blobClient_.get(), chainId, blobId, 0, buf, chunkSize, WRITE_NO_SPLIT);
    verifyRead(blobClient_.get(), chainId, blobId, buf);
    // check ec
    auto blobs = folly::coro::blockingWait(blobClient_->listBlobs(chainId, {0, 0}, {0, 100}, 100));
    ASSERT_OK(blobs);
    ASSERT_TRUE(blobs->blobs[0].blobMeta.has_value()) << fmt::format("{}", blobs->blobs[0].blobId);
  }

  // write again and encode
  {
    std::vector<uint8_t> buf;
    generateRandomData(buf, 0, chunkSize);
    write(blobClient_.get(), chainId, blobId, 0, buf, chunkSize, WRITE_NO_SPLIT);

    auto blobs = folly::coro::blockingWait(blobClient_->listBlobs(chainId, {0, 0}, {0, 100}, 100));
    ASSERT_OK(blobs);
    ASSERT_FALSE(blobs->blobs[0].blobMeta.has_value());

    ASSERT_TRUE(
        encode(blobClient_.get(), chainId, blobId, chunkSize, encodingArgs, ecTableId_, flat::ChainTableVersion(1)));
    verifyRead(blobClient_.get(), chainId, blobId, buf);

    blobs = folly::coro::blockingWait(blobClient_->listBlobs(chainId, {0, 0}, {0, 100}, 100));
    ASSERT_OK(blobs);
    ASSERT_TRUE(blobs->blobs[0].blobMeta.has_value());
  }
}

TEST_F(BlobClientTestBase, DirectWriteEC) {
  auto dataFragments = ecData_;
  auto chunkSize = dataFragments << 20;

  // directly write full chunk
  auto chainId = crChains_[0];
  auto blob1 = storage::ChunkId(0, 1);
  {
    std::vector<uint8_t> buf;
    generateRandomData(buf, 0, chunkSize);
    write(blobClient_.get(), chainId, blob1, 0, buf, chunkSize, WRITE_NO_SPLIT);
    verifyRead(blobClient_.get(), chainId, blob1, buf);
  }

  // partial chunk
  auto blob2 = storage::ChunkId(0, 2);
  {
    std::vector<uint8_t> buf;
    generateRandomData(buf, 0, (chunkSize)-1);
    write(blobClient_.get(), chainId, blob2, 0, buf, chunkSize, WRITE_NO_SPLIT);
    verifyRead(blobClient_.get(), chainId, blob2, buf);
  }

  // full chunk 53bytes
  auto blob3 = storage::ChunkId(0, 3);
  {
    std::vector<uint8_t> buf;
    generateRandomData(buf, 0, 53);
    write(blobClient_.get(), chainId, blob3, 0, buf, 53, WRITE_NO_SPLIT);
    verifyRead(blobClient_.get(), chainId, blob3, buf);
  }

  // full chunk write, then overwrite
  auto blob4 = storage::ChunkId(0, 4);
  {
    std::vector<uint8_t> buf;
    generateRandomData(buf, 0, chunkSize);
    write(blobClient_.get(), chainId, blob4, 0, buf, chunkSize, WRITE_NO_SPLIT);
    verifyRead(blobClient_.get(), chainId, blob4, buf);

    generateRandomData(buf, 0, chunkSize);
    write(blobClient_.get(), chainId, blob4, 0, buf, chunkSize, WRITE_NO_SPLIT);
    verifyRead(blobClient_.get(), chainId, blob4, buf);
  }

  // full chunk write, but ec server unavailable
  auto blob5 = storage::ChunkId(0, 5);
  {
    auto ecChain = ecChains_[folly::Random::rand32(0, ecChains_.size())];
    stopStorage(ecChain);

    std::vector<uint8_t> buf;
    generateRandomData(buf, 0, chunkSize);
    write(blobClient_.get(), chainId, blob5, 0, buf, chunkSize, WRITE_NO_SPLIT);
    verifyRead(blobClient_.get(), chainId, blob5, buf);

    restartStorage(ecChain);
  }

  // partial chunk write, then overwrite: the full-chunk direct EC write overwrites the
  // existing CR data (removed unconditionally at commit), so the blob ends up EC
  auto blob6 = storage::ChunkId(0, 6);
  {
    std::vector<uint8_t> buf;
    generateRandomData(buf, 0, chunkSize / 2);
    write(blobClient_.get(), chainId, blob6, 0, buf, chunkSize, WRITE_NO_SPLIT);
    verifyRead(blobClient_.get(), chainId, blob6, buf);

    generateRandomData(buf, 0, chunkSize);
    write(blobClient_.get(), chainId, blob6, 0, buf, chunkSize, WRITE_NO_SPLIT);
    verifyRead(blobClient_.get(), chainId, blob6, buf);
  }

  auto blobs = folly::coro::blockingWait(blobClient_->listBlobs(chainId, {0, 0}, {0, 100}, 100));
  ASSERT_OK(blobs);
  std::set<storage::ChunkId> crBlobs, ecBlobs;
  for (auto blob : blobs->blobs) {
    XLOGF_IF(FATAL, blob.data && blob.blobMeta, "{}", blob);
    XLOGF_IF(FATAL, blob.gcInfo && blob.blobMeta, "{}", blob);
    if (blob.data) {
      crBlobs.insert(blob.blobId);
    }
    if (blob.blobMeta) {
      ecBlobs.insert(blob.blobId);
    }
  }

  std::set<storage::ChunkId> expectedEC{blob1, blob6};
  std::set<storage::ChunkId> expectedCR{blob2, blob3, blob4, blob5};
  ASSERT_EQ(ecBlobs, expectedEC) << fmt::format("actual EC {}", fmt::join(ecBlobs.begin(), ecBlobs.end(), ", "));
  ASSERT_EQ(crBlobs, expectedCR) << fmt::format("actual CR {}", fmt::join(crBlobs.begin(), crBlobs.end(), ", "));
}

// Characterize consecutive independent writes, not retries of one transaction.
TEST_F(BlobClientTestBase, DirectWriteECRepeatedFullOverwrite) {
  const auto chunkSize = ecData_ << 20;
  const auto chainId = crChains_[0];
  for (bool optimistic : {false, true}) {
    SCOPED_TRACE(fmt::format("optimistic={}", optimistic));
    blobClientConfig_.set_direct_write_ec_optimistic(optimistic);
    const auto blobId = storage::ChunkId(0, optimistic ? 2 : 1);
    for (int generation = 1; generation <= 4; ++generation) {
      SCOPED_TRACE(fmt::format("generation={}", generation));
      std::vector<uint8_t> buf(chunkSize, static_cast<uint8_t>(generation));
      write(blobClient_.get(), chainId, blobId, 0, buf, chunkSize, WRITE_NO_SPLIT | WRITE_NO_FAULT_INJECTION);
      verifyRead(blobClient_.get(), chainId, blobId, buf);

      auto blobs = folly::coro::blockingWait(blobClient_->listBlobs(chainId, {0, 0}, {0, 100}, 100));
      ASSERT_OK(blobs);
      bool found = false;
      for (const auto &blob : blobs->blobs) {
        if (blob.blobId == blobId) {
          ASSERT_FALSE(found);
          found = true;
          const bool expectEC = generation % 2 == 1;
          EXPECT_EQ(blob.blobMeta.has_value(), expectEC);
          EXPECT_EQ(blob.data.has_value(), !expectEC);
        }
      }
      ASSERT_TRUE(found);
    }
  }
}

// With direct_write_ec_optimistic=false every direct EC write takes the legacy
// readCR-first path and must produce the same end states as the optimistic default.
TEST_F(BlobClientTestBase, DirectWriteECOptimisticDisabled) {
  blobClientConfig_.set_direct_write_ec_optimistic(false);

  auto chunkSize = ecData_ << 20;
  auto chainId = crChains_[0];

  // fresh full-chunk write -> EC state
  auto blob1 = storage::ChunkId(0, 1);
  {
    std::vector<uint8_t> buf;
    generateRandomData(buf, 0, chunkSize);
    write(blobClient_.get(), chainId, blob1, 0, buf, chunkSize, WRITE_NO_SPLIT);
    verifyRead(blobClient_.get(), chainId, blob1, buf);
  }

  // partial chunk write, then full overwrite -> converted to EC in place
  auto blob2 = storage::ChunkId(0, 2);
  {
    std::vector<uint8_t> buf;
    generateRandomData(buf, 0, chunkSize / 2);
    write(blobClient_.get(), chainId, blob2, 0, buf, chunkSize, WRITE_NO_SPLIT);
    generateRandomData(buf, 0, chunkSize);
    write(blobClient_.get(), chainId, blob2, 0, buf, chunkSize, WRITE_NO_SPLIT);
    verifyRead(blobClient_.get(), chainId, blob2, buf);
  }

  // full write then overwrite of the EC blob -> restored to CR state
  auto blob3 = storage::ChunkId(0, 3);
  {
    std::vector<uint8_t> buf;
    generateRandomData(buf, 0, chunkSize);
    write(blobClient_.get(), chainId, blob3, 0, buf, chunkSize, WRITE_NO_SPLIT);
    generateRandomData(buf, 0, chunkSize);
    write(blobClient_.get(), chainId, blob3, 0, buf, chunkSize, WRITE_NO_SPLIT);
    verifyRead(blobClient_.get(), chainId, blob3, buf);
  }

  auto blobs = folly::coro::blockingWait(blobClient_->listBlobs(chainId, {0, 0}, {0, 100}, 100));
  ASSERT_OK(blobs);
  std::set<storage::ChunkId> crBlobs, ecBlobs;
  for (auto &blob : blobs->blobs) {
    if (blob.data) crBlobs.insert(blob.blobId);
    if (blob.blobMeta) ecBlobs.insert(blob.blobId);
  }
  ASSERT_EQ(ecBlobs, (std::set<storage::ChunkId>{blob1, blob2}));
  ASSERT_EQ(crBlobs, (std::set<storage::ChunkId>{blob3}));
}

// Put semantics tests: the generic WritePutChunk* interface tests only exercise CR-state
// blobs (speculative CR write path). The tests below cover the blob-specific paths: put
// over an EC blob (restore-from-EC without reading old fragments, blob may shrink),
// zero-filled prefix via writeCRAndRemoveEC's offset parameter, and flag validation.

TEST_F(BlobClientTestBase, PutOverwriteECBlobShorter) {
  // Keep writes on the CR path so the EC state is entered via an explicit encode.
  blobClientConfig_.set_direct_write_ec(false);
  auto encodingArgs = getEncodingArgs();
  uint64_t chunkSize = 2_MB;
  auto chainId = crChains_[0];
  auto blobId = storage::ChunkId(0, 1);

  std::vector<uint8_t> blobData;
  generateRandomData(blobData, 0, chunkSize);
  write(blobClient_.get(), chainId, blobId, 0, blobData, chunkSize, WRITE_NO_SPLIT);
  ASSERT_OK(
      encode(blobClient_.get(), chainId, blobId, chunkSize, encodingArgs, ecTableId_, flat::ChainTableVersion(1)));
  verifyRead(blobClient_.get(), chainId, blobId, blobData);

  // Put a shorter content over the EC blob: the old data is not read and the blob shrinks.
  std::vector<uint8_t> putData;
  generateRandomData(putData, 0, chunkSize / 2);
  putWrite(blobClient_.get(), chainId, blobId, 0, putData, chunkSize, WRITE_NO_FAULT_INJECTION);
  verifyRead(blobClient_.get(), chainId, blobId, putData);

  // The blob is back to CR state: meta gone, GcChunk removed after fragment cleanup.
  auto blobs = folly::coro::blockingWait(blobClient_->listBlobs(chainId, {0, 0}, {0, 100}, 100));
  ASSERT_OK(blobs);
  ASSERT_EQ(1, blobs->blobs.size());
  ASSERT_TRUE(blobs->blobs[0].data);
  ASSERT_FALSE(blobs->blobs[0].blobMeta);
  ASSERT_FALSE(blobs->blobs[0].gcInfo);

  // All EC fragments are reclaimed.
  for (auto ecChain : ecChains_) {
    auto fragments =
        listChunks(blobClient_.get(),
                   blobClient_->createListChunksOp(
                       ecChain,
                       storage::ChunkId(std::string(1, storage::client::blob::ChunkType::ECFragmentChunk)),
                       storage::ChunkId(std::string(1, storage::client::blob::ChunkType::ECFragmentChunk + 1)),
                       100),
                   true);
    ASSERT_TRUE(fragments.empty()) << fmt::format("chain {} has {} leftover fragments", ecChain, fragments.size());
  }
}

TEST_F(BlobClientTestBase, PutWithOffsetOverwriteECBlob) {
  blobClientConfig_.set_direct_write_ec(false);
  auto encodingArgs = getEncodingArgs();
  uint64_t chunkSize = 2_MB;
  auto chainId = crChains_[0];
  auto blobId = storage::ChunkId(0, 1);

  std::vector<uint8_t> blobData;
  generateRandomData(blobData, 0, chunkSize);
  write(blobClient_.get(), chainId, blobId, 0, blobData, chunkSize, WRITE_NO_SPLIT);
  ASSERT_OK(
      encode(blobClient_.get(), chainId, blobId, chunkSize, encodingArgs, ecTableId_, flat::ChainTableVersion(1)));

  // Put at offset > 0: [0, offset) is zero-filled by the server, old data is discarded.
  size_t offset = chunkSize / 4;
  std::vector<uint8_t> putData;
  generateRandomData(putData, 0, chunkSize / 4);
  putWrite(blobClient_.get(), chainId, blobId, offset, putData, chunkSize, WRITE_NO_FAULT_INJECTION);

  std::vector<uint8_t> expected(offset, 0);
  expected.insert(expected.end(), putData.begin(), putData.end());
  verifyRead(blobClient_.get(), chainId, blobId, expected);
}

TEST_F(BlobClientTestBase, PutThenEncode) {
  blobClientConfig_.set_direct_write_ec(false);
  auto encodingArgs = getEncodingArgs();
  uint64_t chunkSize = 2_MB;
  auto chainId = crChains_[0];
  auto blobId = storage::ChunkId(0, 1);

  std::vector<uint8_t> blobData;
  generateRandomData(blobData, 0, chunkSize);
  write(blobClient_.get(), chainId, blobId, 0, blobData, chunkSize, WRITE_NO_SPLIT);
  ASSERT_OK(
      encode(blobClient_.get(), chainId, blobId, chunkSize, encodingArgs, ecTableId_, flat::ChainTableVersion(1)));

  // Put a shorter content, then re-encode: the blob enters the EC lifecycle again with
  // the new (shorter) length.
  std::vector<uint8_t> putData;
  generateRandomData(putData, 0, chunkSize / 2);
  putWrite(blobClient_.get(), chainId, blobId, 0, putData, chunkSize);
  ASSERT_OK(
      encode(blobClient_.get(), chainId, blobId, chunkSize, encodingArgs, ecTableId_, flat::ChainTableVersion(1)));
  verifyRead(blobClient_.get(), chainId, blobId, putData);

  storage::client::blob::BlobMeta blobMeta;
  getBlobMeta(blobClient_.get(), chainId, blobId, blobMeta);
  ASSERT_EQ(putData.size(), blobMeta.length);
}

TEST_F(BlobClientTestBase, PutWithFaultInjection) {
  blobClientConfig_.set_direct_write_ec(false);
  auto encodingArgs = getEncodingArgs();
  uint64_t chunkSize = 2_MB;
  auto chainId = crChains_[0];

  for (size_t iter = 0; iter < 4; iter++) {
    auto blobId = storage::ChunkId(0, iter);
    std::vector<uint8_t> blobData;
    generateRandomData(blobData, 0, folly::Random::rand32(1, chunkSize));
    write(blobClient_.get(), chainId, blobId, 0, blobData, chunkSize, WRITE_NO_SPLIT);

    // Put over a CR blob under fault injection: retries must converge to the put content.
    std::vector<uint8_t> putData;
    generateRandomData(putData, 0, folly::Random::rand32(1, chunkSize));
    putWrite(blobClient_.get(), chainId, blobId, 0, putData, chunkSize);
    verifyRead(blobClient_.get(), chainId, blobId, putData);

    // Put over an EC blob under fault injection.
    ASSERT_OK(
        encode(blobClient_.get(), chainId, blobId, chunkSize, encodingArgs, ecTableId_, flat::ChainTableVersion(1)));
    std::vector<uint8_t> putData2;
    generateRandomData(putData2, 0, folly::Random::rand32(1, chunkSize));
    putWrite(blobClient_.get(), chainId, blobId, 0, putData2, chunkSize);
    verifyRead(blobClient_.get(), chainId, blobId, putData2);
  }
}

TEST_F(BlobClientTestBase, PutEmptyBlob) {
  blobClientConfig_.set_direct_write_ec(false);
  auto encodingArgs = getEncodingArgs();
  uint64_t chunkSize = 2_MB;
  auto chainId = crChains_[0];
  auto blobId = storage::ChunkId(0, 1);

  std::vector<uint8_t> blobData;
  generateRandomData(blobData, 0, chunkSize / 2);
  write(blobClient_.get(), chainId, blobId, 0, blobData, chunkSize, WRITE_NO_SPLIT);

  // Put an empty content over a CR blob: the blob becomes empty.
  putWrite(blobClient_.get(),
           chainId,
           blobId,
           0,
           std::span<uint8_t>(blobData.data(), 0),
           chunkSize,
           WRITE_NO_FAULT_INJECTION);
  verifyRead(blobClient_.get(), chainId, blobId, {});

  // Rebuild the content, encode, then put empty over the EC blob.
  write(blobClient_.get(), chainId, blobId, 0, blobData, chunkSize, WRITE_NO_SPLIT);
  ASSERT_OK(
      encode(blobClient_.get(), chainId, blobId, chunkSize, encodingArgs, ecTableId_, flat::ChainTableVersion(1)));
  putWrite(blobClient_.get(),
           chainId,
           blobId,
           0,
           std::span<uint8_t>(blobData.data(), 0),
           chunkSize,
           WRITE_NO_FAULT_INJECTION);
  verifyRead(blobClient_.get(), chainId, blobId, {});
}

TEST_F(BlobClientTestBase, PutRejectsBadFlags) {
  auto chainId = crChains_[0];
  auto blobId = storage::ChunkId(0, 1);

  std::vector<uint8_t> buf(4096, 1);
  auto regRes = blobClient_->registerIOBuffer(buf.data(), buf.size());
  auto iobuf = std::move(*regRes);

  // Flags other than PutChunk/FailIfExists are rejected instead of being silently ignored.
  auto writeIO = blobClient_->createWriteIO(chainId,
                                            blobId,
                                            0 /*offset*/,
                                            buf.size() /*length*/,
                                            buf.size() /*chunkSize*/,
                                            buf.data(),
                                            &iobuf,
                                            storage::UpdateFlags::TagMatchOrCreate,
                                            "" /*expectedTag*/,
                                            "" /*desiredTag*/);
  folly::coro::blockingWait(blobClient_->write(writeIO, {}, {}));
  ASSERT_ERROR(writeIO.result.lengthInfo, StorageClientCode::kInvalidArg);

  // Blob etags are managed internally: caller-supplied etags are rejected instead of
  // being silently ignored.
  for (auto tags : {std::pair<const char *, const char *>{"user-tag", ""}, {"", "user-tag"}}) {
    auto tagIO = blobClient_->createWriteIO(chainId,
                                            blobId,
                                            0 /*offset*/,
                                            buf.size() /*length*/,
                                            buf.size() /*chunkSize*/,
                                            buf.data(),
                                            &iobuf,
                                            storage::UpdateFlags{},
                                            tags.first /*expectedTag*/,
                                            tags.second /*desiredTag*/);
    folly::coro::blockingWait(blobClient_->write(tagIO, {}, {}));
    ASSERT_ERROR(tagIO.result.lengthInfo, StorageClientCode::kInvalidArg);
  }
}

// The write-result checksum follows the raw StorageClientImpl contract: it is the
// checksum of the entire chunk content after the write, not of the transferred payload.
// Cover the paths where the two differ: a create at offset > 0 (zero-filled prefix,
// speculative CR path), a partial overwrite of an EC blob (the restore path merges old
// data), and a zero-length write on an EC blob (content unchanged).
TEST_F(BlobClientTestBase, WriteResultChecksumCoversFullContent) {
  blobClientConfig_.set_direct_write_ec(false);
  auto encodingArgs = getEncodingArgs();
  uint64_t chunkSize = 2_MB;
  auto chainId = crChains_[0];
  auto blobId = storage::ChunkId(0, 1);

  auto writeOnce = [&](size_t offset, std::span<uint8_t> data, storage::UpdateFlags flags) {
    auto regRes = blobClient_->registerIOBuffer(data.data(), std::max<size_t>(data.size(), 1));
    auto buf = std::move(*regRes);
    auto writeIO = blobClient_->createWriteIO(chainId,
                                              blobId,
                                              offset,
                                              data.size() /*length*/,
                                              chunkSize /*chunkSize*/,
                                              data.data(),
                                              &buf,
                                              flags,
                                              "" /*expectedTag*/,
                                              "" /*desiredTag*/);
    auto opts = storage::client::WriteOptions();
    opts.set_enableChecksum(true);
    FAULT_INJECTION_SET(5, 0);
    folly::coro::blockingWait(blobClient_->write(writeIO, {}, opts));
    return writeIO.result;
  };
  auto crcOf = [](std::span<const uint8_t> content) {
    return storage::ChecksumInfo::create(storage::ChecksumType::CRC32C, content.data(), content.size());
  };

  // Create at offset > 0 (speculative CR path): the checksum covers the zero-filled prefix.
  size_t offset = chunkSize / 4;
  std::vector<uint8_t> payload;
  generateRandomData(payload, 0, chunkSize / 4);
  auto result = writeOnce(offset, payload, storage::UpdateFlags::FailIfExists);
  ASSERT_OK(result.lengthInfo);
  std::vector<uint8_t> content(offset, 0);
  content.insert(content.end(), payload.begin(), payload.end());
  ASSERT_EQ(crcOf(content), result.checksum);

  // Encode to EC, then partially overwrite (restore-from-EC path): the checksum covers
  // the merged content, not just the written range.
  ASSERT_OK(
      encode(blobClient_.get(), chainId, blobId, chunkSize, encodingArgs, ecTableId_, flat::ChainTableVersion(1)));
  std::vector<uint8_t> patch;
  generateRandomData(patch, 0, chunkSize / 8);
  size_t patchOffset = chunkSize / 8;
  result = writeOnce(patchOffset, patch, storage::UpdateFlags{});
  ASSERT_OK(result.lengthInfo);
  std::copy(patch.begin(), patch.end(), content.begin() + patchOffset);
  ASSERT_EQ(crcOf(content), result.checksum);
  verifyRead(blobClient_.get(), chainId, blobId, content);

  // Zero-length write on an EC blob: the content is unchanged and the checksum is the
  // whole blob's, not the empty payload's.
  ASSERT_OK(
      encode(blobClient_.get(), chainId, blobId, chunkSize, encodingArgs, ecTableId_, flat::ChainTableVersion(1)));
  std::vector<uint8_t> empty(1);
  result = writeOnce(0, {empty.data(), 0}, storage::UpdateFlags{});
  ASSERT_OK(result.lengthInfo);
  ASSERT_EQ(crcOf(content), result.checksum);
}

// Create semantics (FailIfExists) tests: the write succeeds only if the blob does not
// exist — neither as a CR DataChunk nor as an EC blob (MetaChunk). Conflicts surface as
// kBlobAlreadyExists and must leave the existing content untouched.

TEST_F(BlobClientTestBase, FailIfExistsCreate) {
  uint64_t chunkSize = 2_MB;
  auto chainId = crChains_[0];

  // Create a fresh blob.
  auto blobId = storage::ChunkId(0, 1);
  std::vector<uint8_t> blobData;
  generateRandomData(blobData, 0, chunkSize / 2);
  auto result = createWrite(blobClient_.get(), chainId, blobId, 0, blobData, chunkSize, WRITE_NO_FAULT_INJECTION);
  ASSERT_OK(result);
  ASSERT_EQ(blobData.size(), *result);
  verifyRead(blobClient_.get(), chainId, blobId, blobData);

  // A second create on the same blob fails and the content is untouched.
  std::vector<uint8_t> otherData;
  generateRandomData(otherData, 0, chunkSize / 4);
  result = createWrite(blobClient_.get(), chainId, blobId, 0, otherData, chunkSize, WRITE_NO_FAULT_INJECTION);
  ASSERT_ERROR(result, StorageClientCode::kBlobAlreadyExists);
  verifyRead(blobClient_.get(), chainId, blobId, blobData);

  // Create at offset > 0: [0, offset) is zero-filled by the server.
  auto blobId2 = storage::ChunkId(0, 2);
  size_t offset = chunkSize / 4;
  result = createWrite(blobClient_.get(), chainId, blobId2, offset, otherData, chunkSize, WRITE_NO_FAULT_INJECTION);
  ASSERT_OK(result);
  std::vector<uint8_t> expected(offset, 0);
  expected.insert(expected.end(), otherData.begin(), otherData.end());
  verifyRead(blobClient_.get(), chainId, blobId2, expected);

  // Create combined with put semantics behaves the same on a fresh blob.
  auto blobId3 = storage::ChunkId(0, 3);
  result = createWrite(blobClient_.get(),
                       chainId,
                       blobId3,
                       0,
                       blobData,
                       chunkSize,
                       WRITE_NO_FAULT_INJECTION,
                       storage::UpdateFlags::PutChunk);
  ASSERT_OK(result);
  verifyRead(blobClient_.get(), chainId, blobId3, blobData);
}

TEST_F(BlobClientTestBase, FailIfExistsOverECBlob) {
  // Keep writes on the CR path so the EC state is entered via an explicit encode.
  blobClientConfig_.set_direct_write_ec(false);
  auto encodingArgs = getEncodingArgs();
  uint64_t chunkSize = 2_MB;
  auto chainId = crChains_[0];
  auto blobId = storage::ChunkId(0, 1);

  std::vector<uint8_t> blobData;
  generateRandomData(blobData, 0, chunkSize);
  write(blobClient_.get(), chainId, blobId, 0, blobData, chunkSize, WRITE_NO_SPLIT);
  ASSERT_OK(
      encode(blobClient_.get(), chainId, blobId, chunkSize, encodingArgs, ecTableId_, flat::ChainTableVersion(1)));

  // A create over the EC blob fails without demoting it: content and meta are untouched.
  std::vector<uint8_t> otherData;
  generateRandomData(otherData, 0, chunkSize / 2);
  auto result = createWrite(blobClient_.get(), chainId, blobId, 0, otherData, chunkSize, WRITE_NO_FAULT_INJECTION);
  ASSERT_ERROR(result, StorageClientCode::kBlobAlreadyExists);
  verifyRead(blobClient_.get(), chainId, blobId, blobData);

  storage::client::blob::BlobMeta blobMeta;
  getBlobMeta(blobClient_.get(), chainId, blobId, blobMeta);
  ASSERT_EQ(blobData.size(), blobMeta.length);
}

TEST_F(BlobClientTestBase, FailIfExistsWithFaultInjection) {
  uint64_t chunkSize = 2_MB;
  auto chainId = crChains_[0];

  for (size_t iter = 0; iter < 4; iter++) {
    // Create a fresh blob under fault injection: retries must converge to success (a
    // retry recognizes the DataChunk of its own earlier attempt via the stable etag)
    // instead of reporting a spurious kBlobAlreadyExists.
    auto blobId = storage::ChunkId(0, iter);
    std::vector<uint8_t> blobData;
    generateRandomData(blobData, 0, folly::Random::rand32(1, chunkSize));
    auto result = createWrite(blobClient_.get(), chainId, blobId, 0, blobData, chunkSize);
    ASSERT_OK(result);
    verifyRead(blobClient_.get(), chainId, blobId, blobData);

    // The blob now exists: another create fails.
    std::vector<uint8_t> otherData;
    generateRandomData(otherData, 0, folly::Random::rand32(1, chunkSize));
    result = createWrite(blobClient_.get(), chainId, blobId, 0, otherData, chunkSize, WRITE_NO_FAULT_INJECTION);
    ASSERT_ERROR(result, StorageClientCode::kBlobAlreadyExists);
    verifyRead(blobClient_.get(), chainId, blobId, blobData);
  }
}

// A removed blob whose GcChunk is still pending fragment reclamation does not exist:
// FailIfExists must succeed on it. Fragment + GcChunk cleanup after a remove is
// best-effort, so this window is a normal state, not a corner case.
TEST_F(BlobClientTestBase, FailIfExistsOnRemovedBlobWithGcLeftover) {
  blobClientConfig_.set_direct_write_ec(false);
  auto encodingArgs = getEncodingArgs();
  uint64_t chunkSize = 2_MB;
  auto chainId = crChains_[0];
  auto blobId = storage::ChunkId(0, 1);

  std::vector<uint8_t> blobData;
  generateRandomData(blobData, 0, chunkSize);
  write(blobClient_.get(), chainId, blobId, 0, blobData, chunkSize, WRITE_NO_SPLIT);
  ASSERT_OK(
      encode(blobClient_.get(), chainId, blobId, chunkSize, encodingArgs, ecTableId_, flat::ChainTableVersion(1)));

  // Retag data fragment #0 so the etag-conditional fragment removal inside removeChunks
  // fails for it: the remove then keeps the GcChunk behind (cleanup is best-effort and
  // deferred to the GC scanner), which is exactly the state under test.
  storage::client::blob::BlobMeta meta;
  getBlobMeta(blobClient_.get(), chainId, blobId, meta);
  auto blobChains = meta.ecChains(blobClient_->getMgmtdClient().getRoutingInfo());
  ASSERT_OK(blobChains);
  auto dataChain = (*blobChains)[0];
  auto fragmentChunkId = storage::client::blob::getChunkId(blobId, storage::client::blob::ECFragmentChunk);
  std::vector<uint8_t> retagged(meta.fragmentLength(), 0xAB);
  overwriteFragment(&blobClient_->getRawClient(), dataChain, fragmentChunkId, retagged, "gc-leftover-tag");

  auto remove = blobClient_->createRemoveOp(chainId, blobId, blobId.incrementedAsBigEndian());
  ASSERT_OK(folly::coro::blockingWait(blobClient_->removeChunks({&remove, 1}, {})));

  // The blob is logically gone (no DataChunk, no MetaChunk) but the GcChunk remains.
  auto metaRange = storage::client::blob::getChunkIdRange(dataChunkRange, storage::client::blob::ChunkType::MetaChunk);
  auto gcRange = storage::client::blob::getChunkIdRange(dataChunkRange, storage::client::blob::ChunkType::GcChunk);
  ASSERT_TRUE(listChunks(blobClient_.get(),
                         blobClient_->createListChunksOp(chainId, dataChunkRange.begin, dataChunkRange.end, 100),
                         true)
                  .empty());
  ASSERT_TRUE(
      listChunks(blobClient_.get(), blobClient_->createListChunksOp(chainId, metaRange.begin, metaRange.end, 100), true)
          .empty());
  ASSERT_EQ(
      1,
      listChunks(blobClient_.get(), blobClient_->createListChunksOp(chainId, gcRange.begin, gcRange.end, 100), true)
          .size());

  // FailIfExists create must succeed: the leftover GcChunk only tracks fragment
  // reclamation of the removed blob and does not make it exist.
  std::vector<uint8_t> newData;
  generateRandomData(newData, 0, chunkSize / 2);
  auto result = createWrite(blobClient_.get(), chainId, blobId, 0, newData, chunkSize, WRITE_NO_FAULT_INJECTION);
  ASSERT_OK(result);
  verifyRead(blobClient_.get(), chainId, blobId, newData);

  // The leftover state is not poisonous either: a later encode first finishes the old
  // GC task (reclaiming the retagged fragment and the old GcChunk) and then re-enters
  // the EC lifecycle with the new content.
  ASSERT_OK(
      encode(blobClient_.get(), chainId, blobId, chunkSize, encodingArgs, ecTableId_, flat::ChainTableVersion(1)));
  verifyRead(blobClient_.get(), chainId, blobId, newData);
  storage::client::blob::BlobMeta newMeta;
  getBlobMeta(blobClient_.get(), chainId, blobId, newMeta);
  ASSERT_EQ(newData.size(), newMeta.length);
}

// A remove op with end == blobId.rangeEndForCurrentChunk() removes exactly that blob: the blob
// client classifies it as CR or EC via point reads by exact id instead of a server-side range
// scan, so it works regardless of the server's point_query_strategy.  Removing an absent blob
// succeeds with nothing removed.
TEST_F(BlobClientTestBase, PointRemoveExactBlob) {
  blobClientConfig_.set_direct_write_ec(false);
  auto encodingArgs = getEncodingArgs();
  uint64_t chunkSize = 2_MB;
  auto chainId = crChains_[0];
  auto blobId = storage::ChunkId(0, 1);
  auto metaRange = storage::client::blob::getChunkIdRange(dataChunkRange, storage::client::blob::ChunkType::MetaChunk);

  auto listData = [&] {
    return listChunks(blobClient_.get(),
                      blobClient_->createListChunksOp(chainId, dataChunkRange.begin, dataChunkRange.end, 100),
                      true);
  };
  auto listMeta = [&] {
    return listChunks(blobClient_.get(),
                      blobClient_->createListChunksOp(chainId, metaRange.begin, metaRange.end, 100),
                      true);
  };
  auto pointRemove = [&](uint32_t expectedRemoved) {
    auto remove = blobClient_->createRemoveOp(chainId, blobId, blobId.rangeEndForCurrentChunk());
    ASSERT_OK(folly::coro::blockingWait(blobClient_->removeChunks({&remove, 1}, {})));
    ASSERT_OK(remove.result.statusCode);
    ASSERT_EQ(expectedRemoved, remove.result.numChunksRemoved);
    ASSERT_FALSE(remove.result.moreChunksInRange);
  };

  // CR blob: point remove drops the DataChunk.
  std::vector<uint8_t> blobData;
  generateRandomData(blobData, 0, chunkSize);
  write(blobClient_.get(), chainId, blobId, 0, blobData, chunkSize, WRITE_NO_SPLIT);
  ASSERT_EQ(1, listData().size());
  pointRemove(1);
  ASSERT_TRUE(listData().empty());
  ASSERT_TRUE(listMeta().empty());

  // EC blob: point remove drops the MetaChunk and reclaims the fragments through the GC pair.
  write(blobClient_.get(), chainId, blobId, 0, blobData, chunkSize, WRITE_NO_SPLIT);
  ASSERT_OK(
      encode(blobClient_.get(), chainId, blobId, chunkSize, encodingArgs, ecTableId_, flat::ChainTableVersion(1)));
  ASSERT_EQ(1, listMeta().size());
  pointRemove(1);
  ASSERT_TRUE(listData().empty());
  ASSERT_TRUE(listMeta().empty());

  // Absent blob: a no-op.
  pointRemove(0);
}

// Concurrent creates of the same blob: the server-side atomic batch guarantees exactly
// one winner; every loser reports kBlobAlreadyExists and the content is the winner's.
TEST_F(BlobClientTestBase, FailIfExistsConcurrent) {
  uint64_t chunkSize = 2_MB;
  auto chainId = crChains_[0];
  auto blobId = storage::ChunkId(0, 1);

  constexpr size_t kWriters = 8;
  std::vector<std::vector<uint8_t>> datas(kWriters);
  for (size_t i = 0; i < kWriters; i++) {
    // Distinct length and pattern per writer so the winner is identifiable.
    datas[i].assign(chunkSize / 4 + i * 1024, (uint8_t)(i + 1));
  }

  std::vector<Result<uint32_t>> results(kWriters, makeError(StorageClientCode::kNotInitialized));
  std::vector<std::thread> writers;
  writers.reserve(kWriters);
  for (size_t i = 0; i < kWriters; i++) {
    writers.emplace_back([&, i] {
      results[i] = createWrite(blobClient_.get(), chainId, blobId, 0, datas[i], chunkSize, WRITE_NO_FAULT_INJECTION);
    });
  }
  for (auto &writer : writers) {
    writer.join();
  }

  size_t numWinners = 0;
  size_t winner = 0;
  for (size_t i = 0; i < kWriters; i++) {
    if (results[i]) {
      numWinners++;
      winner = i;
    } else {
      ASSERT_EQ(StorageClientCode::kBlobAlreadyExists, results[i].error().code()) << results[i].error().describe();
    }
  }
  ASSERT_EQ(1, numWinners);
  verifyRead(blobClient_.get(), chainId, blobId, datas[winner]);
}

TEST_F(BlobClientTestBase, ConcurrentEncode) {
  auto dataFragments = ecData_;
  auto chunkSize = dataFragments << 20;
  auto chainId = crChains_[0];
  auto encodingArgs = getEncodingArgs();

  std::map<storage::ChunkId, std::vector<uint8_t>> blobs;

  for (auto [testIdx, test] :
       folly::enumerate(std::vector{storage::client::blob::EncodeTest::TEST_INTERRUPT,
                                    storage::client::blob::EncodeTest::TEST_CONCURRENT_ENCODE})) {
    for (size_t iter = 0; iter < 10; iter++) {
      auto blobId = storage::ChunkId(testIdx, iter);
      std::vector<uint8_t> buf;
      generateRandomData(buf, 0, chunkSize);
      write(blobClient_.get(), chainId, blobId, 0, buf, chunkSize, WRITE_NO_SPLIT, test);
      verifyRead(blobClient_.get(), chainId, blobId, buf);
      blobs[blobId] = buf;
    }
  }

  for (auto [testIdx, test] :
       folly::enumerate(std::vector{storage::client::blob::EncodeTest::TEST_INTERRUPT,
                                    storage::client::blob::EncodeTest::TEST_CONCURRENT_ENCODE})) {
    for (size_t iter = 0; iter < 10; iter++) {
      auto blobId = storage::ChunkId(testIdx + 100, iter);
      std::vector<uint8_t> buf;
      generateRandomData(buf, 0, folly::Random::rand32(1, chunkSize));
      write(blobClient_.get(), chainId, blobId, 0, buf, chunkSize, WRITE_NO_SPLIT, test);
      verifyRead(blobClient_.get(), chainId, blobId, buf);
      auto res =
          encode(blobClient_.get(), chainId, blobId, chunkSize, encodingArgs, ecTableId_, flat::ChainTableVersion(1));
      if (!res) {
        ASSERT_ERROR(res, StorageClientCode::kTxnPermanentError);
      }
      verifyRead(blobClient_.get(), chainId, blobId, buf);
      blobs[blobId] = buf;
    }
  }

  auto start = SteadyClock::now();
  while (SteadyClock::now() - start < 60_s) {
    for (auto &[blobId, buf] : blobs) {
      verifyRead(blobClient_.get(), chainId, blobId, buf);
    }
  }
}

TEST_F(BlobClientTestBase, InterruptEncode) {
#ifdef NDEBUG
  GTEST_SKIP();
#endif
  auto encodingArgs = getEncodingArgs();
  uint64_t crBlobSize = 2_MB;
  uint64_t numBlobs = FLAGS_num_blobs;

  std::vector<std::vector<uint8_t>> testData;
  for (uint64_t i = 0; i < numBlobs; ++i) {
    auto buf = std::vector<uint8_t>();
    buf.reserve(buf.size());
    generateRandomData(buf, 0, folly::Random::rand32(1, crBlobSize));
    testData.push_back(buf);
  }

  for (const auto &[chainIdx, chainId] : folly::enumerate(crChains_)) {
    for (uint64_t blobIdx = 0; blobIdx < numBlobs; blobIdx++) {
      auto &blobData = testData[blobIdx];
      auto blobId = storage::ChunkId(chainIdx, blobIdx);
      write(blobClient_.get(), chainId, blobId, 0, blobData, crBlobSize);
    }

    std::vector<std::vector<uint8_t>> datas;
    std::vector<storage::client::IOBuffer> iobuffers;
    for (uint64_t blobIdx = 0; blobIdx < numBlobs; blobIdx++) {
      size_t bufsize = ALIGN_UPPER(crBlobSize, encodingArgs.dataFragments) / encodingArgs.dataFragments *
                       (encodingArgs.dataFragments + encodingArgs.parityFragments);
      std::vector<uint8_t> data(bufsize, 1);
      auto reg = blobClient_->registerIOBuffer(&data[0], data.size());
      auto buffer = std::move(*reg);
      datas.push_back(std::move(data));
      iobuffers.push_back(std::move(buffer));
    }

    std::vector<storage::client::blob::EncodeIO> encodes;
    for (uint64_t blobIdx = 0; blobIdx < numBlobs; blobIdx++) {
      auto blobId = storage::ChunkId(chainIdx, blobIdx);
      encodes.push_back(blobClient_->createEncodeIO(chainId,
                                                    blobId,
                                                    datas[blobIdx].data(),
                                                    datas[blobIdx].size(),
                                                    &iobuffers[blobIdx],
                                                    encodingArgs,
                                                    ecTableId_,
                                                    flat::ChainTableVersion(1),
                                                    folly::Random::rand32(0, 10)));
    }

    auto future = std::async(std::launch::async, [&]() -> size_t {
      folly::coro::blockingWait(blobClient_->batchEncode({encodes.begin(), encodes.end()}, {}));
      size_t success = 0;
      for (auto &encode : encodes) {
        if (encode.status()) {
          XLOGF(INFO, "Encode {} success", encode.chunkId);
          success++;
        } else {
          XLOGF(INFO, "Encode {} failed", encode.chunkId, encode.status());
        }
      }
      return success;
    });

    std::this_thread::sleep_for(2_s);

    // interrupt
    auto interrupt = blobClient_->createInterruptEncodeOp(chainId,
                                                          storage::client::blob::blobIdRange().first,
                                                          storage::client::blob::blobIdRange().second,
                                                          1024);
    folly::coro::blockingWait(blobClient_->batchInterruptEncode({&interrupt, 1}, {}));
    ASSERT_OK(interrupt.result);

    future.wait();
    auto successed = future.get();
    ASSERT_EQ(successed + interrupt.result->interrupted.size(), encodes.size())
        << fmt::format("{} {}", successed, interrupt.result->interrupted.size());
    fmt::println("success {} interrupt {}", successed, interrupt.result->interrupted.size());
  }
}

TEST_F(BlobClientTestBase, CorruptBufferDuringDirectWriteEC) {
#ifdef NDEBUG
  GTEST_SKIP();
#endif
  auto dataFragments = ecData_;
  auto chunkSize = dataFragments << 20;
  auto chainId = crChains_[0];

  std::vector<uint8_t> buf;
  generateRandomData(buf, 0, chunkSize);

  auto regRes = blobClient_->registerIOBuffer(&buf[0], buf.size());
  auto blobBuf = std::move(*regRes);
  auto blobId = storage::ChunkId(0, 0);
  auto writeIO = blobClient_->createWriteIO(chainId,
                                            blobId,
                                            0 /*offset*/,
                                            buf.size() /*length*/,
                                            chunkSize /*chunkSize*/,
                                            &buf[0],
                                            &blobBuf);

  auto opts = storage::client::WriteOptions();
  opts.set_enableChecksum(true);
#ifndef NDEBUG
  writeIO.testAction = storage::client::blob::EncodeTest::TEST_CORRUPT_BUFFER;
  storage::client::blob::EncodeTest_suppressChecksumMismatchDFatal = true;
  SCOPE_EXIT { storage::client::blob::EncodeTest_suppressChecksumMismatchDFatal = false; };
#endif

  folly::coro::blockingWait(blobClient_->write(writeIO, {}, opts));

  ASSERT_ERROR(writeIO.result.lengthInfo, StorageClientCode::kChecksumMismatch);
}

TEST_F(BlobClientTestBase, Concurrent) {
#ifndef NDEBUG
  hf3fs::storage::client::blob::ExecutionContextWrapper::injectDelay = true;
  SCOPE_EXIT { hf3fs::storage::client::blob::ExecutionContextWrapper::injectDelay = false; };
#endif

  auto encodingArgs = getEncodingArgs();
  uint64_t crBlobSize = 2_MB;

  auto chainId = crChains_[0];
  auto blobId = storage::ChunkId(0, 0);

  // create blob
  size_t offset = folly::Random::rand32(0, crBlobSize);
  size_t length = folly::Random::rand32(offset, crBlobSize) - offset;
  if (length) {
    std::vector<uint8_t> blobData(crBlobSize, 1);
    generateRandomData(blobData, offset, length);
    write(blobClient_.get(), chainId, blobId, offset, {&blobData[offset], &blobData[offset + length]}, crBlobSize);
  }

  // concurrent read write encoder
  std::vector<std::jthread> threads;

  for (size_t i = 0; i < 2; i++) {
    threads.emplace_back([&]() {
      auto start = SteadyClock::now();
      std::vector<uint8_t> data(crBlobSize, 1);
      auto regRead = blobClient_->registerIOBuffer(data.data(), data.size());
      while (SteadyClock::now() < start + 30_s) {
        auto readIO =
            blobClient_->createReadIO(chainId, blobId, 0 /*offset*/, data.size() /*length*/, data.data(), &*regRead);
        folly::coro::blockingWait(blobClient_->read(readIO, {}, {}));
        ASSERT_OK(readIO.result.lengthInfo);
      }
    });

    threads.emplace_back([&]() {
      auto start = SteadyClock::now();
      while (SteadyClock::now() < start + 30_s) {
        size_t offset = folly::Random::rand32(0, crBlobSize);
        size_t length = folly::Random::rand32(offset, crBlobSize) - offset;
        if (length) {
          std::vector<uint8_t> blobData(crBlobSize, 1);
          generateRandomData(blobData, offset, length);
          write(blobClient_.get(),
                chainId,
                blobId,
                offset,
                {&blobData[offset], &blobData[offset + length]},
                crBlobSize);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(folly::Random::rand32(2000)));
      }
    });

    threads.emplace_back([&]() {
      auto start = SteadyClock::now();
      while (SteadyClock::now() < start + 30_s) {
        size_t length = folly::Random::oneIn(5) ? (uint32_t)0 : folly::Random::rand32(0, crBlobSize);
        truncate(blobClient_.get(), chainId, blobId, length, crBlobSize);
        std::this_thread::sleep_for(std::chrono::milliseconds(folly::Random::rand32(2000)));
      }
    });

    threads.emplace_back([&]() {
      auto start = SteadyClock::now();
      while (SteadyClock::now() < start + 30_s) {
        auto res = encode(blobClient_.get(),
                          chainId,
                          blobId,
                          crBlobSize,
                          encodingArgs,
                          ecTableId_,
                          flat::ChainTableVersion(1));
        boost::ignore_unused(res);
        // if (!res) {
        //   ASSERT_ERROR(res, StorageClientCode::kTxnPermanentError);
        // }
      }
    });
  }

  threads.clear();
  ASSERT_OK(
      encode(blobClient_.get(), chainId, blobId, crBlobSize, encodingArgs, ecTableId_, flat::ChainTableVersion(1)));
}

TEST_F(BlobClientTestBase, CheckBlobsAllMatch) {
  auto encodingArgs = getEncodingArgs();
  uint64_t crBlobSize = 2_MB;
  uint64_t numBlobs = std::max((uint32_t)10, FLAGS_num_blobs);

  auto chainId = crChains_[0];
  std::vector<storage::ChunkId> blobIds;

  // Write and encode blobs
  for (uint64_t i = 0; i < numBlobs; i++) {
    auto blobId = storage::ChunkId(0, i);
    blobIds.push_back(blobId);
    std::vector<uint8_t> buf;
    generateRandomData(buf, 0, folly::Random::rand32(1, crBlobSize));
    write(blobClient_.get(), chainId, blobId, 0, buf, crBlobSize, WRITE_NO_SPLIT);
    ASSERT_OK(
        encode(blobClient_.get(), chainId, blobId, crBlobSize, encodingArgs, ecTableId_, flat::ChainTableVersion(1)));
  }

  // CheckBlobs for each EC chain
  auto range = storage::client::blob::blobIdRange();
  for (auto ecChainId : ecChains_) {
    auto checkOp = blobClient_->createCheckBlobsOp(chainId,
                                                   ecChainId,
                                                   storage::ChunkId(range.first),
                                                   storage::ChunkId(range.second),
                                                   1024);
    folly::coro::blockingWait(blobClient_->batchCheckBlobs({&checkOp, 1}, {}));
    ASSERT_OK(checkOp.result);
    ASSERT_TRUE(checkOp.result->corruptBlobs.empty())
        << "Expected no corrupt blobs but found " << checkOp.result->corruptBlobs.size();
    ASSERT_EQ(checkOp.result->blobs.size(), numBlobs)
        << "Expected " << numBlobs << " matched blobs on ecChain " << ecChainId;
  }
}

TEST_F(BlobClientTestBase, CheckBlobsDetectsCorruption) {
  auto encodingArgs = getEncodingArgs();
  uint64_t crBlobSize = 2_MB;
  uint64_t numBlobs = std::max((uint32_t)6, FLAGS_num_blobs);

  auto chainId = crChains_[0];

  // Write and encode blobs
  for (uint64_t i = 0; i < numBlobs; i++) {
    auto blobId = storage::ChunkId(0, i);
    std::vector<uint8_t> buf;
    generateRandomData(buf, 0, folly::Random::rand32(1, crBlobSize));
    write(blobClient_.get(), chainId, blobId, 0, buf, crBlobSize, WRITE_NO_SPLIT);
    ASSERT_OK(
        encode(blobClient_.get(), chainId, blobId, crBlobSize, encodingArgs, ecTableId_, flat::ChainTableVersion(1)));
  }

  // Injection types:
  // 0 = none (blob should match)
  // 1 = remove EC fragment (corruption: meta exists but fragment missing)
  // 2 = remove meta chunk (legitimate: e.g. converted back to CR, blob disappears from results)
  // 3 = etag mismatch (corruption: overwrite EC fragment with different data)

  std::map<flat::ChainId, std::set<storage::ChunkId>> expectedCorruptPerChain;
  std::set<storage::ChunkId> metaDeletedBlobs;
  bool anyInjected = false;

  for (uint64_t i = 0; i < numBlobs; i++) {
    auto blobId = storage::ChunkId(0, i);
    int injection = folly::Random::rand32(0, 4);
    if (injection == 0) {
      continue;
    }
    anyInjected = true;

    if (injection == 1) {
      // Remove EC fragment on a random EC chain
      auto ecChainId = ecChains_[folly::Random::rand32(0, ecChains_.size())];
      expectedCorruptPerChain[ecChainId].insert(blobId);
      auto ecChunkId = storage::client::blob::getChunkId(blobId, storage::client::blob::ECFragmentChunk);
      auto removeOp =
          blobClient_->getRawClient().createRemoveOp(ecChainId, ecChunkId, ecChunkId.incrementedAsBigEndian());
      auto removeRes = folly::coro::blockingWait(blobClient_->getRawClient().removeChunks({&removeOp, 1}, {}));
      ASSERT_OK(removeRes);
    } else if (injection == 2) {
      // Remove meta chunk from CR chain (blob disappears from checkBlobs entirely)
      metaDeletedBlobs.insert(blobId);
      auto metaChunkId = storage::client::blob::getChunkId(blobId, storage::client::blob::MetaChunk);
      auto removeOp =
          blobClient_->getRawClient().createRemoveOp(chainId, metaChunkId, metaChunkId.incrementedAsBigEndian());
      auto removeRes = folly::coro::blockingWait(blobClient_->getRawClient().removeChunks({&removeOp, 1}, {}));
      ASSERT_OK(removeRes);
    } else {
      // Overwrite EC fragment on a random EC chain to cause etag mismatch
      auto ecChainId = ecChains_[folly::Random::rand32(0, ecChains_.size())];
      expectedCorruptPerChain[ecChainId].insert(blobId);
      auto ecChunkId = storage::client::blob::getChunkId(blobId, storage::client::blob::ECFragmentChunk);
      std::vector<uint8_t> buf;
      generateRandomData(buf, 0, crBlobSize);
      write(&blobClient_->getRawClient(), ecChainId, ecChunkId, 0, buf, crBlobSize, WRITE_NO_SPLIT);
    }
  }

  // Ensure at least one injection
  if (!anyInjected) {
    auto blobId = storage::ChunkId(0, 0);
    auto ecChainId = ecChains_[folly::Random::rand32(0, ecChains_.size())];
    expectedCorruptPerChain[ecChainId].insert(blobId);
    auto ecChunkId = storage::client::blob::getChunkId(blobId, storage::client::blob::ECFragmentChunk);
    auto removeOp =
        blobClient_->getRawClient().createRemoveOp(ecChainId, ecChunkId, ecChunkId.incrementedAsBigEndian());
    auto removeRes = folly::coro::blockingWait(blobClient_->getRawClient().removeChunks({&removeOp, 1}, {}));
    ASSERT_OK(removeRes);
  }

  uint64_t expectedVisibleBlobs = numBlobs - metaDeletedBlobs.size();

  // For each EC chain, do multi-round checkBlobs and verify results
  for (auto ecChainId : ecChains_) {
    // Meta-deleted blobs that were also marked corrupt on this chain should not appear
    std::set<storage::ChunkId> effectiveCorrupt;
    for (auto &id : expectedCorruptPerChain[ecChainId]) {
      if (!metaDeletedBlobs.count(id)) {
        effectiveCorrupt.insert(id);
      }
    }

    auto range = storage::client::blob::blobIdRange();
    auto blobIdRange = storage::ChunkIdRange{storage::ChunkId(range.first), storage::ChunkId(range.second), 0};

    std::set<storage::ChunkId> actualMatch, actualCorrupt;
    while (true) {
      blobIdRange.maxNumChunkIdsToProcess = folly::Random::rand32(1, numBlobs / 2 + 1);
      auto checkOp = blobClient_->createCheckBlobsOp(chainId,
                                                     ecChainId,
                                                     blobIdRange.begin,
                                                     blobIdRange.end,
                                                     blobIdRange.maxNumChunkIdsToProcess);
      folly::coro::blockingWait(blobClient_->batchCheckBlobs({&checkOp, 1}, {}));
      ASSERT_OK(checkOp.result);

      for (auto &blob : checkOp.result->blobs) {
        actualMatch.insert(blob.blobId);
      }
      for (auto &corrupt : checkOp.result->corruptBlobs) {
        ASSERT_FALSE(corrupt.message.empty());
        actualCorrupt.insert(corrupt.blobId);
      }
      if (checkOp.result->nextRange) {
        blobIdRange = *checkOp.result->nextRange;
      } else {
        break;
      }
    }

    // Meta-deleted blobs should not appear in either list
    for (auto &id : metaDeletedBlobs) {
      ASSERT_FALSE(actualMatch.count(id)) << fmt::format("Meta-deleted blob {} should not be in match list", id);
      ASSERT_FALSE(actualCorrupt.count(id)) << fmt::format("Meta-deleted blob {} should not be in corrupt list", id);
    }

    ASSERT_EQ(actualMatch.size() + actualCorrupt.size(), expectedVisibleBlobs)
        << fmt::format("ecChain {}: match {} + corrupt {} != expected {}",
                       ecChainId,
                       actualMatch.size(),
                       actualCorrupt.size(),
                       expectedVisibleBlobs);
    ASSERT_EQ(actualCorrupt, effectiveCorrupt) << fmt::format("Corrupt blob set mismatch on ecChain {}", ecChainId);
    for (auto &id : actualMatch) {
      ASSERT_FALSE(effectiveCorrupt.count(id)) << fmt::format("Blob {} should not be in match list", id);
    }
  }
}

// DMA-pool contention: the base fixture's pool (default config) is large enough
// that blob-client allocations are always admitted immediately, so the pending
// branch of allocateDma — context.wait(handle->wait()), where a transaction
// queues on the pool's FIFO wait queue until a sibling frees its buffers — is
// never exercised. This fixture shrinks the pool to a single 4MB chunk: at most
// two concurrent 2MB requests fit, so a batch of eight concurrent EC operations
// must wait on each other. If that wait blocked the batch collector instead of
// suspending only its own transaction, these batches would deadlock (the
// collector would wait for IO of transactions blocked on memory held by
// transactions whose IO it never dispatches).
class BlobClientDmaPoolWaitTest : public BlobClientTestBase {
 protected:
  static constexpr size_t kBlobSize = 2 << 20;  // == chunkSize; EC n=2 -> 1MB fragments, 2MB parity per write
  static constexpr size_t kNumBlobs = 8;

  BlobClientDmaPoolWaitTest()
      : BlobClientTestBase(2 /*cr*/, 2 /*n*/, 2 /*k*/) {
    // 4MB also bounds the largest single request of these tests: a 2MB readEC
    // dataRange plus two 1MB injected parity reads (fault_injection_ec_read).
    blobClientConfig_.dma_pool().set_chunk_bytes(4_MB);
    blobClientConfig_.dma_pool().set_cap_bytes(4_MB);
  }

  // Runs `fn` on a helper thread while sampling the allocator's wait queue;
  // returns the maximum number of queued waiters observed before `fn` finished.
  template <typename F>
  uint64_t sampleWaitersWhile(F &&fn) {
    auto future = std::async(std::launch::async, std::forward<F>(fn));
    uint64_t maxWaiters = 0;
    do {
      maxWaiters = std::max(maxWaiters, blobClient_->dmaAllocator().stats().waiters);
    } while (future.wait_for(std::chrono::microseconds(100)) != std::future_status::ready);
    future.get();
    return maxWaiters;
  }

  void expectPoolDrained() {
    auto stats = blobClient_->dmaAllocator().stats();
    EXPECT_EQ(stats.allocBytes, 0u);
    EXPECT_EQ(stats.waiters, 0u);
  }

  void readAndVerify(storage::ChunkId blobId, const std::vector<uint8_t> &expected) {
    std::vector<uint8_t> out(expected.size() + 1, 1);
    auto reg = blobClient_->registerIOBuffer(out.data(), out.size());
    ASSERT_OK(reg);
    auto buffer = std::move(*reg);
    auto readIO = blobClient_->createReadIO(crChains_[0], blobId, 0, out.size(), out.data(), &buffer);
    folly::coro::blockingWait(blobClient_->read(readIO, {}, {}));
    ASSERT_OK(readIO.result.lengthInfo);
    ASSERT_EQ(*readIO.result.lengthInfo, expected.size());
    verifyDataEquality(expected, out, 0, expected.size());
  }
};

// One batchWrite of eight full-chunk writes: every transaction routes to
// directWriteECImpl and allocates 2MB of parity buffers, so at least six of the
// eight allocations must queue and are granted only as sibling transactions
// complete and free. No allocation may time out (default timeout): every blob
// must come out EC, i.e. no writeCRImpl fallback.
TEST_F(BlobClientDmaPoolWaitTest, BatchDirectWriteECWaitsForDmaPool) {
  std::vector<std::vector<uint8_t>> testData;
  std::vector<storage::client::IOBuffer> buffers;
  testData.reserve(kNumBlobs);
  buffers.reserve(kNumBlobs);
  for (size_t i = 0; i < kNumBlobs; ++i) {
    std::vector<uint8_t> buf;
    generateRandomData(buf, 0, kBlobSize);
    testData.push_back(std::move(buf));
    auto reg = blobClient_->registerIOBuffer(testData.back().data(), kBlobSize);
    ASSERT_OK(reg);
    buffers.push_back(std::move(*reg));
  }

  std::vector<storage::client::WriteIO> writes;
  for (size_t i = 0; i < kNumBlobs; ++i) {
    writes.push_back(blobClient_->createWriteIO(crChains_[0],
                                                storage::ChunkId(0, i),
                                                0 /*offset*/,
                                                kBlobSize /*length*/,
                                                kBlobSize /*chunkSize*/,
                                                testData[i].data(),
                                                &buffers[i]));
  }

  auto opts = storage::client::WriteOptions();
  opts.set_enableChecksum(true);
  auto maxWaiters = sampleWaitersWhile(
      [&] { folly::coro::blockingWait(blobClient_->batchWrite({writes.begin(), writes.end()}, {}, opts)); });

  EXPECT_GE(maxWaiters, 1u) << "8x2MB parity allocations against a 4MB pool should have queued";
  for (auto &write : writes) {
    ASSERT_OK(write.result.lengthInfo);
    ASSERT_EQ(*write.result.lengthInfo, kBlobSize);
  }

  auto blobs = folly::coro::blockingWait(blobClient_->listBlobs(crChains_[0], {0, 0}, {0, 100}, 100));
  ASSERT_OK(blobs);
  ASSERT_EQ(blobs->blobs.size(), kNumBlobs);
  for (auto &blob : blobs->blobs) {
    ASSERT_TRUE(blob.blobMeta.has_value()) << fmt::format("blob {} unexpectedly fell back to CR", blob.blobId);
    ASSERT_FALSE(blob.data.has_value());
  }

  for (size_t i = 0; i < kNumBlobs; ++i) {
    readAndVerify(storage::ChunkId(0, i), testData[i]);
  }
  expectPoolDrained();
}

// Partial overwrites of EC blobs: writeCRImpl restores each blob through readEC,
// which (no caller rdmabuf) allocates the whole 2MB dataRange from the DMA pool
// and holds it across the CR write-back — the read-side allocateDma call site.
// Eight such transactions in one batch against the 4MB pool force queueing.
TEST_F(BlobClientDmaPoolWaitTest, BatchOverwriteECBlobsWaitsForDmaPool) {
  std::vector<std::vector<uint8_t>> testData;
  for (size_t i = 0; i < kNumBlobs; ++i) {
    std::vector<uint8_t> buf;
    generateRandomData(buf, 0, kBlobSize);
    write(blobClient_.get(),
          crChains_[0],
          storage::ChunkId(0, i),
          0,
          buf,
          kBlobSize,
          WRITE_NO_SPLIT | WRITE_NO_FAULT_INJECTION);
    testData.push_back(std::move(buf));
  }
  {
    // Full-chunk writes went direct EC; the batch below must take the EC-restore path.
    auto blobs = folly::coro::blockingWait(blobClient_->listBlobs(crChains_[0], {0, 0}, {0, 100}, 100));
    ASSERT_OK(blobs);
    ASSERT_EQ(blobs->blobs.size(), kNumBlobs);
    for (auto &blob : blobs->blobs) {
      ASSERT_TRUE(blob.blobMeta.has_value());
    }
  }

  constexpr uint32_t kOverwriteOffset = 512 << 10;
  constexpr uint32_t kOverwriteLength = 1 << 20;
  std::vector<std::vector<uint8_t>> overwriteData;
  std::vector<storage::client::IOBuffer> buffers;
  overwriteData.reserve(kNumBlobs);
  buffers.reserve(kNumBlobs);
  for (size_t i = 0; i < kNumBlobs; ++i) {
    std::vector<uint8_t> buf;
    generateRandomData(buf, 0, kOverwriteLength);
    overwriteData.push_back(std::move(buf));
    auto reg = blobClient_->registerIOBuffer(overwriteData.back().data(), kOverwriteLength);
    ASSERT_OK(reg);
    buffers.push_back(std::move(*reg));
  }
  std::vector<storage::client::WriteIO> writes;
  for (size_t i = 0; i < kNumBlobs; ++i) {
    writes.push_back(blobClient_->createWriteIO(crChains_[0],
                                                storage::ChunkId(0, i),
                                                kOverwriteOffset,
                                                kOverwriteLength,
                                                kBlobSize /*chunkSize*/,
                                                overwriteData[i].data(),
                                                &buffers[i]));
  }

  auto opts = storage::client::WriteOptions();
  opts.set_enableChecksum(true);
  auto maxWaiters = sampleWaitersWhile(
      [&] { folly::coro::blockingWait(blobClient_->batchWrite({writes.begin(), writes.end()}, {}, opts)); });

  EXPECT_GE(maxWaiters, 1u) << "8x2MB readEC allocations against a 4MB pool should have queued";
  for (auto &write : writes) {
    ASSERT_OK(write.result.lengthInfo);
    ASSERT_EQ(*write.result.lengthInfo, kOverwriteLength);
  }

  // The overwrites demoted every blob back to CR.
  auto blobs = folly::coro::blockingWait(blobClient_->listBlobs(crChains_[0], {0, 0}, {0, 100}, 100));
  ASSERT_OK(blobs);
  ASSERT_EQ(blobs->blobs.size(), kNumBlobs);
  for (auto &blob : blobs->blobs) {
    ASSERT_TRUE(blob.data.has_value());
    ASSERT_FALSE(blob.blobMeta.has_value());
  }

  for (size_t i = 0; i < kNumBlobs; ++i) {
    std::copy(overwriteData[i].begin(), overwriteData[i].end(), testData[i].begin() + kOverwriteOffset);
    readAndVerify(storage::ChunkId(0, i), testData[i]);
  }
  expectPoolDrained();
}

// Zero allocation timeout: any parity allocation that must queue times out
// immediately, and directWriteECImpl falls back to a CR write instead of
// failing the user write. Direct-admit allocations are unaffected (chunk
// materialization is not subject to the queue-wait timeout), so a mix of EC and
// CR blobs comes out; every write must succeed and the data must be readable
// either way.
TEST_F(BlobClientDmaPoolWaitTest, DmaWaitTimeoutFallsBackToCR) {
  blobClientConfig_.set_dma_pool_alloc_timeout(0_ms);

  std::vector<std::vector<uint8_t>> testData;
  std::vector<storage::client::IOBuffer> buffers;
  testData.reserve(kNumBlobs);
  buffers.reserve(kNumBlobs);
  for (size_t i = 0; i < kNumBlobs; ++i) {
    std::vector<uint8_t> buf;
    generateRandomData(buf, 0, kBlobSize);
    testData.push_back(std::move(buf));
    auto reg = blobClient_->registerIOBuffer(testData.back().data(), kBlobSize);
    ASSERT_OK(reg);
    buffers.push_back(std::move(*reg));
  }
  std::vector<storage::client::WriteIO> writes;
  for (size_t i = 0; i < kNumBlobs; ++i) {
    writes.push_back(blobClient_->createWriteIO(crChains_[0],
                                                storage::ChunkId(0, i),
                                                0 /*offset*/,
                                                kBlobSize /*length*/,
                                                kBlobSize /*chunkSize*/,
                                                testData[i].data(),
                                                &buffers[i]));
  }

  auto opts = storage::client::WriteOptions();
  opts.set_enableChecksum(true);
  folly::coro::blockingWait(blobClient_->batchWrite({writes.begin(), writes.end()}, {}, opts));

  for (auto &write : writes) {
    ASSERT_OK(write.result.lengthInfo);
    ASSERT_EQ(*write.result.lengthInfo, kBlobSize);
  }

  auto blobs = folly::coro::blockingWait(blobClient_->listBlobs(crChains_[0], {0, 0}, {0, 100}, 100));
  ASSERT_OK(blobs);
  ASSERT_EQ(blobs->blobs.size(), kNumBlobs);
  size_t numEc = 0;
  size_t numCr = 0;
  for (auto &blob : blobs->blobs) {
    numEc += blob.blobMeta.has_value();
    numCr += blob.data.has_value();
  }
  ASSERT_EQ(numEc + numCr, kNumBlobs);
  EXPECT_GE(numEc, 1u) << "direct-admit allocations should still complete as EC";
  EXPECT_GE(numCr, 1u) << "timed-out waiters should have fallen back to CR";

  for (size_t i = 0; i < kNumBlobs; ++i) {
    readAndVerify(storage::ChunkId(0, i), testData[i]);
  }
  expectPoolDrained();
}

TEST_F(BlobClientTestBase, CheckBlobsEmptyRange) {
  auto chainId = crChains_[0];
  auto ecChainId = ecChains_[0];

  // CheckBlobs on empty range (no blobs written)
  auto range = storage::client::blob::blobIdRange();
  auto checkOp = blobClient_->createCheckBlobsOp(chainId,
                                                 ecChainId,
                                                 storage::ChunkId(range.first),
                                                 storage::ChunkId(range.second),
                                                 1024);
  folly::coro::blockingWait(blobClient_->batchCheckBlobs({&checkOp, 1}, {}));
  ASSERT_OK(checkOp.result);
  ASSERT_TRUE(checkOp.result->blobs.empty());
  ASSERT_TRUE(checkOp.result->corruptBlobs.empty());
}

// Group-mode check against the CR group's full EC chain set: every fragment must be present
// with a matching etag, and the combined data-fragment CRCs must match meta.checksum.
// The first blob uses a length that leaves nonzero padding in the last data fragment, so the
// CRC combine deterministically exercises its zero-padding extension.
TEST_F(BlobClientTestBase, CheckBlobsGroupModeAllMatch) {
  auto encodingArgs = getEncodingArgs();
  uint64_t crBlobSize = 2_MB;
  uint64_t numBlobs = std::max((uint32_t)6, FLAGS_num_blobs);
  auto chainId = crChains_[0];

  std::vector<uint64_t> lengths;
  lengths.reserve(numBlobs);
  for (uint64_t i = 0; i < numBlobs; i++) {
    lengths.push_back(i == 0 ? crBlobSize - 1 : folly::Random::rand32(1, crBlobSize));
  }

  for (uint64_t i = 0; i < numBlobs; i++) {
    auto blobId = storage::ChunkId(0, i);
    std::vector<uint8_t> buf;
    generateRandomData(buf, 0, lengths[i]);
    write(blobClient_.get(), chainId, blobId, 0, buf, crBlobSize, WRITE_NO_SPLIT);
    ASSERT_OK(
        encode(blobClient_.get(), chainId, blobId, crBlobSize, encodingArgs, ecTableId_, flat::ChainTableVersion(1)));
  }

  // Sanity: the first blob really has nonzero padding, so the CRC check does not degenerate
  // to the padding == 0 case.
  {
    storage::client::blob::BlobMeta meta;
    getBlobMeta(blobClient_.get(), chainId, storage::ChunkId(0, 0), meta);
    ASSERT_GT(meta.fragmentLength() * meta.dataFragments - meta.length, 0u);
  }

  auto range = storage::client::blob::blobIdRange();
  auto checkOp = blobClient_->createCheckBlobsOp(chainId,
                                                 ecChains_,
                                                 storage::ChunkId(range.first),
                                                 storage::ChunkId(range.second),
                                                 1024);
  folly::coro::blockingWait(blobClient_->batchCheckBlobs({&checkOp, 1}, {}));
  ASSERT_OK(checkOp.result);
  ASSERT_TRUE(checkOp.result->corruptBlobs.empty()) << "unexpected corruption reports";
  ASSERT_TRUE(checkOp.result->unverifiedBlobs.empty()) << "unexpected unverified blobs";
  ASSERT_EQ(checkOp.result->blobs.size(), numBlobs);
}

// Corrupt a data fragment's content while keeping its etag equal to the blob meta's etag:
// the storage recomputes the fragment checksum over the new content, so the combined
// data-fragment CRC no longer matches meta.checksum even though the etag verdict still
// passes. Group mode must report the blob as corrupt with the crc-mismatch category.
TEST_F(BlobClientTestBase, CheckBlobsGroupModeDetectsCrcMismatch) {
  auto encodingArgs = getEncodingArgs();
  uint64_t crBlobSize = 2_MB;
  auto chainId = crChains_[0];
  auto blobId = storage::ChunkId(0, 0);

  std::vector<uint8_t> buf;
  generateRandomData(buf, 0, crBlobSize - 1);  // leaves padding > 0 in the last data fragment
  write(blobClient_.get(), chainId, blobId, 0, buf, crBlobSize, WRITE_NO_SPLIT);
  ASSERT_OK(
      encode(blobClient_.get(), chainId, blobId, crBlobSize, encodingArgs, ecTableId_, flat::ChainTableVersion(1)));

  storage::client::blob::BlobMeta meta;
  getBlobMeta(blobClient_.get(), chainId, blobId, meta);
  ASSERT_GT(meta.fragmentLength() * meta.dataFragments - meta.length, 0u);

  // Chain order lists data fragments first, so the first chain of the blob's EC chain list
  // holds data fragment #0. Compute it from the meta the same way checkBlobs does.
  auto blobChains = meta.ecChains(blobClient_->getMgmtdClient().getRoutingInfo());
  ASSERT_OK(blobChains);
  auto dataChain = (*blobChains)[0];
  auto fragmentChunkId = storage::client::blob::getChunkId(blobId, storage::client::blob::ECFragmentChunk);
  std::vector<uint8_t> corrupted(meta.fragmentLength(), 0xAB);
  overwriteFragment(&blobClient_->getRawClient(), dataChain, fragmentChunkId, corrupted, meta.etag);

  auto range = storage::client::blob::blobIdRange();
  auto checkOp = blobClient_->createCheckBlobsOp(chainId,
                                                 ecChains_,
                                                 storage::ChunkId(range.first),
                                                 storage::ChunkId(range.second),
                                                 1024);
  folly::coro::blockingWait(blobClient_->batchCheckBlobs({&checkOp, 1}, {}));
  ASSERT_OK(checkOp.result);
  ASSERT_TRUE(checkOp.result->blobs.empty());
  ASSERT_TRUE(checkOp.result->unverifiedBlobs.empty());
  ASSERT_EQ(checkOp.result->corruptBlobs.size(), 1u);
  ASSERT_EQ(checkOp.result->corruptBlobs.front().blobId, blobId);
  EXPECT_NE(checkOp.result->corruptBlobs.front().message.find("crc-mismatch"), std::string::npos)
      << checkOp.result->corruptBlobs.front().message;
}

// Remove a data fragment entirely while the meta stays: group mode must report the blob as
// corrupt with the missing-fragment category.
TEST_F(BlobClientTestBase, CheckBlobsGroupModeDetectsMissingFragment) {
  auto encodingArgs = getEncodingArgs();
  uint64_t crBlobSize = 2_MB;
  auto chainId = crChains_[0];
  auto blobId = storage::ChunkId(0, 0);

  std::vector<uint8_t> buf;
  generateRandomData(buf, 0, crBlobSize - 1);
  write(blobClient_.get(), chainId, blobId, 0, buf, crBlobSize, WRITE_NO_SPLIT);
  ASSERT_OK(
      encode(blobClient_.get(), chainId, blobId, crBlobSize, encodingArgs, ecTableId_, flat::ChainTableVersion(1)));

  storage::client::blob::BlobMeta meta;
  getBlobMeta(blobClient_.get(), chainId, blobId, meta);
  auto blobChains = meta.ecChains(blobClient_->getMgmtdClient().getRoutingInfo());
  ASSERT_OK(blobChains);
  auto dataChain = (*blobChains)[0];
  auto fragmentChunkId = storage::client::blob::getChunkId(blobId, storage::client::blob::ECFragmentChunk);
  auto removeOp =
      blobClient_->getRawClient().createRemoveOp(dataChain, fragmentChunkId, fragmentChunkId.incrementedAsBigEndian());
  auto removeRes = folly::coro::blockingWait(blobClient_->getRawClient().removeChunks({&removeOp, 1}, {}));
  ASSERT_OK(removeRes);

  auto range = storage::client::blob::blobIdRange();
  auto checkOp = blobClient_->createCheckBlobsOp(chainId,
                                                 ecChains_,
                                                 storage::ChunkId(range.first),
                                                 storage::ChunkId(range.second),
                                                 1024);
  folly::coro::blockingWait(blobClient_->batchCheckBlobs({&checkOp, 1}, {}));
  ASSERT_OK(checkOp.result);
  ASSERT_EQ(checkOp.result->corruptBlobs.size(), 1u);
  ASSERT_EQ(checkOp.result->corruptBlobs.front().blobId, blobId);
  EXPECT_NE(checkOp.result->corruptBlobs.front().message.find("missing-fragment"), std::string::npos)
      << checkOp.result->corruptBlobs.front().message;
}

// Group mode with a proper subset of the group's chains: every blob has a fragment on a
// chain we cannot observe this round, so all blobs land in unverifiedBlobs (not corruption).
TEST_F(BlobClientTestBase, CheckBlobsGroupModeUnverifiedWhenChainNotCovered) {
  auto encodingArgs = getEncodingArgs();
  uint64_t crBlobSize = 2_MB;
  uint64_t numBlobs = std::max((uint32_t)4, FLAGS_num_blobs);
  auto chainId = crChains_[0];

  for (uint64_t i = 0; i < numBlobs; i++) {
    auto blobId = storage::ChunkId(0, i);
    std::vector<uint8_t> buf;
    generateRandomData(buf, 0, folly::Random::rand32(1, crBlobSize));
    write(blobClient_.get(), chainId, blobId, 0, buf, crBlobSize, WRITE_NO_SPLIT);
    ASSERT_OK(
        encode(blobClient_.get(), chainId, blobId, crBlobSize, encodingArgs, ecTableId_, flat::ChainTableVersion(1)));
  }

  std::vector<flat::ChainId> partialChains(ecChains_.begin(), ecChains_.end() - 1);
  ASSERT_GE(partialChains.size(), 2u);

  auto range = storage::client::blob::blobIdRange();
  auto checkOp = blobClient_->createCheckBlobsOp(chainId,
                                                 partialChains,
                                                 storage::ChunkId(range.first),
                                                 storage::ChunkId(range.second),
                                                 1024);
  folly::coro::blockingWait(blobClient_->batchCheckBlobs({&checkOp, 1}, {}));
  ASSERT_OK(checkOp.result);
  ASSERT_TRUE(checkOp.result->blobs.empty());
  ASSERT_TRUE(checkOp.result->corruptBlobs.empty());
  ASSERT_EQ(checkOp.result->unverifiedBlobs.size(), numBlobs);
  ASSERT_TRUE(checkOp.result->failedEcChains.empty());  // unverified came from coverage, not listing failures
}

// Stop one EC chain so its listing fails: every blob's fragment on it cannot be observed,
// so blobs land in unverifiedBlobs instead of a corruption report, and the op still succeeds.
TEST_F(BlobClientTestBase, CheckBlobsGroupModeUnverifiedWhenChainFailsToList) {
  auto encodingArgs = getEncodingArgs();
  uint64_t crBlobSize = 2_MB;
  uint64_t numBlobs = std::max((uint32_t)4, FLAGS_num_blobs);
  auto chainId = crChains_[0];

  for (uint64_t i = 0; i < numBlobs; i++) {
    auto blobId = storage::ChunkId(0, i);
    std::vector<uint8_t> buf;
    generateRandomData(buf, 0, folly::Random::rand32(1, crBlobSize));
    write(blobClient_.get(), chainId, blobId, 0, buf, crBlobSize, WRITE_NO_SPLIT);
    ASSERT_OK(
        encode(blobClient_.get(), chainId, blobId, crBlobSize, encodingArgs, ecTableId_, flat::ChainTableVersion(1)));
  }

  auto stoppedChain = ecChains_.back();
  stopStorage(stoppedChain);
  SCOPE_EXIT { restartStorage(stoppedChain); };

  auto range = storage::client::blob::blobIdRange();
  auto checkOp = blobClient_->createCheckBlobsOp(chainId,
                                                 ecChains_,
                                                 storage::ChunkId(range.first),
                                                 storage::ChunkId(range.second),
                                                 1024);
  folly::coro::blockingWait(blobClient_->batchCheckBlobs({&checkOp, 1}, {}));
  ASSERT_OK(checkOp.result);
  ASSERT_TRUE(checkOp.result->blobs.empty());
  ASSERT_TRUE(checkOp.result->corruptBlobs.empty());
  ASSERT_EQ(checkOp.result->unverifiedBlobs.size(), numBlobs);
  ASSERT_EQ(checkOp.result->failedEcChains, std::vector<flat::ChainId>{stoppedChain});
}

// Read fast path (config read_fast_path): batchRead is served by two transaction-less
// batched rounds and falls back to the transaction path per IO when needed. Writes go
// through the regular CR path (direct_write_ec off) so the tests control whether a blob
// is CR or EC.
class BlobClientFastReadTest : public BlobClientTestBase {
 protected:
  BlobClientFastReadTest() {
    blobClientConfig_.set_read_fast_path(true);
    blobClientConfig_.set_direct_write_ec(false);
  }
};

// Exercise the public Blob backend with both transactional and fast reads. A zero-byte
// probe observes CR chunk metadata or EC BlobMeta, without a caller buffer or fragment IO.
class BlobClientEofProbeTest : public BlobClientTestBase, public ::testing::WithParamInterface<bool> {};

INSTANTIATE_TEST_SUITE_P(ReadFastPath, BlobClientEofProbeTest, ::testing::Bool());

TEST_P(BlobClientEofProbeTest, ZeroLengthReadReportsCrEcEmptyAndMissingBlobs) {
  blobClientConfig_.set_read_fast_path(GetParam());
  blobClientConfig_.set_direct_write_ec(false);
  constexpr uint32_t chunkSize = 64_KB;
  const auto chainId = crChains_.front();
  const auto crBlobId = storage::ChunkId(0, 100);
  const auto ecBlobId = storage::ChunkId(0, 101);
  const auto emptyBlobId = storage::ChunkId(0, 102);
  const auto missingBlobId = storage::ChunkId(0, 103);
  std::vector<uint8_t> crData(173, 0x35);
  std::vector<uint8_t> ecData(8193, 0x74);
  write(blobClient_.get(), chainId, crBlobId, 0, crData, chunkSize, WRITE_NO_FAULT_INJECTION | WRITE_NO_SPLIT);
  write(blobClient_.get(), chainId, ecBlobId, 0, ecData, chunkSize, WRITE_NO_FAULT_INJECTION | WRITE_NO_SPLIT);
  auto encodingArgs = getEncodingArgs();
  ASSERT_OK(
      encode(blobClient_.get(), chainId, ecBlobId, chunkSize, encodingArgs, ecTableId_, flat::ChainTableVersion(1)));
  write(blobClient_.get(), chainId, emptyBlobId, 0, crData, chunkSize, WRITE_NO_FAULT_INJECTION | WRITE_NO_SPLIT);
  auto truncate = blobClient_->createTruncateOp(chainId, emptyBlobId, 0, chunkSize);
  ASSERT_OK(folly::coro::blockingWait(blobClient_->truncateChunks({&truncate, 1}, {})));
  ASSERT_OK(truncate.result.lengthInfo);

  std::vector<uint8_t> prefix(16);
  std::vector<storage::client::ReadIO> reads;
  reads.push_back(blobClient_->createReadIO(chainId, crBlobId, 0, 0, nullptr, nullptr));
  reads.push_back(blobClient_->createReadIO(chainId, ecBlobId, 0, 0, nullptr, nullptr));
  reads.push_back(blobClient_->createReadIO(chainId, emptyBlobId, 0, 0, nullptr, nullptr));
  reads.push_back(blobClient_->createReadIO(chainId, missingBlobId, 0, 0, nullptr, nullptr));
  reads.push_back(blobClient_->createReadIO(chainId, crBlobId, 0, prefix.size(), prefix.data(), nullptr));
  // Empty intervals must not overlap the payload read, even with a supplied address.
  reads.push_back(blobClient_->createReadIO(chainId, crBlobId, 0, 0, prefix.data() + 1, nullptr));
  std::vector<storage::client::ReadIO *> failed;
  ASSERT_OK(folly::coro::blockingWait(blobClient_->batchRead({reads.data(), reads.size()}, {}, {}, &failed)));
  ASSERT_EQ(failed.size(), 1);
  EXPECT_EQ(failed.front(), &reads[3]);
  ASSERT_EQ(reads[3].statusCode(), StorageClientCode::kChunkNotFound);
  for (size_t i : {0u, 1u, 2u, 5u}) {
    ASSERT_OK(reads[i].result.lengthInfo);
    EXPECT_EQ(*reads[i].result.lengthInfo, 0);
    EXPECT_TRUE(reads[i].result.allocatedBuf.data.empty());
  }
  EXPECT_EQ(reads[0].result.chunkTotalLen, crData.size());
  EXPECT_EQ(reads[1].result.chunkTotalLen, ecData.size());
  EXPECT_EQ(reads[2].result.chunkTotalLen, 0);
  EXPECT_EQ(reads[5].result.chunkTotalLen, crData.size());
  ASSERT_OK(reads[4].result.lengthInfo);
  EXPECT_EQ(*reads[4].result.lengthInfo, prefix.size());
  EXPECT_TRUE(std::equal(prefix.begin(), prefix.end(), crData.begin()));

  // The exemption applies only to metadata probes: nonempty reads still need a destination.
  auto invalid = blobClient_->createReadIO(chainId, crBlobId, 0, 1, nullptr, nullptr);
  ASSERT_OK(folly::coro::blockingWait(blobClient_->read(invalid, {})));
  EXPECT_EQ(invalid.statusCode(), StorageClientCode::kInvalidArg);

  // An EC EOF probe must not depend on any data or parity fragment. Keep its CR
  // metadata chain healthy but make every EC server unavailable before probing.
  for (uint32_t i = crServers_; i < crServers_ + ecServers_; ++i) stopStorage(i);
  SCOPE_EXIT {
    for (uint32_t i = crServers_; i < crServers_ + ecServers_; ++i) restartStorage(i);
  };
  storage::client::ReadOptions options;
  options.retry().set_init_wait_time(100_ms);
  options.retry().set_max_wait_time(100_ms);
  options.retry().set_max_retry_time(100_ms);
  auto probe = blobClient_->createReadIO(chainId, ecBlobId, 0, 0, nullptr, nullptr);
  ASSERT_OK(folly::coro::blockingWait(blobClient_->read(probe, {}, options)));
  ASSERT_OK(probe.result.lengthInfo);
  EXPECT_EQ(*probe.result.lengthInfo, 0);
  EXPECT_EQ(probe.result.chunkTotalLen, ecData.size());
  EXPECT_TRUE(probe.result.allocatedBuf.data.empty());
}

TEST_F(BlobClientFastReadTest, ReadCrEcNotFound) {
  auto encodingArgs = getEncodingArgs();
  size_t crBlobSize = 2_MB;
  auto chainId = crChains_[0];

  std::vector<uint8_t> crData, ecData;
  generateRandomData(crData, 0, folly::Random::rand32(1, crBlobSize));
  generateRandomData(ecData, 0, folly::Random::rand32(1, crBlobSize));

  auto crBlobId = storage::ChunkId(0, 0);
  auto ecBlobId = storage::ChunkId(0, 1);
  auto missingBlobId = storage::ChunkId(0, 2);

  write(blobClient_.get(), chainId, crBlobId, 0, crData, crBlobSize, WRITE_NO_FAULT_INJECTION | WRITE_NO_SPLIT);
  write(blobClient_.get(), chainId, ecBlobId, 0, ecData, crBlobSize, WRITE_NO_FAULT_INJECTION | WRITE_NO_SPLIT);
  ASSERT_OK(
      encode(blobClient_.get(), chainId, ecBlobId, crBlobSize, encodingArgs, ecTableId_, flat::ChainTableVersion(1)));

  // One batch mixing a CR hit, an EC hit, a missing blob and a zero-length read: the
  // first three complete on the fast path, none of them may fall back spuriously.
  std::vector<uint8_t> readBuf(crBlobSize * 3 + 1, 1);
  auto reg = blobClient_->registerIOBuffer(readBuf.data(), readBuf.size());
  auto buffer = std::move(*reg);
  std::vector<storage::client::ReadIO> reads;
  reads.push_back(blobClient_->createReadIO(chainId, crBlobId, 0, crBlobSize, readBuf.data(), &buffer));
  reads.push_back(blobClient_->createReadIO(chainId, ecBlobId, 0, crBlobSize, readBuf.data() + crBlobSize, &buffer));
  reads.push_back(
      blobClient_->createReadIO(chainId, missingBlobId, 0, crBlobSize, readBuf.data() + 2 * crBlobSize, &buffer));
  reads.push_back(blobClient_->createReadIO(chainId, ecBlobId, 0, 0, readBuf.data() + 3 * crBlobSize, &buffer));

  folly::coro::blockingWait(blobClient_->batchRead({reads.begin(), reads.end()}, {}));

  ASSERT_OK(reads[0].result.lengthInfo);
  ASSERT_EQ(crData.size(), *reads[0].result.lengthInfo);
  verifyDataEquality(crData, std::vector<uint8_t>(readBuf.data(), readBuf.data() + crData.size()), 0, crData.size());

  ASSERT_OK(reads[1].result.lengthInfo);
  ASSERT_EQ(ecData.size(), *reads[1].result.lengthInfo);
  verifyDataEquality(ecData,
                     std::vector<uint8_t>(readBuf.data() + crBlobSize, readBuf.data() + crBlobSize + ecData.size()),
                     0,
                     ecData.size());

  // both data and meta missing: the fast path returns kChunkNotFound directly
  ASSERT_FALSE(reads[2].result.lengthInfo);
  ASSERT_EQ(StorageClientCode::kChunkNotFound, reads[2].result.lengthInfo.error().code());

  ASSERT_OK(reads[3].result.lengthInfo);
  ASSERT_EQ(0u, *reads[3].result.lengthInfo);

  // Random partial reads with fault injection: injected failures must fall back to the
  // transaction path and still return correct data.
  verifyRead(blobClient_.get(), chainId, crBlobId, crData);
  verifyRead(blobClient_.get(), chainId, ecBlobId, ecData);
}

TEST_F(BlobClientFastReadTest, ReadAcrossCrEcTransitions) {
  auto encodingArgs = getEncodingArgs();
  size_t crBlobSize = 2_MB;
  auto chainId = crChains_[0];
  auto blobId = storage::ChunkId(0, 0);

  std::vector<uint8_t> blobData;
  for (int iter = 0; iter < 3; iter++) {
    generateRandomData(blobData, 0, folly::Random::rand32(1, crBlobSize));
    write(blobClient_.get(), chainId, blobId, 0, blobData, crBlobSize);
    verifyRead(blobClient_.get(), chainId, blobId, blobData);
    ASSERT_OK(
        encode(blobClient_.get(), chainId, blobId, crBlobSize, encodingArgs, ecTableId_, flat::ChainTableVersion(1)));
    verifyRead(blobClient_.get(), chainId, blobId, blobData);
  }
}

TEST_F(BlobClientFastReadTest, FallbackOnReconstruct) {
  auto encodingArgs = getEncodingArgs();
  size_t crBlobSize = 2_MB;
  auto chainId = crChains_[0];
  auto blobId = storage::ChunkId(0, 0);

  std::vector<uint8_t> blobData;
  generateRandomData(blobData, 0, folly::Random::rand32(1, crBlobSize));
  write(blobClient_.get(), chainId, blobId, 0, blobData, crBlobSize, WRITE_NO_FAULT_INJECTION | WRITE_NO_SPLIT);
  ASSERT_OK(
      encode(blobClient_.get(), chainId, blobId, crBlobSize, encodingArgs, ecTableId_, flat::ChainTableVersion(1)));
  verifyRead(blobClient_.get(), chainId, blobId, blobData);

  // With an EC chain down the fast path cannot serve reads that touch it (it does no
  // reconstruction) and must fall back — passing the cached BlobMeta as a hint — while
  // reads that miss the dead chain still complete on the fast path. The fragment->chain
  // mapping is per-blob (shuffleSeed), so ask the blob meta which chain hosts data
  // fragment 0: every full read covers it, guaranteeing the fallback actually triggers
  // (a random pick out of ecChains_ could land on a parity chain no read touches).
  auto listBlobs = blobClient_->createListECBlobs(chainId, blobId, blobId.incrementedAsBigEndian(), 1);
  folly::coro::blockingWait(blobClient_->listECBlobs({&listBlobs, 1}, {}));
  ASSERT_OK(listBlobs.result);
  ASSERT_EQ(1, listBlobs.result->blobs.size());
  auto fragChains = listBlobs.result->blobs[0].blobMeta.ecChains(blobClient_->getMgmtdClient().getRoutingInfo());
  ASSERT_OK(fragChains);
  auto ecChain = fragChains->front();
  stopStorage(ecChain);
  verifyRead(blobClient_.get(), chainId, blobId, blobData);

  restartStorage(ecChain);
  verifyRead(blobClient_.get(), chainId, blobId, blobData);
}

TEST_F(BlobClientFastReadTest, ConcurrentReadWhileRewrite) {
  auto encodingArgs = getEncodingArgs();
  size_t crBlobSize = 1_MB;
  auto chainId = crChains_[0];
  auto blobId = storage::ChunkId(0, 0);

  // The writer keeps rewriting the FULL blob content (then encoding it), so at any
  // instant the blob content equals exactly one version; a racing full read must return
  // one of them. Exercises the fast-path etag checks and the stale-hint fallback across
  // CR<->EC transitions.
  constexpr size_t kNumVersions = 4;
  std::vector<std::vector<uint8_t>> versions(kNumVersions);
  for (auto &version : versions) {
    generateRandomData(version, 0, crBlobSize);
  }
  write(blobClient_.get(), chainId, blobId, 0, versions[0], crBlobSize, WRITE_NO_FAULT_INJECTION | WRITE_NO_SPLIT);

  std::atomic<bool> done = false;
  std::jthread writer([&]() {
    for (size_t i = 0; i < kNumVersions; i++) {
      write(blobClient_.get(), chainId, blobId, 0, versions[i], crBlobSize, WRITE_NO_FAULT_INJECTION | WRITE_NO_SPLIT);
      auto res =
          encode(blobClient_.get(), chainId, blobId, crBlobSize, encodingArgs, ecTableId_, flat::ChainTableVersion(1));
      boost::ignore_unused(res);  // may conflict with racing reads' retries; content is what matters
    }
    done = true;
  });

  std::vector<uint8_t> data(crBlobSize, 1);
  auto regRead = blobClient_->registerIOBuffer(data.data(), data.size());
  while (!done) {
    auto readIO = blobClient_->createReadIO(chainId, blobId, 0, data.size(), data.data(), &*regRead);
    folly::coro::blockingWait(blobClient_->read(readIO, {}, {}));
    ASSERT_OK(readIO.result.lengthInfo);
    ASSERT_EQ(crBlobSize, *readIO.result.lengthInfo);
    bool matched = false;
    for (auto &version : versions) {
      if (std::equal(data.begin(), data.end(), version.begin())) {
        matched = true;
        break;
      }
    }
    ASSERT_TRUE(matched) << "read returned content matching no written version" << STACK_TRACE;
  }
}

// The 8+2 layout uses the rotation-equivalent shuffle seed table on writes.
// Check that encoding persists a seed from kRotationSeedTables, decoding succeeds,
// and the reader reconstructs the contiguous chain block rotated left by the seed's offset.
// Both the getECChains lookup with std::rotate and a full shuffle produce this order,
// so the assertion holds for either read path. TestShuffle.RotationSeedTable checks
// byte-for-byte equivalence between rotation and the full shuffle.
class BlobClientRotationShuffleTest : public BlobClientTestBase {
 protected:
  BlobClientRotationShuffleTest()
      : BlobClientTestBase(2 /*cr*/, 8 /*data*/, 2 /*parity*/) {}
};

TEST_F(BlobClientRotationShuffleTest, EncodeWritesRotationSeedAndReadsBack) {
  auto encodingArgs = getEncodingArgs();
  size_t crBlobSize = 2_MB;
  auto chainId = crChains_[0];
  auto blobId = storage::ChunkId(0, 0);

  std::vector<uint8_t> blobData;
  generateRandomData(blobData, 0, folly::Random::rand32(1, crBlobSize));
  write(blobClient_.get(), chainId, blobId, 0, blobData, crBlobSize, WRITE_NO_FAULT_INJECTION | WRITE_NO_SPLIT);
  ASSERT_OK(
      encode(blobClient_.get(), chainId, blobId, crBlobSize, encodingArgs, ecTableId_, flat::ChainTableVersion(1)));
  verifyRead(blobClient_.get(), chainId, blobId, blobData);

  auto listBlobs = blobClient_->createListECBlobs(chainId, blobId, blobId.incrementedAsBigEndian(), 1);
  folly::coro::blockingWait(blobClient_->listECBlobs({&listBlobs, 1}, {}));
  ASSERT_OK(listBlobs.result);
  ASSERT_EQ(1, listBlobs.result->blobs.size());

  const auto &meta = listBlobs.result->blobs[0].blobMeta;
  EXPECT_NE(0u, meta.shuffleSeed);
  auto offset = storage::client::blob::shuffleSeedRotationOffset(10, meta.shuffleSeed);
  ASSERT_TRUE(offset.has_value()) << "expected an 8+2 rotation seed, got " << meta.shuffleSeed;

  auto routing = blobClient_->getMgmtdClient().getRoutingInfo();
  auto fragChains = meta.ecChains(routing);
  ASSERT_OK(fragChains);
  auto baseChains = storage::client::blob::getECChains(*routing->raw(),
                                                       meta.ecTableId,
                                                       meta.ecTableVersion,
                                                       meta.ecChainStart,
                                                       10,
                                                       0);
  ASSERT_OK(baseChains);
  ASSERT_EQ(10u, fragChains->size());
  std::rotate(baseChains->begin(), baseChains->begin() + *offset % baseChains->size(), baseChains->end());
  EXPECT_TRUE(*baseChains == *fragChains)
      << "read-side chain order must equal the contiguous slice left-rotated by " << *offset;
}

// BlobDirectory over the blob backend: the index namespace
// (0x04, inline) routes to the backend's raw CR client, data chunks stay on the blob
// client — with direct_write_ec on, full data chunks may commit straight in EC form,
// which only the blob client can read back.
TEST_F(BlobClientTestBase, BlobDirectoryOverBlobBackend) {
  constexpr uint32_t kChunkSize = 4096;
  const meta::InodeId dir(0x1122334455667788);
  const flat::UserInfo user{};
  std::vector<uint32_t> chainIndexes(crChains_.size());
  std::iota(chainIndexes.begin(), chainIndexes.end(), 1);  // layout chain indexes are 1-based
  const auto layout = meta::Layout::newChainList(crTableId_, flat::ChainTableVersion(1), kChunkSize, chainIndexes);

  auto stagingPool = net::RDMABufPool::create(kChunkSize, 4);
  blobdir::BlobDirectory blobDir(blobClient_, stagingPool);

  // 2.5 chunks: two full chunks (direct-EC candidates) plus a partial CR tail
  std::vector<uint8_t> payload(2 * kChunkSize + kChunkSize / 2);
  for (size_t i = 0; i < payload.size(); i++) {
    payload[i] = uint8_t(i * 131 + 7);
  }
  std::vector<uint8_t> ioMem = payload;
  auto reg = blobClient_->registerIOBuffer(ioMem.data(), ioMem.size());
  ASSERT_OK(reg);
  auto ioBuf = std::move(*reg);

  ASSERT_OK(folly::coro::blockingWait(hf3fs::tests::putBlob(blobDir,
                                                            user,
                                                            dir,
                                                            layout,
                                                            "over-blob",
                                                            blobdir::BlobDirectory::PutMode::kFailIfExists,
                                                            ioMem.data(),
                                                            ioMem.size(),
                                                            &ioBuf)));

  // stat and list answer from the inline index — unreachable through the blob client's
  // own paths, so a wrong routing fails here with kInvalidArg
  auto attr = folly::coro::blockingWait(blobDir.statBlob(user, dir, layout, "over-blob"));
  ASSERT_OK(attr);
  ASSERT_TRUE(attr->has_value());
  ASSERT_EQ((*attr)->length, payload.size());

  auto listed = folly::coro::blockingWait(blobDir.listBlobs(user, dir, layout));
  ASSERT_OK(listed);
  ASSERT_EQ(listed->size(), 1);
  ASSERT_EQ((*listed)[0].name, "over-blob");
  ASSERT_EQ((*listed)[0].length, payload.size());

  // data reads go through the blob client (CR or EC form transparently), pinned to the
  // stat'd generation
  std::fill(ioMem.begin(), ioMem.end(), 0);
  auto n = folly::coro::blockingWait(
      blobDir.readBlob(user, dir, layout, "over-blob", **attr, 0, ioMem.data(), ioMem.size(), &ioBuf));
  ASSERT_OK(n);
  ASSERT_EQ(*n, payload.size());
  ASSERT_TRUE(std::equal(payload.begin(), payload.end(), ioMem.begin())) << STACK_TRACE;

  // removal: the index unlink via the raw client, the generation cleanup via the blob
  // client's logical deletion (covers EC fragments and MetaChunks)
  auto removed = folly::coro::blockingWait(blobDir.removeBlob(user, dir, layout, "over-blob"));
  ASSERT_OK(removed);
  ASSERT_TRUE(*removed);
  auto gone = folly::coro::blockingWait(blobDir.statBlob(user, dir, layout, "over-blob"));
  ASSERT_OK(gone);
  ASSERT_FALSE(gone->has_value());

  // the GC tombstone sweep drains both namespaces on every chain
  ASSERT_OK(folly::coro::blockingWait(hf3fs::tests::putBlob(blobDir,
                                                            user,
                                                            dir,
                                                            layout,
                                                            "sweep",
                                                            blobdir::BlobDirectory::PutMode::kFailIfExists,
                                                            ioMem.data(),
                                                            100,
                                                            &ioBuf)));
  auto nonEmpty = folly::coro::blockingWait(blobDir.containsAnyBlob(user, dir, layout));
  ASSERT_OK(nonEmpty);
  ASSERT_TRUE(*nonEmpty);
  auto swept = folly::coro::blockingWait(blobDir.removeDirChunks(user, dir, layout));
  ASSERT_OK(swept);
  ASSERT_GE(*swept, 2);  // "sweep"'s index + data chunk, plus any best-effort leftovers
  auto empty = folly::coro::blockingWait(blobDir.containsAnyBlob(user, dir, layout));
  ASSERT_OK(empty);
  ASSERT_FALSE(*empty);
}

// BlobDirectory over the plain CR client: single- and multi-chunk puts commit data
// chunk 0 and the index in one atomic same-chain batch. Also
// verifies the batch's failure atomicity: an O_EXCL name conflict aborts the data op
// with it, leaving no chunk of the losing generation behind.
TEST_F(BlobClientTestBase, BlobDirectoryCombinedCommitOverCR) {
  constexpr uint32_t kChunkSize = 4096;
  const meta::InodeId dir(0x2233445566778899);
  const flat::UserInfo user{};
  std::vector<uint32_t> chainIndexes(crChains_.size());
  std::iota(chainIndexes.begin(), chainIndexes.end(), 1);
  const auto layout = meta::Layout::newChainList(crTableId_, flat::ChainTableVersion(1), kChunkSize, chainIndexes);

  storage::client::StorageClient::Config crConfig;
  crConfig.retry().set_init_wait_time(1_s);
  crConfig.retry().set_max_wait_time(1_s);
  auto crClient =
      storage::client::StorageClient::create(ClientId::random(), crConfig, *client_->mgmtd_client(), &exec_);
  ASSERT_NE(crClient, nullptr);
  SCOPE_EXIT { crClient->stop(); };

  auto stagingPool = net::RDMABufPool::create(kChunkSize, 4);
  blobdir::BlobDirectory blobDir(crClient, stagingPool);

  std::vector<uint8_t> ioMem(3 * kChunkSize);
  auto reg = crClient->registerIOBuffer(ioMem.data(), ioMem.size());
  ASSERT_OK(reg);
  auto ioBuf = std::move(*reg);

  // partial chunk 0, exactly one full chunk (no EC carve-out on the CR client — the
  // fused batch handles full chunks too), and a multi-chunk blob whose commit still
  // fuses chunk 0 with the index
  size_t n = 0;
  for (size_t size : {size_t(100), size_t(kChunkSize), size_t(2 * kChunkSize + 17)}) {
    for (size_t i = 0; i < size; i++) {
      ioMem[i] = uint8_t(i * 31 + n);
    }
    std::vector<uint8_t> payload(ioMem.begin(), ioMem.begin() + size);
    auto name = fmt::format("fused-{}", n++);
    ASSERT_OK(folly::coro::blockingWait(hf3fs::tests::putBlob(blobDir,
                                                              user,
                                                              dir,
                                                              layout,
                                                              name,
                                                              blobdir::BlobDirectory::PutMode::kFailIfExists,
                                                              ioMem.data(),
                                                              size,
                                                              &ioBuf)));
    auto attr = folly::coro::blockingWait(blobDir.statBlob(user, dir, layout, name));
    ASSERT_OK(attr);
    ASSERT_TRUE(attr->has_value());
    ASSERT_EQ((*attr)->length, size);
    std::fill(ioMem.begin(), ioMem.end(), 0);
    auto read = folly::coro::blockingWait(
        blobDir.readBlob(user, dir, layout, name, **attr, 0, ioMem.data(), ioMem.size(), &ioBuf));
    ASSERT_OK(read);
    ASSERT_EQ(*read, size);
    ASSERT_TRUE(std::equal(payload.begin(), payload.end(), ioMem.begin())) << STACK_TRACE;
  }

  // O_EXCL conflict: the fused batch aborts as a whole — the losing generation's data
  // chunk 0 never lands on storage
  auto session = folly::coro::blockingWait(
      blobDir.beginPut(user, dir, layout, "fused-0", blobdir::BlobDirectory::PutMode::kFailIfExists));
  ASSERT_OK(session);
  const auto losingUuid = session->putUuid();
  ASSERT_OK(folly::coro::blockingWait(session->write(0, ioMem.data(), 100, &ioBuf)));
  auto conflict = folly::coro::blockingWait(session->commit());
  ASSERT_TRUE(conflict.hasError());
  ASSERT_TRUE(blobdir::BlobDirectory::isAlreadyExists(conflict.error().code())) << conflict.error().describe();
  auto leftovers = folly::coro::blockingWait(hf3fs::tests::sweepGeneration(*crClient, user, dir, layout, losingUuid));
  ASSERT_OK(leftovers);
  ASSERT_EQ(*leftovers, 0);
}

// A full chunk 0 on the blob backend takes the direct-EC carve-out: the commit writes it
// once, in the data phase before the index CAS loop, so a
// conflicted replace retries only the index and never re-puts chunk 0 — which would
// demote the EC blob to CR form. The EC-form assertion below is exactly that proof: a
// second put of the same full chunk restores to CR and drops the BlobMeta.
TEST_F(BlobClientTestBase, BlobDirectoryDirectECCommitSurvivesCasRetry) {
  const auto chunkSize = uint32_t(ecData_ << 20);  // the DirectWriteEC geometry: divisible into EC fragments
  const meta::InodeId dir(0x3344556677889900);
  const flat::UserInfo user{};
  std::vector<uint32_t> chainIndexes(crChains_.size());
  std::iota(chainIndexes.begin(), chainIndexes.end(), 1);
  const auto layout = meta::Layout::newChainList(crTableId_, flat::ChainTableVersion(1), chunkSize, chainIndexes);

  auto stagingPool = net::RDMABufPool::create(chunkSize, 2);
  blobdir::BlobDirectory blobDir(blobClient_, stagingPool);

  std::vector<uint8_t> ioMem(chunkSize);
  auto reg = blobClient_->registerIOBuffer(ioMem.data(), ioMem.size());
  ASSERT_OK(reg);
  auto ioBuf = std::move(*reg);

  // gen1, then a competing replace rebinds the name to gen2 — the session below still
  // holds gen1 as its hint, the FUSE stale-pin shape
  for (size_t i = 0; i < 200; i++) {
    ioMem[i] = uint8_t(i + 1);
  }
  ASSERT_OK(folly::coro::blockingWait(hf3fs::tests::putBlob(blobDir,
                                                            user,
                                                            dir,
                                                            layout,
                                                            "ec-cas",
                                                            blobdir::BlobDirectory::PutMode::kFailIfExists,
                                                            ioMem.data(),
                                                            100,
                                                            &ioBuf)));
  auto gen1 = folly::coro::blockingWait(blobDir.statBlob(user, dir, layout, "ec-cas"));
  ASSERT_OK(gen1);
  ASSERT_TRUE(gen1->has_value());
  ASSERT_OK(folly::coro::blockingWait(hf3fs::tests::putBlob(blobDir,
                                                            user,
                                                            dir,
                                                            layout,
                                                            "ec-cas",
                                                            blobdir::BlobDirectory::PutMode::kReplace,
                                                            ioMem.data(),
                                                            200,
                                                            &ioBuf)));
  auto gen2 = folly::coro::blockingWait(blobDir.statBlob(user, dir, layout, "ec-cas"));
  ASSERT_OK(gen2);
  ASSERT_TRUE(gen2->has_value());

  // the racing replace: stale hint + a full-chunk payload (the direct-EC carve-out)
  auto session = folly::coro::blockingWait(
      blobDir.beginPut(user, dir, layout, "ec-cas", blobdir::BlobDirectory::PutMode::kReplace, **gen1, true));
  ASSERT_OK(session);
  std::vector<uint8_t> payload(chunkSize);
  for (size_t i = 0; i < payload.size(); i++) {
    payload[i] = uint8_t(i * 13 + 5);
  }
  std::memcpy(ioMem.data(), payload.data(), payload.size());
  ASSERT_OK(folly::coro::blockingWait(session->write(0, ioMem.data(), payload.size(), &ioBuf)));
  // one CAS round lost against gen2 (the rejection carries gen2's etag), then success
  ASSERT_OK(folly::coro::blockingWait(session->commit()));

  auto attr = folly::coro::blockingWait(blobDir.statBlob(user, dir, layout, "ec-cas"));
  ASSERT_OK(attr);
  ASSERT_TRUE(attr->has_value());
  ASSERT_EQ((*attr)->putUuid, session->putUuid());
  ASSERT_EQ((*attr)->length, payload.size());
  std::fill(ioMem.begin(), ioMem.end(), 0);
  auto n = folly::coro::blockingWait(
      blobDir.readBlob(user, dir, layout, "ec-cas", **attr, 0, ioMem.data(), ioMem.size(), &ioBuf));
  ASSERT_OK(n);
  ASSERT_EQ(*n, payload.size());
  ASSERT_TRUE(std::equal(payload.begin(), payload.end(), ioMem.begin())) << STACK_TRACE;

  // chunk 0 kept its EC form (BlobMeta present): written exactly once, by the data phase
  auto chunk0 = blobdir::BlobDirectory::dataChunkId(dir, session->putUuid(), 0);
  ASSERT_OK(chunk0);
  bool foundChunk0 = false;
  for (auto chainId : crChains_) {
    auto range = storage::client::blob::blobIdRange();
    auto list = folly::coro::blockingWait(blobClient_->listBlobs(chainId, range.first, range.second, 1000));
    ASSERT_OK(list);
    for (auto &blob : list->blobs) {
      if (blob.blobId == *chunk0) {
        ASSERT_TRUE(blob.blobMeta.has_value()) << "chunk 0 was demoted to CR form by a re-put" << STACK_TRACE;
        foundChunk0 = true;
      }
    }
  }
  ASSERT_TRUE(foundChunk0) << STACK_TRACE;

  // the displaced gen2 was cleaned by our commit — the stale pin returns StaleVersion
  std::vector<uint8_t> staleBuf(16);
  auto stale = folly::coro::blockingWait(
      blobDir.readBlob(user, dir, layout, "ec-cas", **gen2, 0, ioMem.data(), staleBuf.size(), &ioBuf));
  ASSERT_TRUE(stale.hasError());
  ASSERT_EQ(stale.error().code(), StorageClientCode::kStaleVersion) << stale.error().describe();
}

}  // namespace hf3fs::testing
