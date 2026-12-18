#include <cstring>
#include <folly/executors/ManualExecutor.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <gtest/gtest.h>
#include <span>
#include <vector>

#include "client/mgmtd/ICommonMgmtdClient.h"
#include "client/storage/StorageClient.h"
#include "client/storage/StorageClientImpl.h"
#include "common/net/Client.h"
#include "fbs/storage/Common.h"
#include "fmt/core.h"
#include "gtest/gtest.h"
#include "tests/GtestHelpers.h"
#include "tests/common/net/ib/SetupIB.h"
#include "tests/lib/Helper.h"
#include "tests/lib/UnitTestFabric.h"

namespace hf3fs::storage::client {
namespace {

using namespace hf3fs::test;

class TestStorageClientInterface : public UnitTestFabric, public ::testing::TestWithParam<SystemSetupConfig> {
 protected:
  TestStorageClientInterface()
      : UnitTestFabric(GetParam()) {}

  void SetUp() override {
    net::test::SetupIB::SetUpTestSuite();
    ASSERT_TRUE(setUpStorageSystem());

    clientConfig_.retry().set_init_wait_time(30_s);
    clientConfig_.retry().set_max_wait_time(30_s);
    clientConfig_.retry().set_max_retry_time(30_s);
  }

  void TearDown() override { tearDownStorageSystem(); }
};

TEST_P(TestStorageClientInterface, Write) {
  // register a block of memory
  std::vector<uint8_t> memoryBlock(setupConfig_.chunk_size(), 0xFF);
  auto regRes = storageClient_->registerIOBuffer(&memoryBlock[0], memoryBlock.size());
  ASSERT_OK(regRes);

  // create write IO

  auto ioBuffer = std::move(*regRes);
  auto chainId = firstChainId_;
  ChunkId chunkId(1 /*high*/, 1 /*low*/);

  for (bool bypassDiskIO : {true, false}) {
    auto writeIO = storageClient_->createWriteIO(chainId,
                                                 chunkId,
                                                 0 /*offset*/,
                                                 setupConfig_.chunk_size() /*length*/,
                                                 setupConfig_.chunk_size() /*chunkSize*/,
                                                 &memoryBlock[0],
                                                 &ioBuffer);

    WriteOptions options;
    options.debug().set_bypass_disk_io(bypassDiskIO);
    folly::coro::blockingWait(storageClient_->write(writeIO, flat::UserInfo(), options));

    ASSERT_OK(writeIO.result.lengthInfo);
    ASSERT_EQ(writeIO.length, writeIO.result.lengthInfo.value());
  }

  if (setupConfig_.client_impl_type() != StorageClient::ImplementationType::Blob) {
    QueryChunkReq req;
    req.chainId = firstChainId_;
    req.chunkId = chunkId;
    auto result = folly::coro::blockingWait(storageClient_->queryChunk(req));
    ASSERT_OK(result);
    XLOGF(INFO, "chunk info {}", serde::toJsonString(*result, false, true));
  }
}

TEST_P(TestStorageClientInterface, BatchWrite) {
  // register a block of memory
  size_t numWriteIOs = 3;
  std::vector<uint8_t> memoryBlock(setupConfig_.chunk_size() * numWriteIOs, 0xFF);
  auto regRes = storageClient_->registerIOBuffer(&memoryBlock[0], memoryBlock.size());
  ASSERT_OK(regRes);

  // create write IOs

  auto ioBuffer = std::move(*regRes);

  for (bool bypassDiskIO : {true, false}) {
    std::vector<WriteIO> writeIOs;

    for (size_t writeIndex = 0; writeIndex < numWriteIOs; writeIndex++) {
      auto chainId = firstChainId_;
      ChunkId chunkId(1 /*high*/, writeIndex /*low*/);
      auto writeIO = storageClient_->createWriteIO(chainId,
                                                   chunkId,
                                                   0 /*offset*/,
                                                   setupConfig_.chunk_size() /*length*/,
                                                   setupConfig_.chunk_size() /*chunkSize*/,
                                                   &memoryBlock[writeIndex * setupConfig_.chunk_size()],
                                                   &ioBuffer);
      writeIOs.push_back(std::move(writeIO));
    }

    WriteOptions options;
    options.debug().set_bypass_disk_io(bypassDiskIO);
    folly::coro::blockingWait(storageClient_->batchWrite(writeIOs, flat::UserInfo(), options));

    for (const auto &writeIO : writeIOs) {
      ASSERT_OK(writeIO.result.lengthInfo);
      ASSERT_EQ(writeIO.length, writeIO.result.lengthInfo.value());
    }
  }
}

TEST_P(TestStorageClientInterface, BatchWriteNew) {
  // register a block of memory
  size_t numWriteIOs = 3;
  std::vector<uint8_t> memoryBlock(setupConfig_.chunk_size() * numWriteIOs, 0xFF);
  auto regRes = storageClient_->registerIOBuffer(&memoryBlock[0], memoryBlock.size());
  ASSERT_OK(regRes);

  // create write IOs

  auto ioBuffer = std::move(*regRes);

  for (bool bypassDiskIO : {true, false}) {
    std::vector<WriteIO> writeIOs;

    for (size_t writeIndex = 0; writeIndex < numWriteIOs; writeIndex++) {
      auto chainId = firstChainId_;
      ChunkId chunkId(1 /*high*/, writeIndex /*low*/);
      auto writeIO = storageClient_->createWriteIO(chainId,
                                                   chunkId,
                                                   0 /*offset*/,
                                                   setupConfig_.chunk_size() /*length*/,
                                                   setupConfig_.chunk_size() /*chunkSize*/,
                                                   &memoryBlock[writeIndex * setupConfig_.chunk_size()],
                                                   &ioBuffer);
      writeIOs.push_back(std::move(writeIO));
    }

    WriteOptions options;
    options.debug().set_bypass_disk_io(bypassDiskIO);
    folly::coro::blockingWait(storageClient_->batchWrite(writeIOs, flat::UserInfo(), options));

    for (const auto &writeIO : writeIOs) {
      ASSERT_OK(writeIO.result.lengthInfo);
      ASSERT_EQ(writeIO.length, writeIO.result.lengthInfo.value());
    }
  }
}

TEST_P(TestStorageClientInterface, BatchWriteInlineChunk) {
  if (setupConfig_.client_impl_type() == StorageClient::ImplementationType::InMem) {
    GTEST_SKIP();
  }

  // todo: fix this
  if (setupConfig_.client_impl_type() == StorageClient::ImplementationType::Blob) {
    GTEST_SKIP();
  }

  // register a block of memory
  size_t numWriteIOs = 3;
  size_t length = 256;
  std::vector<uint8_t> memoryBlock(length * numWriteIOs, 0xFF);
  auto regRes = storageClient_->registerIOBuffer(&memoryBlock[0], memoryBlock.size());
  ASSERT_OK(regRes);

  // create write IOs

  auto ioBuffer = std::move(*regRes);

  for (bool bypassDiskIO : {true, false}) {
    std::vector<WriteIO> writeIOs;

    for (size_t writeIndex = 0; writeIndex < numWriteIOs; writeIndex++) {
      auto chainId = firstChainId_;
      ChunkId chunkId(1 /*high*/, writeIndex /*low*/);
      auto writeIO = storageClient_->createWriteIO(chainId,
                                                   chunkId,
                                                   0 /*offset*/,
                                                   length /*length*/,
                                                   setupConfig_.chunk_size() /*chunkSize*/,
                                                   &memoryBlock[writeIndex * length],
                                                   &ioBuffer,
                                                   UpdateFlags::InlineChunk /*flags*/,
                                                   "" /*expectedTag*/,
                                                   "" /*desiredTag*/);
      writeIOs.push_back(std::move(writeIO));
    }

    WriteOptions options;
    options.debug().set_bypass_disk_io(bypassDiskIO);
    folly::coro::blockingWait(storageClient_->batchWrite(writeIOs, flat::UserInfo(), options));

    for (const auto &writeIO : writeIOs) {
      ASSERT_OK(writeIO.result.lengthInfo);
      ASSERT_EQ(writeIO.length, writeIO.result.lengthInfo.value());
    }
  }

  std::vector<std::vector<uint8_t>> chunkData(numWriteIOs);
  ASSERT_TRUE(readFromChunks(firstChainId_, ChunkId(1, 0), ChunkId(1, numWriteIOs), chunkData, 0, length));
  ASSERT_EQ(chunkData.size(), numWriteIOs);
  for (auto &data : chunkData) {
    ASSERT_EQ(data.size(), length);
    ASSERT_TRUE(std::all_of(data.begin(), data.end(), [](uint8_t c) { return c == 0xFF; }));
  }

  if (setupConfig_.client_impl_type() == StorageClient::ImplementationType::InMem) return;

  auto listOp = storageClient_->createListChunksOp(firstChainId_, ChunkId(1, 0), ChunkId(1, numWriteIOs), 100);
  folly::coro::blockingWait(storageClient_->listChunks({&listOp, 1}, flat::UserInfo()));
  ASSERT_OK(listOp.result.statusCode);
  ASSERT_EQ(listOp.result.chunkMetaVec.size(), numWriteIOs);
  for (auto &meta : listOp.result.chunkMetaVec) {
    ASSERT_EQ(meta.inlineData.size(), length);
    ASSERT_TRUE(std::all_of(meta.inlineData.begin(), meta.inlineData.end(), [](uint8_t c) { return c == 0xFF; }));
  }

  // getAllChunkMetadata deliberately omits inlineData (see ChunkEngine::getAllMetadata, "for sync
  // performance"), unlike listChunks above. Pin down that asymmetry: callers that need the inline
  // payload must use listChunks.
  auto routingInfo = getRoutingInfo();
  ASSERT_TRUE(routingInfo);
  auto chainInfo = routingInfo->getChain(firstChainId_);
  ASSERT_TRUE(chainInfo);

  for (const auto &targetInfo : chainInfo->targets) {
    auto chunkMetaVec =
        folly::coro::blockingWait(storageClient_->getAllChunkMetadata(firstChainId_, targetInfo.targetId));
    ASSERT_OK(chunkMetaVec);
    ASSERT_EQ(chunkMetaVec->size(), numWriteIOs);
    for (const auto &meta : *chunkMetaVec) {
      // The chunks are the same inline chunks listed above: length is reported, payload is not.
      ASSERT_EQ(meta.length, length);
      ASSERT_TRUE(meta.inlineData.empty());
    }
  }
}

TEST_P(TestStorageClientInterface, WritePutChunk) {
  auto chunkSize = setupConfig_.chunk_size();

  // Step 1: Write a full chunk with normal write (data = 0xAA).
  std::vector<uint8_t> fullData(chunkSize, 0xAA);
  auto regRes = storageClient_->registerIOBuffer(fullData.data(), fullData.size());
  ASSERT_OK(regRes);
  auto writeBuffer = std::move(*regRes);

  auto chainId = firstChainId_;
  ChunkId chunkId(1 /*high*/, 100 /*low*/);

  auto writeIO = storageClient_->createWriteIO(chainId,
                                               chunkId,
                                               0 /*offset*/,
                                               chunkSize /*length*/,
                                               chunkSize /*chunkSize*/,
                                               fullData.data(),
                                               &writeBuffer);
  folly::coro::blockingWait(storageClient_->write(writeIO, flat::UserInfo()));
  ASSERT_OK(writeIO.result.lengthInfo);
  ASSERT_EQ(chunkSize, writeIO.result.lengthInfo.value());

  // Step 2: Overwrite with PutChunk flag using shorter data (half chunk, data = 0xBB).
  // PutChunk means: the chunk is fully replaced, so the resulting chunk length should be halfLen,
  // NOT chunkSize. Old data beyond halfLen is discarded.
  uint32_t halfLen = chunkSize / 2;
  std::vector<uint8_t> putData(halfLen, 0xBB);
  auto regRes2 = storageClient_->registerIOBuffer(putData.data(), putData.size());
  ASSERT_OK(regRes2);
  auto putBuffer = std::move(*regRes2);

  auto putIO = storageClient_->createWriteIO(chainId,
                                             chunkId,
                                             0 /*offset*/,
                                             halfLen /*length*/,
                                             chunkSize /*chunkSize*/,
                                             putData.data(),
                                             &putBuffer,
                                             UpdateFlags::PutChunk /*flags*/,
                                             "" /*expectedTag*/,
                                             "" /*desiredTag*/);
  folly::coro::blockingWait(storageClient_->write(putIO, flat::UserInfo()));
  ASSERT_OK(putIO.result.lengthInfo);
  ASSERT_EQ(halfLen, putIO.result.lengthInfo.value());

  // Step 3: Read back the chunk and verify:
  // - The returned length should be halfLen (not chunkSize), because PutChunk replaces the chunk.
  // - The data should be 0xBB for [0, halfLen).
  std::vector<uint8_t> readData(chunkSize, 0x00);
  auto regRes3 = storageClient_->registerIOBuffer(readData.data(), readData.size());
  ASSERT_OK(regRes3);
  auto readBuffer = std::move(*regRes3);

  auto readIO =
      storageClient_->createReadIO(chainId, chunkId, 0 /*offset*/, chunkSize /*length*/, readData.data(), &readBuffer);
  folly::coro::blockingWait(storageClient_->read(readIO, flat::UserInfo()));
  ASSERT_OK(readIO.result.lengthInfo);
  ASSERT_EQ(halfLen, readIO.result.lengthInfo.value());
  for (uint32_t i = 0; i < halfLen; i++) {
    ASSERT_EQ(0xBB, readData[i]) << "Mismatch at byte " << i;
  }
}

TEST_P(TestStorageClientInterface, WritePutChunkWithOffset) {
  auto chunkSize = setupConfig_.chunk_size();
  uint32_t writeLen = chunkSize / 4;
  uint32_t writeOffset = chunkSize / 4;

  // Step 1: Write a full chunk with normal write (data = 0xCC).
  std::vector<uint8_t> fullData(chunkSize, 0xCC);
  auto regRes = storageClient_->registerIOBuffer(fullData.data(), fullData.size());
  ASSERT_OK(regRes);
  auto writeBuffer = std::move(*regRes);

  auto chainId = firstChainId_;
  ChunkId chunkId(1 /*high*/, 101 /*low*/);

  auto writeIO = storageClient_->createWriteIO(chainId,
                                               chunkId,
                                               0 /*offset*/,
                                               chunkSize /*length*/,
                                               chunkSize /*chunkSize*/,
                                               fullData.data(),
                                               &writeBuffer);
  folly::coro::blockingWait(storageClient_->write(writeIO, flat::UserInfo()));
  ASSERT_OK(writeIO.result.lengthInfo);

  // Step 2: PutChunk at offset=writeOffset with writeLen bytes of 0xDD.
  // Expected result: chunk length = writeOffset + writeLen, [0, writeOffset) = 0x00 (zero-filled),
  // [writeOffset, writeOffset+writeLen) = 0xDD. Old data beyond this range is gone.
  std::vector<uint8_t> putData(writeLen, 0xDD);
  auto regRes2 = storageClient_->registerIOBuffer(putData.data(), putData.size());
  ASSERT_OK(regRes2);
  auto putBuffer = std::move(*regRes2);

  auto putIO = storageClient_->createWriteIO(chainId,
                                             chunkId,
                                             writeOffset /*offset*/,
                                             writeLen /*length*/,
                                             chunkSize /*chunkSize*/,
                                             putData.data(),
                                             &putBuffer,
                                             UpdateFlags::PutChunk /*flags*/,
                                             "" /*expectedTag*/,
                                             "" /*desiredTag*/);
  folly::coro::blockingWait(storageClient_->write(putIO, flat::UserInfo()));
  ASSERT_OK(putIO.result.lengthInfo);
  ASSERT_EQ(writeLen, putIO.result.lengthInfo.value());

  // Step 3: Read back and verify.
  uint32_t expectedLen = writeOffset + writeLen;
  std::vector<uint8_t> readData(chunkSize, 0xFF);
  auto regRes3 = storageClient_->registerIOBuffer(readData.data(), readData.size());
  ASSERT_OK(regRes3);
  auto readBuffer = std::move(*regRes3);

  auto readIO =
      storageClient_->createReadIO(chainId, chunkId, 0 /*offset*/, chunkSize /*length*/, readData.data(), &readBuffer);
  folly::coro::blockingWait(storageClient_->read(readIO, flat::UserInfo()));
  ASSERT_OK(readIO.result.lengthInfo);
  ASSERT_EQ(expectedLen, readIO.result.lengthInfo.value());

  // [0, writeOffset) should be zero-filled (PutChunk does not read old data).
  for (uint32_t i = 0; i < writeOffset; i++) {
    ASSERT_EQ(0x00, readData[i]) << "Expected zero at byte " << i;
  }
  // [writeOffset, writeOffset+writeLen) should be 0xDD.
  for (uint32_t i = writeOffset; i < expectedLen; i++) {
    ASSERT_EQ(0xDD, readData[i]) << "Mismatch at byte " << i;
  }
}

TEST_P(TestStorageClientInterface, WritePutChunkNewChunk) {
  auto chunkSize = setupConfig_.chunk_size();
  uint32_t writeLen = chunkSize / 2;

  // PutChunk on a non-existent chunk — should create the chunk.
  std::vector<uint8_t> putData(writeLen, 0xEE);
  auto regRes = storageClient_->registerIOBuffer(putData.data(), putData.size());
  ASSERT_OK(regRes);
  auto putBuffer = std::move(*regRes);

  auto chainId = firstChainId_;
  ChunkId chunkId(1 /*high*/, 102 /*low*/);

  auto putIO = storageClient_->createWriteIO(chainId,
                                             chunkId,
                                             0 /*offset*/,
                                             writeLen /*length*/,
                                             chunkSize /*chunkSize*/,
                                             putData.data(),
                                             &putBuffer,
                                             UpdateFlags::PutChunk /*flags*/,
                                             "" /*expectedTag*/,
                                             "" /*desiredTag*/);
  folly::coro::blockingWait(storageClient_->write(putIO, flat::UserInfo()));
  ASSERT_OK(putIO.result.lengthInfo);
  ASSERT_EQ(writeLen, putIO.result.lengthInfo.value());

  // Read back and verify.
  std::vector<uint8_t> readData(chunkSize, 0x00);
  auto regRes2 = storageClient_->registerIOBuffer(readData.data(), readData.size());
  ASSERT_OK(regRes2);
  auto readBuffer = std::move(*regRes2);

  auto readIO =
      storageClient_->createReadIO(chainId, chunkId, 0 /*offset*/, chunkSize /*length*/, readData.data(), &readBuffer);
  folly::coro::blockingWait(storageClient_->read(readIO, flat::UserInfo()));
  ASSERT_OK(readIO.result.lengthInfo);
  ASSERT_EQ(writeLen, readIO.result.lengthInfo.value());
  for (uint32_t i = 0; i < writeLen; i++) {
    ASSERT_EQ(0xEE, readData[i]) << "Mismatch at byte " << i;
  }
}

TEST_P(TestStorageClientInterface, WritePutChunkEmpty) {
  auto chunkSize = setupConfig_.chunk_size();

  // Step 1: Write a full chunk with normal write (data = 0xAA).
  std::vector<uint8_t> fullData(chunkSize, 0xAA);
  auto regRes = storageClient_->registerIOBuffer(fullData.data(), fullData.size());
  ASSERT_OK(regRes);
  auto writeBuffer = std::move(*regRes);

  auto chainId = firstChainId_;
  ChunkId chunkId(1 /*high*/, 103 /*low*/);

  auto writeIO = storageClient_->createWriteIO(chainId,
                                               chunkId,
                                               0 /*offset*/,
                                               chunkSize /*length*/,
                                               chunkSize /*chunkSize*/,
                                               fullData.data(),
                                               &writeBuffer);
  folly::coro::blockingWait(storageClient_->write(writeIO, flat::UserInfo()));
  ASSERT_OK(writeIO.result.lengthInfo);

  // Step 2: PutChunk with length = 0 replaces the chunk with empty content.
  auto putIO = storageClient_->createWriteIO(chainId,
                                             chunkId,
                                             0 /*offset*/,
                                             0 /*length*/,
                                             chunkSize /*chunkSize*/,
                                             fullData.data(),
                                             &writeBuffer,
                                             UpdateFlags::PutChunk /*flags*/,
                                             "" /*expectedTag*/,
                                             "" /*desiredTag*/);
  folly::coro::blockingWait(storageClient_->write(putIO, flat::UserInfo()));
  ASSERT_OK(putIO.result.lengthInfo);
  ASSERT_EQ(0, putIO.result.lengthInfo.value());

  // Step 3: Read back — the chunk should exist but be empty.
  std::vector<uint8_t> readData(chunkSize, 0x00);
  auto regRes2 = storageClient_->registerIOBuffer(readData.data(), readData.size());
  ASSERT_OK(regRes2);
  auto readBuffer = std::move(*regRes2);

  auto readIO =
      storageClient_->createReadIO(chainId, chunkId, 0 /*offset*/, chunkSize /*length*/, readData.data(), &readBuffer);
  folly::coro::blockingWait(storageClient_->read(readIO, flat::UserInfo()));
  ASSERT_OK(readIO.result.lengthInfo);
  ASSERT_EQ(0, readIO.result.lengthInfo.value());
}

TEST_P(TestStorageClientInterface, WritePutChunkNewChunkWithOffset) {
  auto chunkSize = setupConfig_.chunk_size();
  uint32_t writeLen = chunkSize / 4;
  uint32_t writeOffset = chunkSize / 4;

  // PutChunk at offset > 0 on a non-existent chunk — should create the chunk with
  // [0, offset) zero-filled.
  std::vector<uint8_t> putData(writeLen, 0xDE);
  auto regRes = storageClient_->registerIOBuffer(putData.data(), putData.size());
  ASSERT_OK(regRes);
  auto putBuffer = std::move(*regRes);

  auto chainId = firstChainId_;
  ChunkId chunkId(1 /*high*/, 104 /*low*/);

  auto putIO = storageClient_->createWriteIO(chainId,
                                             chunkId,
                                             writeOffset /*offset*/,
                                             writeLen /*length*/,
                                             chunkSize /*chunkSize*/,
                                             putData.data(),
                                             &putBuffer,
                                             UpdateFlags::PutChunk /*flags*/,
                                             "" /*expectedTag*/,
                                             "" /*desiredTag*/);
  folly::coro::blockingWait(storageClient_->write(putIO, flat::UserInfo()));
  ASSERT_OK(putIO.result.lengthInfo);
  ASSERT_EQ(writeLen, putIO.result.lengthInfo.value());

  // Read back and verify: total length = offset + length, [0, offset) zero-filled.
  uint32_t expectedLen = writeOffset + writeLen;
  std::vector<uint8_t> readData(chunkSize, 0xFF);
  auto regRes2 = storageClient_->registerIOBuffer(readData.data(), readData.size());
  ASSERT_OK(regRes2);
  auto readBuffer = std::move(*regRes2);

  auto readIO =
      storageClient_->createReadIO(chainId, chunkId, 0 /*offset*/, chunkSize /*length*/, readData.data(), &readBuffer);
  folly::coro::blockingWait(storageClient_->read(readIO, flat::UserInfo()));
  ASSERT_OK(readIO.result.lengthInfo);
  ASSERT_EQ(expectedLen, readIO.result.lengthInfo.value());
  for (uint32_t i = 0; i < writeOffset; i++) {
    ASSERT_EQ(0x00, readData[i]) << "Expected zero at byte " << i;
  }
  for (uint32_t i = writeOffset; i < expectedLen; i++) {
    ASSERT_EQ(0xDE, readData[i]) << "Mismatch at byte " << i;
  }
}

// WriteFailIfExists: creating a non-existent chunk succeeds; a second FailIfExists write
// fails and leaves the original content untouched. The blob client reports the conflict
// as kBlobAlreadyExists (kChunkAlreadyExists is remapped to a retryable error inside its
// transaction framework); chunk-level clients surface the server's kChunkAlreadyExists.
TEST_P(TestStorageClientInterface, WriteFailIfExists) {
  auto chunkSize = setupConfig_.chunk_size();
  auto chainId = firstChainId_;
  ChunkId chunkId(1 /*high*/, 105 /*low*/);

  // Step 1: FailIfExists write on a non-existent chunk → create succeeds.
  std::vector<uint8_t> createData(chunkSize, 0xAB);
  auto regRes = storageClient_->registerIOBuffer(createData.data(), createData.size());
  ASSERT_OK(regRes);
  auto createBuffer = std::move(*regRes);

  auto createIO = storageClient_->createWriteIO(chainId,
                                                chunkId,
                                                0 /*offset*/,
                                                chunkSize /*length*/,
                                                chunkSize /*chunkSize*/,
                                                createData.data(),
                                                &createBuffer,
                                                UpdateFlags::FailIfExists /*flags*/,
                                                "" /*expectedTag*/,
                                                "" /*desiredTag*/);
  folly::coro::blockingWait(storageClient_->write(createIO, flat::UserInfo()));
  ASSERT_OK(createIO.result.lengthInfo);
  ASSERT_EQ(chunkSize, createIO.result.lengthInfo.value());

  // Step 2: FailIfExists write on the existing chunk → fails.
  std::vector<uint8_t> conflictData(chunkSize, 0xCD);
  auto regRes2 = storageClient_->registerIOBuffer(conflictData.data(), conflictData.size());
  ASSERT_OK(regRes2);
  auto conflictBuffer = std::move(*regRes2);

  auto conflictIO = storageClient_->createWriteIO(chainId,
                                                  chunkId,
                                                  0 /*offset*/,
                                                  chunkSize /*length*/,
                                                  chunkSize /*chunkSize*/,
                                                  conflictData.data(),
                                                  &conflictBuffer,
                                                  UpdateFlags::FailIfExists /*flags*/,
                                                  "" /*expectedTag*/,
                                                  "" /*desiredTag*/);
  folly::coro::blockingWait(storageClient_->write(conflictIO, flat::UserInfo()));
  ASSERT_FALSE(conflictIO.result.lengthInfo);
  auto expectedCode = setupConfig_.client_impl_type() == StorageClient::ImplementationType::Blob
                          ? StorageClientCode::kBlobAlreadyExists
                          : StorageClientCode::kChunkAlreadyExists;
  ASSERT_EQ(conflictIO.result.lengthInfo.error().code(), expectedCode);

  // Step 3: read back — the original content is untouched.
  std::vector<uint8_t> readData(chunkSize, 0x00);
  auto regRes3 = storageClient_->registerIOBuffer(readData.data(), readData.size());
  ASSERT_OK(regRes3);
  auto readBuffer = std::move(*regRes3);

  auto readIO =
      storageClient_->createReadIO(chainId, chunkId, 0 /*offset*/, chunkSize /*length*/, readData.data(), &readBuffer);
  folly::coro::blockingWait(storageClient_->read(readIO, flat::UserInfo()));
  ASSERT_OK(readIO.result.lengthInfo);
  ASSERT_EQ(chunkSize, readIO.result.lengthInfo.value());
  for (uint32_t i = 0; i < chunkSize; i++) {
    ASSERT_EQ(0xAB, readData[i]) << "Mismatch at byte " << i;
  }
}

// WriteFailIfExistsEmpty: a FailIfExists write with length = 0 creates an empty chunk,
// and that empty chunk counts as existing for a subsequent FailIfExists write.
TEST_P(TestStorageClientInterface, WriteFailIfExistsEmpty) {
  auto chunkSize = setupConfig_.chunk_size();
  auto chainId = firstChainId_;
  ChunkId chunkId(1 /*high*/, 106 /*low*/);

  std::vector<uint8_t> data(chunkSize, 0xAB);
  auto regRes = storageClient_->registerIOBuffer(data.data(), data.size());
  ASSERT_OK(regRes);
  auto ioBuffer = std::move(*regRes);

  // Step 1: FailIfExists write with length = 0 on a non-existent chunk → creates an
  // empty chunk.
  auto createIO = storageClient_->createWriteIO(chainId,
                                                chunkId,
                                                0 /*offset*/,
                                                0 /*length*/,
                                                chunkSize /*chunkSize*/,
                                                data.data(),
                                                &ioBuffer,
                                                UpdateFlags::FailIfExists /*flags*/,
                                                "" /*expectedTag*/,
                                                "" /*desiredTag*/);
  folly::coro::blockingWait(storageClient_->write(createIO, flat::UserInfo()));
  ASSERT_OK(createIO.result.lengthInfo);
  ASSERT_EQ(0, createIO.result.lengthInfo.value());

  // Step 2: the empty chunk exists — a second FailIfExists write fails.
  auto conflictIO = storageClient_->createWriteIO(chainId,
                                                  chunkId,
                                                  0 /*offset*/,
                                                  chunkSize /*length*/,
                                                  chunkSize /*chunkSize*/,
                                                  data.data(),
                                                  &ioBuffer,
                                                  UpdateFlags::FailIfExists /*flags*/,
                                                  "" /*expectedTag*/,
                                                  "" /*desiredTag*/);
  folly::coro::blockingWait(storageClient_->write(conflictIO, flat::UserInfo()));
  ASSERT_FALSE(conflictIO.result.lengthInfo);
  auto expectedCode = setupConfig_.client_impl_type() == StorageClient::ImplementationType::Blob
                          ? StorageClientCode::kBlobAlreadyExists
                          : StorageClientCode::kChunkAlreadyExists;
  ASSERT_EQ(conflictIO.result.lengthInfo.error().code(), expectedCode);

  // Step 3: read back — the chunk exists and is still empty.
  std::vector<uint8_t> readData(chunkSize, 0x00);
  auto regRes2 = storageClient_->registerIOBuffer(readData.data(), readData.size());
  ASSERT_OK(regRes2);
  auto readBuffer = std::move(*regRes2);

  auto readIO =
      storageClient_->createReadIO(chainId, chunkId, 0 /*offset*/, chunkSize /*length*/, readData.data(), &readBuffer);
  folly::coro::blockingWait(storageClient_->read(readIO, flat::UserInfo()));
  ASSERT_OK(readIO.result.lengthInfo);
  ASSERT_EQ(0, readIO.result.lengthInfo.value());
}

// WriteFailIfExistsNewChunkWithOffset: a FailIfExists write at offset > 0 on a
// non-existent chunk creates it with [0, offset) zero-filled.
TEST_P(TestStorageClientInterface, WriteFailIfExistsNewChunkWithOffset) {
  auto chunkSize = setupConfig_.chunk_size();
  uint32_t writeLen = chunkSize / 4;
  uint32_t writeOffset = chunkSize / 4;
  auto chainId = firstChainId_;
  ChunkId chunkId(1 /*high*/, 107 /*low*/);

  std::vector<uint8_t> createData(writeLen, 0xDE);
  auto regRes = storageClient_->registerIOBuffer(createData.data(), createData.size());
  ASSERT_OK(regRes);
  auto createBuffer = std::move(*regRes);

  auto createIO = storageClient_->createWriteIO(chainId,
                                                chunkId,
                                                writeOffset /*offset*/,
                                                writeLen /*length*/,
                                                chunkSize /*chunkSize*/,
                                                createData.data(),
                                                &createBuffer,
                                                UpdateFlags::FailIfExists /*flags*/,
                                                "" /*expectedTag*/,
                                                "" /*desiredTag*/);
  folly::coro::blockingWait(storageClient_->write(createIO, flat::UserInfo()));
  ASSERT_OK(createIO.result.lengthInfo);
  ASSERT_EQ(writeLen, createIO.result.lengthInfo.value());

  // Read back and verify: total length = offset + length, [0, offset) zero-filled.
  uint32_t expectedLen = writeOffset + writeLen;
  std::vector<uint8_t> readData(chunkSize, 0xFF);
  auto regRes2 = storageClient_->registerIOBuffer(readData.data(), readData.size());
  ASSERT_OK(regRes2);
  auto readBuffer = std::move(*regRes2);

  auto readIO =
      storageClient_->createReadIO(chainId, chunkId, 0 /*offset*/, chunkSize /*length*/, readData.data(), &readBuffer);
  folly::coro::blockingWait(storageClient_->read(readIO, flat::UserInfo()));
  ASSERT_OK(readIO.result.lengthInfo);
  ASSERT_EQ(expectedLen, readIO.result.lengthInfo.value());
  for (uint32_t i = 0; i < writeOffset; i++) {
    ASSERT_EQ(0x00, readData[i]) << "Expected zero at byte " << i;
  }
  for (uint32_t i = writeOffset; i < expectedLen; i++) {
    ASSERT_EQ(0xDE, readData[i]) << "Mismatch at byte " << i;
  }
}

// WriteFailIfExistsPutChunk: FailIfExists combined with PutChunk — creating a
// non-existent chunk succeeds, and the combination still fails on an existing chunk.
TEST_P(TestStorageClientInterface, WriteFailIfExistsPutChunk) {
  auto chunkSize = setupConfig_.chunk_size();
  auto chainId = firstChainId_;
  ChunkId chunkId(1 /*high*/, 108 /*low*/);

  // Step 1: FailIfExists | PutChunk on a non-existent chunk → create succeeds.
  std::vector<uint8_t> createData(chunkSize / 2, 0xAB);
  auto regRes = storageClient_->registerIOBuffer(createData.data(), createData.size());
  ASSERT_OK(regRes);
  auto createBuffer = std::move(*regRes);

  auto createIO = storageClient_->createWriteIO(chainId,
                                                chunkId,
                                                0 /*offset*/,
                                                createData.size() /*length*/,
                                                chunkSize /*chunkSize*/,
                                                createData.data(),
                                                &createBuffer,
                                                UpdateFlags::FailIfExists | UpdateFlags::PutChunk /*flags*/,
                                                "" /*expectedTag*/,
                                                "" /*desiredTag*/);
  folly::coro::blockingWait(storageClient_->write(createIO, flat::UserInfo()));
  ASSERT_OK(createIO.result.lengthInfo);
  ASSERT_EQ(createData.size(), createIO.result.lengthInfo.value());

  // Step 2: the same combination on the existing chunk fails — FailIfExists takes
  // precedence over the put semantics.
  auto conflictIO = storageClient_->createWriteIO(chainId,
                                                  chunkId,
                                                  0 /*offset*/,
                                                  createData.size() /*length*/,
                                                  chunkSize /*chunkSize*/,
                                                  createData.data(),
                                                  &createBuffer,
                                                  UpdateFlags::FailIfExists | UpdateFlags::PutChunk /*flags*/,
                                                  "" /*expectedTag*/,
                                                  "" /*desiredTag*/);
  folly::coro::blockingWait(storageClient_->write(conflictIO, flat::UserInfo()));
  ASSERT_FALSE(conflictIO.result.lengthInfo);
  auto expectedCode = setupConfig_.client_impl_type() == StorageClient::ImplementationType::Blob
                          ? StorageClientCode::kBlobAlreadyExists
                          : StorageClientCode::kChunkAlreadyExists;
  ASSERT_EQ(conflictIO.result.lengthInfo.error().code(), expectedCode);

  // Step 3: read back — the original content is untouched.
  std::vector<uint8_t> readData(chunkSize, 0x00);
  auto regRes2 = storageClient_->registerIOBuffer(readData.data(), readData.size());
  ASSERT_OK(regRes2);
  auto readBuffer = std::move(*regRes2);

  auto readIO =
      storageClient_->createReadIO(chainId, chunkId, 0 /*offset*/, chunkSize /*length*/, readData.data(), &readBuffer);
  folly::coro::blockingWait(storageClient_->read(readIO, flat::UserInfo()));
  ASSERT_OK(readIO.result.lengthInfo);
  ASSERT_EQ(createData.size(), readIO.result.lengthInfo.value());
  for (uint32_t i = 0; i < createData.size(); i++) {
    ASSERT_EQ(0xAB, readData[i]) << "Mismatch at byte " << i;
  }
}

// WriteTagMatchOrCreate: verifies the four semantic cases of UpdateFlags::TagMatchOrCreate.
//
// Case 1: chunk does not exist + flag set + any expectedTag  → write succeeds (create semantics).
// Case 2: chunk exists         + flag set + correct tag      → write succeeds (normal CAS).
// Case 3: chunk exists         + flag set + wrong tag        → kChunkETagMismatch.
// Case 4: chunk does not exist + flag NOT set + any tag      → kChunkETagMismatch.
TEST_P(TestStorageClientInterface, WriteTagMatchOrCreate) {
  if (setupConfig_.client_impl_type() == StorageClient::ImplementationType::InMem) {
    GTEST_SKIP();
  }
  if (setupConfig_.client_impl_type() == StorageClient::ImplementationType::Blob) {
    GTEST_SKIP();
  }

  auto chunkSize = setupConfig_.chunk_size();
  auto chainId = firstChainId_;
  ChunkId chunkId(1 /*high*/, 200 /*low*/);

  std::vector<uint8_t> data(chunkSize, 0xAB);
  auto regRes = storageClient_->registerIOBuffer(data.data(), data.size());
  ASSERT_OK(regRes);
  auto ioBuffer = std::move(*regRes);

  // Case 1: non-existent chunk + TagMatchOrCreate + arbitrary expectedTag → succeeds (creation).
  {
    auto writeIO = storageClient_->createWriteIO(chainId,
                                                 chunkId,
                                                 0 /*offset*/,
                                                 chunkSize /*length*/,
                                                 chunkSize /*chunkSize*/,
                                                 data.data(),
                                                 &ioBuffer,
                                                 UpdateFlags::TagMatchOrCreate /*flags*/,
                                                 "nonexistent-tag" /*expectedTag*/,
                                                 "tag-v1" /*desiredTag*/);
    folly::coro::blockingWait(storageClient_->write(writeIO, flat::UserInfo()));
    ASSERT_OK(writeIO.result.lengthInfo);
    ASSERT_EQ(chunkSize, writeIO.result.lengthInfo.value());
  }

  // Case 2: chunk exists + TagMatchOrCreate + correct expectedTag → succeeds.
  {
    auto writeIO = storageClient_->createWriteIO(chainId,
                                                 chunkId,
                                                 0 /*offset*/,
                                                 chunkSize /*length*/,
                                                 chunkSize /*chunkSize*/,
                                                 data.data(),
                                                 &ioBuffer,
                                                 UpdateFlags::TagMatchOrCreate /*flags*/,
                                                 "tag-v1" /*expectedTag*/,
                                                 "tag-v2" /*desiredTag*/);
    folly::coro::blockingWait(storageClient_->write(writeIO, flat::UserInfo()));
    ASSERT_OK(writeIO.result.lengthInfo);
  }

  // Case 3: chunk exists + TagMatchOrCreate + wrong expectedTag → kChunkETagMismatch.
  {
    auto writeIO = storageClient_->createWriteIO(chainId,
                                                 chunkId,
                                                 0 /*offset*/,
                                                 chunkSize /*length*/,
                                                 chunkSize /*chunkSize*/,
                                                 data.data(),
                                                 &ioBuffer,
                                                 UpdateFlags::TagMatchOrCreate /*flags*/,
                                                 "wrong-tag" /*expectedTag*/,
                                                 "tag-v3" /*desiredTag*/);
    folly::coro::blockingWait(storageClient_->write(writeIO, flat::UserInfo()));
    ASSERT_FALSE(writeIO.result.lengthInfo);
    ASSERT_EQ(writeIO.result.lengthInfo.error().code(), StorageClientCode::kChunkETagMismatch);
  }

  // Case 4: non-existent chunk + no TagMatchOrCreate + any expectedTag → kChunkNotFound.
  // The storage layer converts kChunkETagMismatch + non_existent to kChunkMetadataNotFound,
  // which the client layer then maps to kChunkNotFound, so callers can distinguish
  // "chunk does not exist" from "tag mismatch on an existing chunk".
  // Use a fresh chunk ID that has never been written.
  {
    ChunkId freshChunkId(1 /*high*/, 201 /*low*/);
    auto writeIO = storageClient_->createWriteIO(chainId,
                                                 freshChunkId,
                                                 0 /*offset*/,
                                                 chunkSize /*length*/,
                                                 chunkSize /*chunkSize*/,
                                                 data.data(),
                                                 &ioBuffer,
                                                 UpdateFlags{} /*flags — no TagMatchOrCreate*/,
                                                 "any-tag" /*expectedTag*/,
                                                 "tag-new" /*desiredTag*/);
    folly::coro::blockingWait(storageClient_->write(writeIO, flat::UserInfo()));
    ASSERT_FALSE(writeIO.result.lengthInfo);
    ASSERT_EQ(writeIO.result.lengthInfo.error().code(), StorageClientCode::kChunkNotFound);
  }
}

TEST_P(TestStorageClientInterface, Read) {
  // register a block of memory
  std::vector<uint8_t> memoryBlock(setupConfig_.chunk_size(), 0);
  auto regRes = storageClient_->registerIOBuffer(&memoryBlock[0], memoryBlock.size());
  ASSERT_OK(regRes);

  // create read IO

  auto chainId = firstChainId_;
  ChunkId chunkId(1 /*high*/, 1 /*low*/);
  std::vector<uint8_t> chunkData(setupConfig_.chunk_size(), 0xFF);

  auto ioResult = writeToChunk(chainId, chunkId, chunkData);
  ASSERT_OK(ioResult.lengthInfo);
  ASSERT_EQ(chunkData.size(), ioResult.lengthInfo.value());

  auto ioBuffer = std::move(*regRes);
  auto readIO = storageClient_->createReadIO(chainId,
                                             chunkId /*chunkId*/,
                                             0 /*offset*/,
                                             setupConfig_.chunk_size() /*length*/,
                                             &memoryBlock[0],
                                             &ioBuffer);

  ReadOptions options;

  for (bool bypassDiskIO : {true, false}) {
    options.debug().set_bypass_disk_io(bypassDiskIO);
    folly::coro::blockingWait(storageClient_->read(readIO, flat::UserInfo(), options));

    ASSERT_OK(readIO.result.lengthInfo);
    ASSERT_EQ(readIO.length, readIO.result.lengthInfo.value());

    if (!bypassDiskIO) {
      for (size_t i = 0; i < chunkData.size(); i++) ASSERT_EQ(chunkData[i], memoryBlock[i]);
    }
  };
}

TEST_P(TestStorageClientInterface, BatchRead) {
  // register a block of memory
  std::vector<uint8_t> memoryBlock(setupConfig_.chunk_size(), 0);
  auto regRes = storageClient_->registerIOBuffer(&memoryBlock[0], memoryBlock.size());
  ASSERT_OK(regRes);

  // create read IOs

  auto chainId = firstChainId_;
  ChunkId chunkId(1 /*high*/, 1 /*low*/);
  std::vector<uint8_t> chunkData(setupConfig_.chunk_size(), 0xFF);

  auto ioResult = writeToChunk(chainId, chunkId, chunkData);
  ASSERT_OK(ioResult.lengthInfo);
  ASSERT_EQ(chunkData.size(), ioResult.lengthInfo.value());

  auto ioBuffer = std::move(*regRes);
  std::vector<ReadIO> readIOs;

  for (size_t offset = 0; offset < setupConfig_.chunk_size(); offset += setupConfig_.chunk_size() / 4) {
    auto readIO = storageClient_->createReadIO(chainId,
                                               chunkId,
                                               offset /*offset*/,
                                               setupConfig_.chunk_size() / 4 /*length*/,
                                               &memoryBlock[offset],
                                               &ioBuffer);
    readIOs.push_back(std::move(readIO));
  }

  ReadOptions options;

  for (bool bypassDiskIO : {true, false}) {
    options.debug().set_bypass_disk_io(bypassDiskIO);
    folly::coro::blockingWait(storageClient_->batchRead(readIOs, flat::UserInfo(), options));

    for (const auto &readIO : readIOs) {
      ASSERT_OK(readIO.result.lengthInfo);
      ASSERT_EQ(readIO.length, readIO.result.lengthInfo.value());
    }

    if (!bypassDiskIO) {
      for (size_t i = 0; i < chunkData.size(); i++) ASSERT_EQ(chunkData[i], memoryBlock[i]);
    }
  }
}

TEST_P(TestStorageClientInterface, BatchReadInlineTransmission) {
  // todo: fix this
  if (setupConfig_.client_impl_type() == StorageClient::ImplementationType::Blob) {
    GTEST_SKIP();
  }

  // create read IOs
  auto chainId = firstChainId_;
  ChunkId chunkId(1 /*high*/, 1 /*low*/);
  std::vector<uint8_t> chunkData(setupConfig_.chunk_size(), 0xFF);

  auto ioResult = writeToChunk(chainId, chunkId, chunkData);
  ASSERT_OK(ioResult.lengthInfo);
  ASSERT_EQ(chunkData.size(), ioResult.lengthInfo.value());

  std::vector<ReadIO> readIOs;
  for (size_t offset = 0; offset < setupConfig_.chunk_size(); offset += setupConfig_.chunk_size() / 4) {
    auto readIO = storageClient_->createReadIO(chainId,
                                               chunkId,
                                               offset /*offset*/,
                                               setupConfig_.chunk_size() / 4 /*length*/,
                                               nullptr,
                                               nullptr);
    readIOs.push_back(std::move(readIO));
  }

  ReadOptions options;

  for (bool bypassDiskIO : {true, false}) {
    options.debug().set_bypass_disk_io(bypassDiskIO);
    folly::coro::blockingWait(storageClient_->batchRead(readIOs, flat::UserInfo(), options));

    for (const auto &readIO : readIOs) {
      ASSERT_OK(readIO.result.lengthInfo);
      ASSERT_EQ(readIO.length, readIO.result.lengthInfo.value());

      if (!bypassDiskIO) {
        for (auto i = 0u; i < readIO.length; ++i) {
          ASSERT_EQ(chunkData[readIO.offset + i], readIO.result.allocatedBuf.data[i]);
        }
      }
    }
  }
}

TEST_P(TestStorageClientInterface, BatchMultiReadRDMAPullMixedTransmission) {
  if (setupConfig_.client_impl_type() != StorageClient::ImplementationType::RPC) {
    GTEST_SKIP();
  }
  auto *storageClientImpl = dynamic_cast<StorageClientImpl *>(storageClient_.get());
  ASSERT_NE(storageClientImpl, nullptr);

  auto chainId = firstChainId_;
  ChunkId chunkId(1 /*high*/, 1 /*low*/);
  std::vector<uint8_t> chunkData(setupConfig_.chunk_size());
  for (size_t i = 0; i < chunkData.size(); ++i) {
    chunkData[i] = static_cast<uint8_t>(i * 7 + 3);
  }

  auto ioResult = writeToChunk(chainId, chunkId, chunkData);
  ASSERT_OK(ioResult.lengthInfo);
  ASSERT_EQ(chunkData.size(), ioResult.lengthInfo.value());

  std::vector<uint8_t> memoryBlock(chunkData.size(), 0);
  auto regRes = storageClient_->registerIOBuffer(memoryBlock.data(), memoryBlock.size());
  ASSERT_OK(regRes);
  auto ioBuffer = std::move(*regRes);

  clientConfig_.set_max_inline_read_bytes(0);
  clientConfig_.set_enable_batch_read_rdma_pull(true);

  const uint32_t readLength = setupConfig_.chunk_size() / 4;
  std::vector<ReadIO> readIOs;
  for (uint32_t index = 0; index < 4; ++index) {
    const uint32_t offset = index * readLength;
    if (index % 2 == 0) {
      readIOs.push_back(
          storageClient_->createReadIO(chainId, chunkId, offset, readLength, memoryBlock.data() + offset, &ioBuffer));
    } else {
      readIOs.push_back(storageClient_->createReadIO(chainId, chunkId, offset, readLength, nullptr, nullptr));
    }
  }
  readIOs.push_back(storageClient_->createReadIO(chainId,
                                                 chunkId,
                                                 setupConfig_.chunk_size(),
                                                 0,
                                                 memoryBlock.data() + memoryBlock.size(),
                                                 &ioBuffer));

  auto multiRead = storageClientImpl->createMultiReadIO(readIOs);
  folly::coro::blockingWait(storageClientImpl->batchMultiRead({&multiRead, 1}, flat::UserInfo()));

  for (uint32_t index = 0; index < 4; ++index) {
    const auto &readIO = readIOs[index];
    ASSERT_OK(readIO.result.lengthInfo);
    ASSERT_EQ(readLength, *readIO.result.lengthInfo);
    const auto expected = std::span(chunkData).subspan(readIO.offset, readLength);
    if (index % 2 == 0) {
      ASSERT_TRUE(readIO.result.allocatedBuf.data.empty());
      ASSERT_TRUE(std::ranges::equal(expected, std::span(memoryBlock).subspan(readIO.offset, readLength)));
    } else {
      ASSERT_TRUE(std::ranges::equal(expected, readIO.result.allocatedBuf.data));
    }
  }
  ASSERT_OK(readIOs.back().result.lengthInfo);
  ASSERT_EQ(0, *readIOs.back().result.lengthInfo);
  ASSERT_TRUE(readIOs.back().result.allocatedBuf.data.empty());
}

TEST_P(TestStorageClientInterface, CoalescedReadAndMultiRead) {
  if (setupConfig_.client_impl_type() != StorageClient::ImplementationType::RPC) GTEST_SKIP();
  auto *impl = dynamic_cast<StorageClientImpl *>(storageClient_.get());
  ASSERT_NE(impl, nullptr);
  const ChunkId chunk(1, 1);
  std::vector<uint8_t> source(setupConfig_.chunk_size());
  for (size_t i = 0; i < source.size(); ++i) source[i] = static_cast<uint8_t>(i * 7 + 3);
  ASSERT_OK(writeToChunk(firstChainId_, chunk, source).lengthInfo);

  const uint32_t length = source.size() / 4;
  ReadOptions options;
  options.set_enableChecksum(true);
  options.targetSelection().set_mode(TargetSelectionMode::HeadTarget);
  clientConfig_.set_max_inline_read_bytes(0);
  clientConfig_.traffic_control().read().set_max_batch_size(4);
  clientConfig_.traffic_control().read().set_max_batch_bytes(4 * length);

  for (bool merge : {false, true}) {
    clientConfig_.traffic_control().set_merge_pending_read_batches(merge);
    for (bool pull : {false, true}) {
      for (bool multi : {false, true}) {
        SCOPED_TRACE(fmt::format("merge={}, pull={}, multi={}", merge, pull, multi));
        clientConfig_.set_enable_batch_read_rdma_pull(pull);
        ASSERT_OK(clientConfig_.traffic_control().read().update(toml::parse("max_concurrent_requests = 0")));
        std::vector<uint8_t> output(6 * length, 0);
        auto registered = storageClient_->registerIOBuffer(output.data(), output.size());
        ASSERT_OK(registered);
        auto buffer = std::move(*registered);
        std::vector<ReadIO> reads;
        for (size_t i = 0; i < 6; ++i) {
          reads.push_back(
              storageClient_->createReadIO(firstChainId_, chunk, 0, length, output.data() + i * length, &buffer));
        }
        std::vector<MultiReadIO> multis;
        for (size_t i = 0; i < 3; ++i) multis.push_back(impl->createMultiReadIO(std::span(reads).subspan(2 * i, 2)));

        folly::ManualExecutor executor;
        std::vector<folly::SemiFuture<Result<Void>>> calls;
        for (size_t i = 0; i < 3; ++i) {
          auto call = multi ? impl->batchMultiRead(std::span(multis).subspan(i, 1), {}, options)
                            : impl->batchRead(std::span(reads).subspan(2 * i, 2), {}, options);
          calls.push_back(std::move(call).scheduleOn(&executor).start());
          executor.drain();
        }
        for (const auto &call : calls) EXPECT_FALSE(call.isReady());
        ASSERT_OK(clientConfig_.traffic_control().read().update(toml::parse("max_concurrent_requests = 4")));
        std::vector<Result<Void>> results;
        for (auto &call : calls) {
          executor.waitFor(call);
          results.push_back(std::move(call).get());
        }
        for (const auto &result : results) ASSERT_OK(result);
        for (size_t i = 0; i < reads.size(); ++i) {
          ASSERT_OK(reads[i].result.lengthInfo);
          EXPECT_EQ(*reads[i].result.lengthInfo, length);
          EXPECT_EQ(std::memcmp(output.data() + i * length, source.data(), length), 0);
        }
        if (multi) {
          for (const auto &io : multis) ASSERT_OK(io.result.lengthInfo);
        }
        // Every caller's pair stays together; only enabled pending batches share RPCs.
        EXPECT_EQ(reads[0].requestId, reads[1].requestId);
        EXPECT_EQ(reads[2].requestId, reads[3].requestId);
        if (merge) {
          EXPECT_EQ(reads[0].requestId, reads[2].requestId);
        } else {
          EXPECT_NE(reads[0].requestId, reads[2].requestId);
        }
        EXPECT_NE(reads[0].requestId, reads[4].requestId);
        EXPECT_EQ(reads[4].requestId, reads[5].requestId);
      }
    }
  }
}

TEST_P(TestStorageClientInterface, BatchReadRDMAPullZeroLength) {
  if (setupConfig_.client_impl_type() != StorageClient::ImplementationType::RPC) {
    GTEST_SKIP();
  }

  auto chainId = firstChainId_;
  ChunkId chunkId(1 /*high*/, 1 /*low*/);
  std::vector<uint8_t> chunkData(setupConfig_.chunk_size());
  for (size_t i = 0; i < chunkData.size(); ++i) {
    chunkData[i] = static_cast<uint8_t>(i * 7 + 3);
  }

  auto ioResult = writeToChunk(chainId, chunkId, chunkData);
  ASSERT_OK(ioResult.lengthInfo);
  ASSERT_EQ(chunkData.size(), ioResult.lengthInfo.value());

  std::vector<uint8_t> memoryBlock(chunkData.size(), 0);
  auto regRes = storageClient_->registerIOBuffer(memoryBlock.data(), memoryBlock.size());
  ASSERT_OK(regRes);
  auto ioBuffer = std::move(*regRes);

  clientConfig_.set_max_inline_read_bytes(0);
  clientConfig_.set_enable_batch_read_rdma_pull(true);

  const uint32_t readLength = setupConfig_.chunk_size() / 2;
  std::vector<ReadIO> readIOs;
  readIOs.push_back(storageClient_->createReadIO(chainId, chunkId, 0, readLength, memoryBlock.data(), &ioBuffer));
  readIOs.push_back(storageClient_->createReadIO(chainId,
                                                 chunkId,
                                                 setupConfig_.chunk_size(),
                                                 0,
                                                 memoryBlock.data() + memoryBlock.size(),
                                                 &ioBuffer));

  folly::coro::blockingWait(storageClient_->batchRead(readIOs, flat::UserInfo()));

  ASSERT_OK(readIOs.front().result.lengthInfo);
  ASSERT_EQ(readLength, *readIOs.front().result.lengthInfo);
  ASSERT_TRUE(std::ranges::equal(std::span(chunkData).first(readLength), std::span(memoryBlock).first(readLength)));
  ASSERT_OK(readIOs.back().result.lengthInfo);
  ASSERT_EQ(0, *readIOs.back().result.lengthInfo);
  ASSERT_TRUE(readIOs.back().result.allocatedBuf.data.empty());
}

// Regression test: reading an inline chunk at an offset not aligned to kAIOAlignSize
// with a client-registered RDMA buffer must return the correct bytes. Previously
// AioReadJob::setInlineResult copied the data to offset 0 of the local buffer while
// both the RDMA transmission and the checksum calculation read from the headLength
// offset, silently returning garbage with a matching checksum.
TEST_P(TestStorageClientInterface, BatchReadInlineChunkUnaligned) {
  if (setupConfig_.client_impl_type() == StorageClient::ImplementationType::InMem) {
    GTEST_SKIP();
  }
  if (setupConfig_.client_impl_type() == StorageClient::ImplementationType::Blob) {
    GTEST_SKIP();
  }

  auto chainId = firstChainId_;
  ChunkId chunkId(1 /*high*/, 1 /*low*/);

  // 1. write an inline chunk with position-dependent data.
  const uint32_t chunkLen = std::min<uint32_t>(setupConfig_.chunk_size(), 1000);
  std::vector<uint8_t> chunkData(chunkLen);
  for (uint32_t i = 0; i < chunkLen; ++i) {
    chunkData[i] = static_cast<uint8_t>(i * 7 + 3);
  }

  auto regWriteRes = storageClient_->registerIOBuffer(chunkData.data(), chunkData.size());
  ASSERT_OK(regWriteRes);
  auto writeBuffer = std::move(*regWriteRes);

  auto writeIO = storageClient_->createWriteIO(chainId,
                                               chunkId,
                                               0 /*offset*/,
                                               chunkLen /*length*/,
                                               setupConfig_.chunk_size() /*chunkSize*/,
                                               chunkData.data(),
                                               &writeBuffer,
                                               UpdateFlags::InlineChunk /*flags*/,
                                               "" /*expectedTag*/,
                                               "" /*desiredTag*/);
  folly::coro::blockingWait(storageClient_->write(writeIO, flat::UserInfo()));
  ASSERT_OK(writeIO.result.lengthInfo);
  ASSERT_EQ(chunkLen, writeIO.result.lengthInfo.value());

  // 2. ensure the chunk is actually stored inline.
  auto listOp = storageClient_->createListChunksOp(chainId, ChunkId(1, 0), ChunkId(1, 2), 100);
  folly::coro::blockingWait(storageClient_->listChunks({&listOp, 1}, flat::UserInfo()));
  ASSERT_OK(listOp.result.statusCode);
  ASSERT_EQ(listOp.result.chunkMetaVec.size(), 1);
  ASSERT_EQ(listOp.result.chunkMetaVec.front().inlineData.size(), chunkLen);

  // 3. read at offsets not aligned to kAIOAlignSize into a registered RDMA buffer.
  // Force RDMA transmission: otherwise small reads are transmitted inline in the RPC
  // response and never exercise the server-side local buffer path.
  clientConfig_.set_max_inline_read_bytes(0);
  clientConfig_.set_enable_batch_read_rdma_pull(true);

  struct ReadCase {
    uint32_t offset;
    uint32_t length;
    uint32_t expectedLength;
  };
  std::vector<ReadCase> readCases = {
      {1, chunkLen - 1, chunkLen - 1},   // unaligned head
      {13, chunkLen / 2, chunkLen / 2},  // unaligned head and tail
      {chunkLen - 5, 21, 5},             // read truncated at EOF
      {chunkLen, 16, 0},                 // read starting at EOF
  };

  std::vector<uint8_t> memoryBlock(readCases.size() * chunkLen, 0);
  auto regReadRes = storageClient_->registerIOBuffer(memoryBlock.data(), memoryBlock.size());
  ASSERT_OK(regReadRes);
  auto readBuffer = std::move(*regReadRes);

  std::vector<ReadIO> readIOs;
  for (size_t i = 0; i < readCases.size(); ++i) {
    readIOs.push_back(storageClient_->createReadIO(chainId,
                                                   chunkId,
                                                   readCases[i].offset,
                                                   readCases[i].length,
                                                   &memoryBlock[i * chunkLen],
                                                   &readBuffer));
  }

  folly::coro::blockingWait(storageClient_->batchRead(readIOs, flat::UserInfo()));

  for (size_t i = 0; i < readCases.size(); ++i) {
    const auto &readCase = readCases[i];
    const auto &readIO = readIOs[i];
    ASSERT_OK(readIO.result.lengthInfo);
    ASSERT_EQ(readCase.expectedLength, readIO.result.lengthInfo.value())
        << fmt::format("case #{} offset {} length {}", i, readCase.offset, readCase.length);
    ASSERT_EQ(0, std::memcmp(&chunkData[readCase.offset], &memoryBlock[i * chunkLen], readCase.expectedLength))
        << fmt::format("case #{} offset {} length {}", i, readCase.offset, readCase.length);
  }

  std::vector<uint8_t> inlineReadData(chunkLen, 0);
  auto inlineRead = storageClient_->createReadIO(chainId, chunkId, 0, chunkLen, inlineReadData.data(), nullptr);
  ReadOptions options;
  options.debug().set_bypass_rdma_xmit(true);
  folly::coro::blockingWait(storageClient_->read(inlineRead, flat::UserInfo(), options));
  ASSERT_OK(inlineRead.result.lengthInfo);
  ASSERT_EQ(inlineReadData, chunkData);
}

TEST_P(TestStorageClientInterface, BatchReadUnaligned) {  // register a block of memory
  if (setupConfig_.client_impl_type() == StorageClient::ImplementationType::RPC) {
    // Keep registered-buffer reads on the RDMA path for every test parameter, including
    // batches smaller than UnitTestFabric's inline-read threshold.
    clientConfig_.set_max_inline_read_bytes(0);
    clientConfig_.set_enable_batch_read_rdma_pull(true);
  }
  std::vector<uint8_t> memoryBlock(setupConfig_.chunk_size(), 0);
  auto regRes = storageClient_->registerIOBuffer(&memoryBlock[0], memoryBlock.size());
  ASSERT_OK(regRes);

  // create read IOs

  auto chainId = firstChainId_;
  ChunkId chunkId(1 /*high*/, 1 /*low*/);
  std::vector<uint8_t> chunkData(setupConfig_.chunk_size(), 0xFF);
  for (auto &ch : chunkData) {
    ch = rand() & 0xFF;
  }

  auto ioResult = writeToChunk(chainId, chunkId, chunkData);
  ASSERT_OK(ioResult.lengthInfo);
  ASSERT_EQ(chunkData.size(), ioResult.lengthInfo.value());

  auto ioBuffer = std::move(*regRes);
  std::vector<ReadIO> readIOs;

  for (size_t offset = 0; offset < setupConfig_.chunk_size(); offset += setupConfig_.chunk_size() / 4) {
    auto headSize = 1 + rand() % 17;
    auto tailSize = 1 + rand() % 17;
    auto unalignedOffset = offset + headSize;
    auto unalignedLength = setupConfig_.chunk_size() / 4 - headSize - tailSize;
    XLOGF(INFO,
          "Unaligned offset {} length {}, chunk size {} chunk id {}",
          unalignedOffset,
          unalignedLength,
          setupConfig_.chunk_size(),
          chunkId);
    auto readIO = storageClient_->createReadIO(chainId,
                                               chunkId,
                                               unalignedOffset /*offset*/,
                                               unalignedLength /*length*/,
                                               &memoryBlock[unalignedOffset],
                                               &ioBuffer);
    readIOs.push_back(std::move(readIO));
  }

  ReadOptions options;

  for (bool bypassDiskIO : {true, false}) {
    options.debug().set_bypass_disk_io(bypassDiskIO);
    folly::coro::blockingWait(storageClient_->batchRead(readIOs, flat::UserInfo(), options));

    for (const auto &readIO : readIOs) {
      ASSERT_OK(readIO.result.lengthInfo);
      ASSERT_EQ(readIO.length, readIO.result.lengthInfo.value());
      if (!bypassDiskIO) {
        ASSERT_TRUE(std::memcmp(&chunkData[readIO.offset], &memoryBlock[readIO.offset], readIO.length) == 0);
      }
    }
  }

  if (setupConfig_.client_impl_type() == StorageClient::ImplementationType::RPC) {
    std::fill(memoryBlock.begin(), memoryBlock.end(), 0);
    options.debug().set_bypass_disk_io(false);
    options.debug().set_bypass_rdma_xmit(true);
    folly::coro::blockingWait(storageClient_->batchRead(readIOs, flat::UserInfo(), options));
    for (const auto &readIO : readIOs) {
      ASSERT_OK(readIO.result.lengthInfo);
      ASSERT_EQ(readIO.length, readIO.result.lengthInfo.value());
    }
    ASSERT_TRUE(std::all_of(memoryBlock.begin(), memoryBlock.end(), [](uint8_t byte) { return byte == 0; }));
  }
}

TEST_P(TestStorageClientInterface, ReadWrite) {
  // register a block of memory
  std::vector<uint8_t> writeData(setupConfig_.chunk_size() / 2, 0xFF);
  auto regWriteDataRes = storageClient_->registerIOBuffer(&writeData[0], writeData.size());
  ASSERT_OK(regWriteDataRes);

  auto writeBuffer = std::move(*regWriteDataRes);
  ChainId chainId = firstChainId_;
  ChunkId chunkId(1 /*high*/, 1 /*low*/);

  // write data to chunk
  auto writeIO = storageClient_->createWriteIO(chainId,
                                               chunkId,
                                               0 /*offset*/,
                                               writeData.size() /*length*/,
                                               setupConfig_.chunk_size(),
                                               &writeData[0],
                                               &writeBuffer);

  folly::coro::blockingWait(storageClient_->write(writeIO, flat::UserInfo()));

  ASSERT_OK(writeIO.result.lengthInfo);
  ASSERT_EQ(writeData.size(), writeIO.result.lengthInfo.value());

  // read the data back
  std::vector<uint8_t> readData(setupConfig_.chunk_size(), 0);
  auto regReadDataRes = storageClient_->registerIOBuffer(&readData[0], readData.size());
  ASSERT_OK(regReadDataRes);

  auto readBuffer = std::move(*regReadDataRes);
  auto readIO = storageClient_->createReadIO(chainId,
                                             chunkId,
                                             0 /*offset*/,
                                             setupConfig_.chunk_size() /*length*/,
                                             &readData[0],
                                             &readBuffer);

  folly::coro::blockingWait(storageClient_->read(readIO, flat::UserInfo()));

  ASSERT_OK(readIO.result.lengthInfo);
  ASSERT_EQ(writeIO.result.lengthInfo.value(), readIO.result.lengthInfo.value());
  for (size_t i = 0; i < writeData.size(); i++) ASSERT_EQ(writeData[i], readData[i]);
}

TEST_P(TestStorageClientInterface, BatchReadWrite) {
  ChainId chainId = firstChainId_;
  ChunkId chunkId(1 /*high*/, 1 /*low*/);

  // write data to chunk
  size_t numChunks = 3;
  std::vector<uint8_t> writeData(setupConfig_.chunk_size() * numChunks, 0xFF);
  auto regWriteDataRes = storageClient_->registerIOBuffer(&writeData[0], writeData.size());
  ASSERT_OK(regWriteDataRes);
  auto writeBuffer = std::move(*regWriteDataRes);

  std::vector<WriteIO> writeIOs;

  for (size_t writeIndex = 0; writeIndex < numChunks; writeIndex++) {
    auto writeIO = storageClient_->createWriteIO(chainId,
                                                 ChunkId(chunkId, writeIndex),
                                                 0 /*offset*/,
                                                 setupConfig_.chunk_size() /*length*/,
                                                 setupConfig_.chunk_size(),
                                                 &writeData[writeIndex * setupConfig_.chunk_size()],
                                                 &writeBuffer);
    writeIOs.push_back(std::move(writeIO));
  }

  folly::coro::blockingWait(storageClient_->batchWrite(writeIOs, flat::UserInfo()));

  for (const auto &writeIO : writeIOs) {
    ASSERT_OK(writeIO.result.lengthInfo);
    ASSERT_EQ(setupConfig_.chunk_size(), writeIO.result.lengthInfo.value());
  }

  // read the data back
  std::vector<uint8_t> readData(setupConfig_.chunk_size() * numChunks, 0);
  auto regReadDataRes = storageClient_->registerIOBuffer(&readData[0], readData.size());
  ASSERT_OK(regReadDataRes);
  auto readBuffer = std::move(*regReadDataRes);

  std::vector<ReadIO> readIOs;

  for (size_t readIndex = 0; readIndex < numChunks; readIndex++) {
    auto readIO = storageClient_->createReadIO(chainId,
                                               ChunkId(chunkId, readIndex),
                                               0 /*offset*/,
                                               setupConfig_.chunk_size() /*length*/,
                                               &readData[readIndex * setupConfig_.chunk_size()],
                                               &readBuffer);
    readIOs.push_back(std::move(readIO));
  }

  folly::coro::blockingWait(storageClient_->batchRead(readIOs, flat::UserInfo()));

  for (const auto &readIO : readIOs) {
    ASSERT_OK(readIO.result.lengthInfo);
    ASSERT_EQ(setupConfig_.chunk_size(), readIO.result.lengthInfo.value());
  }

  for (size_t i = 0; i < writeData.size(); i++) ASSERT_EQ(writeData[i], readData[i]) << "i " << i;
}

TEST_P(TestStorageClientInterface, WriteRDMABufferCheck) {
  auto impl = dynamic_cast<StorageClientImpl *>(storageClient_.get());
  if (!impl) GTEST_SKIP() << "requires the RPC storage client";
  clientConfig_.set_enable_write_rdma_buffer_check(true);

  const uint32_t chunkSize = setupConfig_.chunk_size();
  std::vector<uint8_t> writeData(chunkSize, 0x35);
  auto registered = storageClient_->registerIOBuffer(writeData.data(), writeData.size());
  ASSERT_OK(registered);
  auto buffer = std::move(*registered);
  const ChunkId chunkId(1, 1);

  auto write =
      storageClient_->createWriteIO(firstChainId_, chunkId, 0, chunkSize, chunkSize, writeData.data(), &buffer);
  ASSERT_OK(folly::coro::blockingWait(storageClient_->batchWrite({&write, 1}, {})));
  ASSERT_RESULT_EQ(chunkSize, write.result.lengthInfo);
  std::vector<uint8_t> readData(chunkSize);
  ASSERT_RESULT_EQ(chunkSize, readFromChunk(firstChainId_, chunkId, readData, 0, chunkSize).lengthInfo);
  ASSERT_EQ(readData, writeData);

  std::fill(writeData.begin(), writeData.end(), 0x79);
  std::vector<UpdateOp> updates;
  updates.push_back(
      impl->createWriteUpdate(firstChainId_, chunkId, 0, chunkSize, chunkSize, writeData.data(), &buffer));
  // Keep an inline write in the same atomic request to cover mixed transmission.
  updates.push_back(
      impl->createWriteUpdate(firstChainId_, ChunkId(1, 2), 0, chunkSize, chunkSize, writeData.data(), nullptr));
  auto multiUpdate = impl->createMultiUpdateIO(updates);
  ASSERT_OK(folly::coro::blockingWait(impl->batchMultiUpdate({&multiUpdate, 1}, {})));
  for (const auto &update : updates) ASSERT_RESULT_EQ(chunkSize, update.result.lengthInfo);
  for (const auto &updatedChunk : {chunkId, ChunkId(1, 2)}) {
    std::fill(readData.begin(), readData.end(), 0);
    ASSERT_RESULT_EQ(chunkSize, readFromChunk(firstChainId_, updatedChunk, readData, 0, chunkSize).lengthInfo);
    ASSERT_EQ(readData, writeData);
  }
}

TEST_P(TestStorageClientInterface, VerifyChecksum) {
  if (setupConfig_.client_impl_type() == StorageClient::ImplementationType::InMem) return;

  ChainId chainId = firstChainId_;

  std::vector<uint8_t> readData(setupConfig_.chunk_size(), 0);
  std::vector<uint8_t> writeData(setupConfig_.chunk_size(), 0xFF);

  auto regReadBuf = storageClient_->registerIOBuffer(&readData[0], readData.size());
  ASSERT_OK(regReadBuf);
  auto readBuffer = std::move(*regReadBuf);

  auto regWriteBuf = storageClient_->registerIOBuffer(&writeData[0], writeData.size());
  ASSERT_OK(regWriteBuf);
  auto writeBuffer = std::move(*regWriteBuf);

  // enable checksum for read/write IO
  clientConfig_.set_chunk_checksum_type(ChecksumType::CRC32C);
  client::WriteOptions writeOptions;
  writeOptions.set_enableChecksum(true);
  client::ReadOptions readOptions;
  readOptions.set_enableChecksum(true);
  readOptions.targetSelection().set_mode(TargetSelectionMode::RoundRobin);

  enum WritePattern {
    SEQWRITE = 1,
    JUMPWRITE,
    RANDWRITE,
  };

  for (WritePattern pattern : {SEQWRITE, JUMPWRITE, RANDWRITE}) {
    ChunkId chunkId(1 /*high*/, pattern /*low*/);
    std::vector<uint8_t> chunkData;
    size_t offset = 0;
    size_t length = 0;

    for (size_t writeIndex = 1; writeIndex <= 100; writeIndex++) {
      switch (pattern) {
        case SEQWRITE:
          offset += length;
          break;
        case JUMPWRITE:
          offset += length + folly::Random::rand64(0, length / 2);
          break;
        case RANDWRITE:
          offset = folly::Random::rand64(0, setupConfig_.chunk_size());
          break;
      }

      if (offset + 1 >= setupConfig_.chunk_size()) continue;
      length = folly::Random::rand64(1, (setupConfig_.chunk_size() - offset) / 2);

      XLOGF(INFO,
            "Verify {} checksum #{}: offset {} length {} chunk size {}",
            magic_enum::enum_name(pattern),
            writeIndex,
            offset,
            length,
            chunkData.size());

      // generate random chunk data
      for (size_t byteIndex = 0; byteIndex + sizeof(uint64_t) < length; byteIndex += sizeof(uint64_t)) {
        auto dataPtr = reinterpret_cast<uint64_t *>(&writeData[byteIndex]);
        *dataPtr = folly::Random::rand64();
      }

      // write to a random offset in the chunk
      auto writeIO =
          storageClient_
              ->createWriteIO(chainId, chunkId, offset, length, setupConfig_.chunk_size(), &writeData[0], &writeBuffer);
      folly::coro::blockingWait(storageClient_->write(writeIO, flat::UserInfo(), writeOptions));
      ASSERT_RESULT_EQ(writeIO.length, writeIO.result.lengthInfo);

      // verify checksum of the write data
      ASSERT_EQ(folly::crc32c(&writeData[0], *writeIO.result.lengthInfo), writeIO.localChecksum().value);
      // update chunk data and compute the chunk checksum
      if (offset + length > chunkData.size()) chunkData.resize(offset + length);
      std::memcpy(&chunkData[offset], &writeData[0], *writeIO.result.lengthInfo);
      ASSERT_EQ(folly::crc32c(&chunkData[0], chunkData.size()), writeIO.result.checksum.value);

      {
        // read back the write data
        auto readIO = storageClient_->createReadIO(chainId, chunkId, offset, length, &readData[0], &readBuffer);
        folly::coro::blockingWait(storageClient_->read(readIO, flat::UserInfo(), readOptions));
        ASSERT_RESULT_EQ(readIO.length, readIO.result.lengthInfo);

        // verify checksum of the read data
        ASSERT_EQ(folly::crc32c(&readData[0], *readIO.result.lengthInfo), readIO.result.checksum.value);
        // compare with checksum of write data
        ASSERT_EQ(writeIO.localChecksum().value, readIO.result.checksum.value);
      }

      {
        // read the entire chunk
        auto readIO =
            storageClient_->createReadIO(chainId, chunkId, 0, setupConfig_.chunk_size(), &readData[0], &readBuffer);
        folly::coro::blockingWait(storageClient_->read(readIO, flat::UserInfo(), readOptions));
        ASSERT_OK(readIO.result.lengthInfo);

        // verify checksum of the read data
        ASSERT_EQ(folly::crc32c(&readData[0], *readIO.result.lengthInfo), readIO.result.checksum.value);
        // compare with chunk checksum
        ASSERT_EQ(writeIO.result.checksum.value, readIO.result.checksum.value);
      }
    }
  }
}

TEST_P(TestStorageClientInterface, QueryRemoveTruncateChunks) {
  ChainId chainId = firstChainId_;
  ChunkId chunkId(1 /*high*/, 0 /*low*/);
  const uint32_t maxNumResultsPerQuery = serverConfigs_.front().storage().max_num_results_per_query();

  for (uint32_t numChunks : {1U,
                             maxNumResultsPerQuery - 1,
                             maxNumResultsPerQuery,
                             maxNumResultsPerQuery + 1,
                             2 * maxNumResultsPerQuery - 2,
                             2 * maxNumResultsPerQuery,
                             2 * maxNumResultsPerQuery + 2,
                             folly::Random::rand32(1, 3 * maxNumResultsPerQuery)}) {
    uint32_t writeLen = setupConfig_.chunk_size() / 2;
    std::vector<uint8_t> writeData(writeLen, 0xFF);

    auto result = writeToChunks(chainId, ChunkId(1, 0), ChunkId(1, numChunks), writeData);
    ASSERT_TRUE(result);

    {
      // truncate chunks
      std::vector<TruncateChunkOp> truncateOps;
      for (uint32_t chunkIndex = 0; chunkIndex < numChunks; chunkIndex++) {
        auto op = storageClient_->createTruncateOp(chainId,
                                                   ChunkId(chunkId, chunkIndex),
                                                   setupConfig_.chunk_size(),
                                                   setupConfig_.chunk_size());
        truncateOps.push_back(std::move(op));
      }

      folly::coro::blockingWait(storageClient_->truncateChunks(truncateOps, flat::UserInfo()));

      for (const auto &op : truncateOps) {
        ASSERT_OK(op.result.lengthInfo);
        ASSERT_EQ(op.chunkLen, op.result.lengthInfo.value());
      }
    }

    {
      // read chunks created by truncate ops
      for (uint32_t chunkIndex = 0; chunkIndex < numChunks; chunkIndex++) {
        std::vector<uint8_t> readData(setupConfig_.chunk_size(), 0x0);
        auto result = readFromChunk(chainId, ChunkId(chunkId, chunkIndex), readData);
        ASSERT_OK(result.lengthInfo);
        ASSERT_EQ(setupConfig_.chunk_size(), result.lengthInfo.value());

        for (size_t index = 0; index < readData.size(); index++) {
          if (index < writeLen)
            ASSERT_EQ(0xFF, readData[index]);  // the written part
          else
            ASSERT_EQ(0x00, readData[index]);  // the extended part
        }
      }
    }

    {
      // query only last chunk
      auto queryOp = storageClient_->createQueryOp(chainId,
                                                   ChunkId(chunkId, 0),
                                                   ChunkId(chunkId, numChunks),
                                                   1 /*maxNumChunkIdsToProcess*/);

      folly::coro::blockingWait(storageClient_->queryLastChunk(std::span(&queryOp, 1), flat::UserInfo()));

      ASSERT_OK(queryOp.result.statusCode);
      ASSERT_EQ(ChunkId(chunkId, numChunks - 1).data(), queryOp.result.lastChunkId.data());
      ASSERT_EQ(setupConfig_.chunk_size(), queryOp.result.lastChunkLen);
      ASSERT_EQ(setupConfig_.chunk_size(), queryOp.result.totalChunkLen);
      ASSERT_EQ(1, queryOp.result.totalNumChunks);
      ASSERT_TRUE(queryOp.result.moreChunksInRange || numChunks <= 1);
    }

    if (numChunks > 1) {
      // query half of the chunks
      auto halfNumChunks = numChunks / 2;
      auto queryOp = storageClient_->createQueryOp(chainId,
                                                   ChunkId(chunkId, 0),
                                                   ChunkId(chunkId, numChunks),
                                                   halfNumChunks /*maxNumChunkIdsToProcess*/);

      folly::coro::blockingWait(storageClient_->queryLastChunk(std::span(&queryOp, 1), flat::UserInfo()));

      ASSERT_OK(queryOp.result.statusCode);
      ASSERT_EQ(setupConfig_.chunk_size(), queryOp.result.lastChunkLen);
      ASSERT_EQ(setupConfig_.chunk_size() * halfNumChunks, queryOp.result.totalChunkLen);
      ASSERT_EQ(halfNumChunks, queryOp.result.totalNumChunks);
      ASSERT_TRUE(queryOp.result.moreChunksInRange);
    }

    {
      // query all chunks
      auto queryOp = storageClient_->createQueryOp(chainId,
                                                   ChunkId(chunkId, 0),
                                                   ChunkId(chunkId, numChunks),
                                                   numChunks /*maxNumChunkIdsToProcess*/);

      folly::coro::blockingWait(storageClient_->queryLastChunk(std::span(&queryOp, 1), flat::UserInfo()));

      ASSERT_OK(queryOp.result.statusCode);
      ASSERT_EQ(ChunkId(chunkId, numChunks - 1).data(), queryOp.result.lastChunkId.data());
      ASSERT_EQ(setupConfig_.chunk_size(), queryOp.result.lastChunkLen);
      ASSERT_EQ(setupConfig_.chunk_size() * numChunks, queryOp.result.totalChunkLen);
      ASSERT_EQ(numChunks, queryOp.result.totalNumChunks);
      ASSERT_FALSE(queryOp.result.moreChunksInRange);
    }

    {
      // query the max range
      auto queryOp = storageClient_->createQueryOp(chainId,
                                                   ChunkId(chunkId, 0),
                                                   ChunkId(chunkId, UINT32_MAX),
                                                   UINT32_MAX /*maxNumChunkIdsToProcess*/);

      folly::coro::blockingWait(storageClient_->queryLastChunk(std::span(&queryOp, 1), flat::UserInfo()));

      ASSERT_OK(queryOp.result.statusCode);
      ASSERT_EQ(setupConfig_.chunk_size(), queryOp.result.lastChunkLen);
      ASSERT_EQ(setupConfig_.chunk_size() * numChunks, queryOp.result.totalChunkLen);
      ASSERT_EQ(numChunks, queryOp.result.totalNumChunks);
      ASSERT_FALSE(queryOp.result.moreChunksInRange);
    }

    {
      // remove the last chunk
      auto removeOp = storageClient_->createRemoveOp(chainId,
                                                     ChunkId(chunkId, 0),
                                                     ChunkId(chunkId, numChunks),
                                                     1 /*maxNumChunkIdsToProcess*/);

      folly::coro::blockingWait(storageClient_->removeChunks(std::span(&removeOp, 1), flat::UserInfo()));

      ASSERT_OK(removeOp.result.statusCode);
      ASSERT_EQ(1, removeOp.result.numChunksRemoved);
      ASSERT_TRUE(removeOp.result.moreChunksInRange || numChunks <= 1);
    }

    {
      // remove the remaining chunks
      auto removeOp = storageClient_->createRemoveOp(chainId,
                                                     ChunkId(chunkId, 0),
                                                     ChunkId(chunkId, numChunks),
                                                     numChunks /*maxNumChunkIdsToProcess*/);

      folly::coro::blockingWait(storageClient_->removeChunks(std::span(&removeOp, 1), flat::UserInfo()));

      ASSERT_OK(removeOp.result.statusCode);
      ASSERT_EQ(numChunks - 1, removeOp.result.numChunksRemoved);
      ASSERT_FALSE(removeOp.result.moreChunksInRange);
    }

    {
      // check if chunks are removed
      auto queryOp = storageClient_->createQueryOp(chainId, ChunkId(chunkId, 0), ChunkId(chunkId, numChunks));

      folly::coro::blockingWait(storageClient_->queryLastChunk(std::span(&queryOp, 1), flat::UserInfo()));

      ASSERT_TRUE(queryOp.result.statusCode);
      ASSERT_EQ(ChunkId().data(), queryOp.result.lastChunkId.data());
      ASSERT_EQ(0, queryOp.result.lastChunkLen);
      ASSERT_EQ(0, queryOp.result.totalChunkLen);
      ASSERT_EQ(0, queryOp.result.totalNumChunks);
      ASSERT_FALSE(queryOp.result.moreChunksInRange);
    }
  }
}

TEST_P(TestStorageClientInterface, RemoveChunksFlagsAndExpectedTag) {
  if (setupConfig_.client_impl_type() != StorageClient::ImplementationType::RPC) {
    GTEST_SKIP();
  }

  const auto chainId = firstChainId_;
  const ChunkId chunkId(2 /*high*/, 0 /*low*/);
  const auto chunkSize = setupConfig_.chunk_size();
  std::vector<uint8_t> data(chunkSize, 0xAB);
  auto regRes = storageClient_->registerIOBuffer(data.data(), data.size());
  ASSERT_OK(regRes);
  auto ioBuffer = std::move(*regRes);

  auto writeIO = storageClient_->createWriteIO(chainId,
                                               chunkId,
                                               0 /*offset*/,
                                               chunkSize /*length*/,
                                               chunkSize,
                                               data.data(),
                                               &ioBuffer,
                                               UpdateFlags{},
                                               "" /*expectedTag*/,
                                               "remove-tag" /*desiredTag*/);
  folly::coro::blockingWait(storageClient_->write(writeIO, flat::UserInfo()));
  ASSERT_OK(writeIO.result.lengthInfo);

  serverConfigs_.front().storage().set_reject_non_blob_client(true);

  auto staleTagOp = storageClient_->createRemoveOp(chainId,
                                                   chunkId,
                                                   chunkId.incrementedAsBigEndian(),
                                                   1,
                                                   UpdateFlags::FromBlobClient,
                                                   "stale-tag",
                                                   0 /*maxAccessTimestamp*/);
  folly::coro::blockingWait(storageClient_->removeChunks({&staleTagOp, 1}, flat::UserInfo()));
  ASSERT_EQ(staleTagOp.statusCode(), StorageClientCode::kChunkETagMismatch);

  auto missingFlagOp = storageClient_->createRemoveOp(chainId,
                                                      chunkId,
                                                      chunkId.incrementedAsBigEndian(),
                                                      1,
                                                      UpdateFlags{},
                                                      "remove-tag",
                                                      0 /*maxAccessTimestamp*/);
  folly::coro::blockingWait(storageClient_->removeChunks({&missingFlagOp, 1}, flat::UserInfo()));
  ASSERT_EQ(missingFlagOp.statusCode(), StorageClientCode::kInvalidArg);

  auto removeOp = storageClient_->createRemoveOp(chainId,
                                                 chunkId,
                                                 chunkId.incrementedAsBigEndian(),
                                                 1,
                                                 UpdateFlags::FromBlobClient,
                                                 "remove-tag",
                                                 0 /*maxAccessTimestamp*/);
  folly::coro::blockingWait(storageClient_->removeChunks({&removeOp, 1}, flat::UserInfo()));
  ASSERT_OK(removeOp.result.statusCode);
  ASSERT_EQ(removeOp.result.numChunksRemoved, 1);
}

// A remove op with end == begin.rangeEndForCurrentChunk() removes exactly `begin`: unlike an
// incrementedAsBigEndian() range it must not touch a longer chunk id that extends `begin`
// (possible in variable-length namespaces), and it must work regardless of the server's
// point_query_strategy because the client sends it through the update path, not a range scan.
TEST_P(TestStorageClientInterface, PointRemoveExactChunk) {
  if (setupConfig_.client_impl_type() != StorageClient::ImplementationType::RPC) {
    GTEST_SKIP();
  }

  const auto chainId = firstChainId_;
  const ChunkId chunkId(4 /*high*/, 0 /*low*/);
  const ChunkId extensionId(std::string(chunkId.data()) + '\x01');
  const auto chunkSize = setupConfig_.chunk_size();
  std::vector<uint8_t> data(chunkSize, 0xEF);
  auto regRes = storageClient_->registerIOBuffer(data.data(), data.size());
  ASSERT_OK(regRes);
  auto ioBuffer = std::move(*regRes);

  for (const auto &id : {chunkId, extensionId}) {
    auto writeIO =
        storageClient_
            ->createWriteIO(chainId, id, 0 /*offset*/, chunkSize /*length*/, chunkSize, data.data(), &ioBuffer);
    folly::coro::blockingWait(storageClient_->write(writeIO, flat::UserInfo()));
    ASSERT_OK(writeIO.result.lengthInfo);
  }

  // The extension id falls inside [chunkId, chunkId.incrementedAsBigEndian()) but a point
  // remove must leave it untouched.
  auto removeOp = storageClient_->createRemoveOp(chainId, chunkId, chunkId.rangeEndForCurrentChunk(), 1);
  folly::coro::blockingWait(storageClient_->removeChunks({&removeOp, 1}, flat::UserInfo()));
  ASSERT_OK(removeOp.result.statusCode);
  ASSERT_EQ(1, removeOp.result.numChunksRemoved);
  ASSERT_FALSE(removeOp.result.moreChunksInRange);

  auto queryOp = storageClient_->createQueryOp(chainId, chunkId, chunkId.incrementedAsBigEndian());
  folly::coro::blockingWait(storageClient_->queryLastChunk({&queryOp, 1}, flat::UserInfo()));
  ASSERT_OK(queryOp.result.statusCode);
  ASSERT_EQ(1, queryOp.result.totalNumChunks);
  ASSERT_EQ(extensionId.data(), queryOp.result.lastChunkId.data());

  // Point remove of a now-absent chunk succeeds with nothing removed, like a range remove.
  auto removeAgainOp = storageClient_->createRemoveOp(chainId, chunkId, chunkId.rangeEndForCurrentChunk(), 1);
  folly::coro::blockingWait(storageClient_->removeChunks({&removeAgainOp, 1}, flat::UserInfo()));
  ASSERT_OK(removeAgainOp.result.statusCode);
  ASSERT_EQ(0, removeAgainOp.result.numChunksRemoved);

  auto removeExtensionOp =
      storageClient_->createRemoveOp(chainId, extensionId, extensionId.rangeEndForCurrentChunk(), 1);
  folly::coro::blockingWait(storageClient_->removeChunks({&removeExtensionOp, 1}, flat::UserInfo()));
  ASSERT_OK(removeExtensionOp.result.statusCode);
  ASSERT_EQ(1, removeExtensionOp.result.numChunksRemoved);
}

TEST_P(TestStorageClientInterface, GuardedRangeRemoveReportsPartialProgress) {
  if (setupConfig_.client_impl_type() != StorageClient::ImplementationType::RPC) {
    GTEST_SKIP();
  }

  const auto chainId = firstChainId_;
  const ChunkId firstChunkId(3 /*high*/, 0 /*low*/);
  const auto chunkSize = setupConfig_.chunk_size();
  std::vector<uint8_t> data(chunkSize, 0xCD);
  auto regRes = storageClient_->registerIOBuffer(data.data(), data.size());
  ASSERT_OK(regRes);
  auto ioBuffer = std::move(*regRes);

  auto writeChunk = [&](const ChunkId &chunkId, const ETag &desiredTag) {
    auto writeIO = storageClient_->createWriteIO(chainId,
                                                 chunkId,
                                                 0 /*offset*/,
                                                 chunkSize /*length*/,
                                                 chunkSize,
                                                 data.data(),
                                                 &ioBuffer,
                                                 UpdateFlags{},
                                                 "" /*expectedTag*/,
                                                 desiredTag);
    folly::coro::blockingWait(storageClient_->write(writeIO, flat::UserInfo()));
    ASSERT_OK(writeIO.result.lengthInfo);
  };
  writeChunk(firstChunkId, "different-tag");
  writeChunk(firstChunkId.incrementedAsBigEndian(), "guard-tag");

  auto removeOp = storageClient_->createRemoveOp(chainId,
                                                 firstChunkId,
                                                 firstChunkId.incrementedAsBigEndian().incrementedAsBigEndian(),
                                                 2,
                                                 UpdateFlags{},
                                                 "guard-tag",
                                                 0 /*maxAccessTimestamp*/);
  folly::coro::blockingWait(storageClient_->removeChunks({&removeOp, 1}, flat::UserInfo()));

  ASSERT_EQ(removeOp.statusCode(), StorageClientCode::kChunkETagMismatch);
  ASSERT_EQ(removeOp.result.numChunksRemoved, 1);
  ASSERT_EQ(removeOp.numProcessedChunks(), 1);

  auto queryOp = storageClient_->createQueryOp(chainId,
                                               firstChunkId,
                                               firstChunkId.incrementedAsBigEndian().incrementedAsBigEndian(),
                                               2 /*maxNumChunkIdsToProcess*/);
  folly::coro::blockingWait(storageClient_->queryLastChunk({&queryOp, 1}, flat::UserInfo()));
  ASSERT_OK(queryOp.result.statusCode);
  ASSERT_EQ(queryOp.result.totalNumChunks, 1);
  ASSERT_EQ(queryOp.result.lastChunkId, firstChunkId);
}

TEST_P(TestStorageClientInterface, TruncateExtendChunks) {
  ChainId chainId = firstChainId_;
  ChunkId chunkId(1 /*high*/, 0 /*low*/);
  uint32_t numChunks = 3;
  uint32_t writeLen = setupConfig_.chunk_size() / 2;

  std::vector<uint8_t> writeData(writeLen, 0xFF);
  auto result = writeToChunks(chainId, ChunkId(1, 0), ChunkId(1, numChunks), writeData);
  ASSERT_TRUE(result);

  {
    // extend op does not reduce chunk length
    std::vector<TruncateChunkOp> truncateOps;
    for (uint32_t chunkIndex = 0; chunkIndex < numChunks; chunkIndex++) {
      auto op = storageClient_->createTruncateOp(chainId,
                                                 ChunkId(chunkId, chunkIndex),
                                                 writeLen / 2 /* try to reduce chunk length */,
                                                 setupConfig_.chunk_size(),
                                                 true /*onlyExtendChunk*/);
      truncateOps.push_back(std::move(op));
    }

    folly::coro::blockingWait(storageClient_->truncateChunks(truncateOps, flat::UserInfo()));

    for (const auto &op : truncateOps) {
      ASSERT_OK(op.result.lengthInfo);
      ASSERT_EQ(writeLen, op.result.lengthInfo.value());  // still get the original length
    }
  }

  {
    // extend to full chunks
    std::vector<TruncateChunkOp> truncateOps;
    for (uint32_t chunkIndex = 0; chunkIndex < numChunks; chunkIndex++) {
      auto op = storageClient_->createTruncateOp(chainId,
                                                 ChunkId(chunkId, chunkIndex),
                                                 setupConfig_.chunk_size() /* full chunk size */,
                                                 setupConfig_.chunk_size(),
                                                 true /*onlyExtendChunk*/);
      truncateOps.push_back(std::move(op));
    }

    folly::coro::blockingWait(storageClient_->truncateChunks(truncateOps, flat::UserInfo()));

    for (const auto &op : truncateOps) {
      ASSERT_OK(op.result.lengthInfo);
      ASSERT_EQ(setupConfig_.chunk_size(), op.result.lengthInfo.value());
    }
  }

  {
    // read the extended chunks
    for (uint32_t chunkIndex = 0; chunkIndex < numChunks; chunkIndex++) {
      std::vector<uint8_t> readData(setupConfig_.chunk_size(), 0xAA);
      auto result = readFromChunk(chainId, ChunkId(chunkId, chunkIndex), readData);
      ASSERT_OK(result.lengthInfo);
      ASSERT_EQ(setupConfig_.chunk_size(), result.lengthInfo.value());

      for (size_t index = 0; index < readData.size(); index++) {
        if (index < writeLen)
          ASSERT_EQ(0xFF, readData[index]);  // the written part
        else
          ASSERT_EQ(0x00, readData[index]);  // the extended part
      }
    }
  }
}

TEST_P(TestStorageClientInterface, QuerySpaceInfo) {
  auto query = [&] { return folly::coro::blockingWait(storageClient_->querySpaceInfo(storageNodeIds_.front())); };
  auto result = query();
  ASSERT_OK(result);
  ASSERT_FALSE(result->spaceInfos.empty());
  for (const auto &space : result->spaceInfos) {
    EXPECT_FALSE(space.qosRuleIndex);
  }

  if (setupConfig_.client_impl_type() == StorageClient::ImplementationType::InMem) {
    for (const auto &space : result->spaceInfos) {
      EXPECT_EQ(space.mediaType, DiskMediaType::UNKNOWN);
    }
    return;
  }

  const auto &targets = StorageTargetsHelper::storageTargets(*storageServers_.front());
  const auto &mediaTypes = targets.diskMediaTypes();
  ASSERT_EQ(result->spaceInfos.size(), mediaTypes.size());
  for (size_t diskIndex = 0; diskIndex < mediaTypes.size(); ++diskIndex) {
    EXPECT_EQ(result->spaceInfos[diskIndex].path, targets.targetPaths()[diskIndex].string());
    EXPECT_EQ(result->spaceInfos[diskIndex].mediaType, mediaTypes[diskIndex]);
  }

  auto &config = serverConfigs_.front();
  config.targets().set_space_info_cache_timeout(1_h);
  const auto selectedMediaType = mediaTypes.front();
  const auto update = fmt::format(
      "[[storage.user_qos.disk_rules]]\n"
      "[[storage.user_qos.disk_rules]]\n"
      "media_type = \"{}\"\n",
      magic_enum::enum_name(selectedMediaType));
  ASSERT_OK(config.atomicallyUpdate(std::string_view{update}));
  result = query();
  ASSERT_OK(result);
  ASSERT_EQ(result->spaceInfos.size(), mediaTypes.size());
  for (const auto &space : result->spaceInfos) {
    EXPECT_EQ(space.qosRuleIndex, space.mediaType == selectedMediaType ? 1u : 0u);
  }

  ASSERT_OK(config.atomicallyUpdate(std::string_view{"[storage.user_qos]\ndisk_rules = []"}));
  result = query();
  ASSERT_OK(result);
  ASSERT_EQ(result->spaceInfos.size(), mediaTypes.size());
  for (const auto &space : result->spaceInfos) {
    EXPECT_FALSE(space.qosRuleIndex);
  }
}

TEST_P(TestStorageClientInterface, CreateTarget) {
  CreateTargetReq req;
  req.targetId = TargetId{255};
  req.chainId = ChainId{255};
  req.diskIndex = 0;
  auto result = folly::coro::blockingWait(storageClient_->createTarget(NodeId{1}, req));
  ASSERT_OK(result);
}

TEST_P(TestStorageClientInterface, GetAllChunkMetadata) {
  ChainId chainId = firstChainId_;
  ChunkId chunkId(1 /*high*/, 0 /*low*/);
  uint32_t numChunks = 3;

  std::vector<uint8_t> writeData(setupConfig_.chunk_size(), 0xFF);
  auto result = writeToChunks(chainId, chunkId, ChunkId(chunkId, numChunks), writeData);
  ASSERT_TRUE(result);

  auto routingInfo = getRoutingInfo();
  ASSERT_TRUE(routingInfo);
  auto chainInfo = routingInfo->getChain(chainId);
  ASSERT_TRUE(chainInfo);

  for (const auto targetInfo : chainInfo->targets) {
    auto chunkMetaVec = folly::coro::blockingWait(storageClient_->getAllChunkMetadata(chainId, targetInfo.targetId));
    ASSERT_OK(chunkMetaVec);

    std::set<ChunkId> uniqChunkIds;
    for (const auto &chunkMeta : *chunkMetaVec) {
      ASSERT_EQ(ChunkVer{1}, chunkMeta.commitVer);
      ASSERT_EQ(setupConfig_.chunk_size(), chunkMeta.length);
      uniqChunkIds.insert(chunkMeta.chunkId);
    }

    ASSERT_EQ(numChunks, uniqChunkIds.size());
    ASSERT_EQ(chunkId, *uniqChunkIds.begin());
    ASSERT_EQ(ChunkId(chunkId, numChunks - 1), *uniqChunkIds.rbegin());

    std::optional<ChunkId> nextBegin = ChunkId(chunkId, 1);
    auto full = folly::coro::blockingWait(
        storageClient_->getAllChunkMetadata(chainId, targetInfo.targetId, *nextBegin, 0, &nextBegin));
    ASSERT_OK(full);
    EXPECT_FALSE(nextBegin);
    ASSERT_EQ(full->size(), numChunks);
    std::set<ChunkId> fullIds;
    for (const auto &meta : *full) fullIds.insert(meta.chunkId);
    EXPECT_EQ(fullIds, uniqChunkIds);

    nextBegin = chunkId;
    auto invalid = folly::coro::blockingWait(storageClient_->getAllChunkMetadata(chainId,
                                                                                 targetInfo.targetId,
                                                                                 {},
                                                                                 kMaxChunkMetadataPageSize + 1,
                                                                                 &nextBegin));
    ASSERT_ERROR(invalid, StorageClientCode::kInvalidArg);
    EXPECT_EQ(nextBegin, chunkId);

    constexpr uint32_t pageSize = 2;
    auto first = folly::coro::blockingWait(
        storageClient_->getAllChunkMetadata(chainId, targetInfo.targetId, {}, pageSize, &nextBegin));
    ASSERT_OK(first);
    ASSERT_EQ(first->size(), pageSize);
    ASSERT_TRUE(nextBegin);

    const auto firstUnreturned = *nextBegin;
    auto last = folly::coro::blockingWait(
        storageClient_->getAllChunkMetadata(chainId, targetInfo.targetId, *nextBegin, pageSize, &nextBegin));
    ASSERT_OK(last);
    ASSERT_EQ(last->size(), 1u);
    EXPECT_EQ(last->front().chunkId, firstUnreturned);
    EXPECT_FALSE(nextBegin);
    for (const auto *page : {&*first, &*last}) {
      for (const auto &meta : *page) EXPECT_EQ(uniqChunkIds.erase(meta.chunkId), 1u);
    }
    EXPECT_TRUE(uniqChunkIds.empty());
  }
}

TEST_P(TestStorageClientInterface, ListChunks) {
  ChainId chainId = firstChainId_;
  ChunkId chunkId(1 /*high*/, 0 /*low*/);
  uint32_t numChunks = 10;

  auto startTime = UtcTime::now();
  std::vector<uint8_t> writeData(setupConfig_.chunk_size(), 0xFF);
  auto result = writeToChunks(chainId, chunkId, ChunkId(chunkId, numChunks), writeData);
  ASSERT_TRUE(result);
  auto endTime = UtcTime::now();

  {
    // list all chunks
    auto op = storageClient_->createListChunksOp(chainId, chunkId, ChunkId(chunkId, numChunks), UINT32_MAX);
    ASSERT_OK(folly::coro::blockingWait(storageClient_->listChunks(std::span(&op, 1), flat::UserInfo())));
    ASSERT_TRUE(op.status().isOK());
    ASSERT_EQ(op.chunkMetaVec()->size(), numChunks);
    ASSERT_EQ(op.numProcessedChunks(), numChunks);
    fmt::println("{}", op.chunkMetaVec()->at(0));
  }

  if (GetParam().client_impl_type() != storage::client::StorageClient::ImplementationType::InMem) {
    // list all chunks
    auto op = storageClient_->createListCRChunksByTimestampOp(chainId, {startTime, endTime}, UINT32_MAX);
    ASSERT_OK(folly::coro::blockingWait(storageClient_->listChunks(std::span(&op, 1), flat::UserInfo())));
    ASSERT_TRUE(op.status().isOK());
    ASSERT_EQ(op.chunkMetaVec()->size(), numChunks);
    ASSERT_EQ(op.numProcessedChunks(), numChunks);
    fmt::println("{}", op.chunkMetaVec()->at(0));

    auto op2 = storageClient_->createListCRChunksByTimestampOp(chainId, {endTime, UtcTime::now()}, UINT32_MAX);
    ASSERT_OK(folly::coro::blockingWait(storageClient_->listChunks(std::span(&op2, 1), flat::UserInfo())));
    ASSERT_TRUE(op2.status().isOK());
    ASSERT_EQ(op2.chunkMetaVec()->size(), 0);
    ASSERT_EQ(op2.numProcessedChunks(), 0);

    // list multiple times
    size_t total = 0;
    auto timestampRange = TimestampRange{startTime, endTime};
    while (true) {
      auto op = storageClient_->createListCRChunksByTimestampOp(chainId, timestampRange, folly::Random::rand32(1, 10));
      ASSERT_OK(folly::coro::blockingWait(storageClient_->listChunks(std::span(&op, 1), flat::UserInfo())));
      ASSERT_TRUE(op.status().isOK());
      total += op.chunkMetaVec()->size();
      if (!op.result.moreChunksInRange) break;
      timestampRange = *op.nextTimestampRange;
    }
    ASSERT_EQ(total, numChunks);
  }

  {
    // only list 1 chunk
    auto op = storageClient_->createListChunksOp(chainId, chunkId, ChunkId(chunkId, numChunks), 1);
    ASSERT_OK(folly::coro::blockingWait(storageClient_->listChunks(std::span(&op, 1), flat::UserInfo())));
    ASSERT_TRUE(op.status().isOK());
    ASSERT_EQ(op.chunkMetaVec()->size(), 1);
    ASSERT_EQ(op.numProcessedChunks(), 1);
    ASSERT_EQ(op.chunkMetaVec()->front().chunkId, ChunkId(chunkId, numChunks - 1));

    // continue list chunks
    auto op2 = storageClient_->createListChunksOp(chainId,
                                                  ChunkId(chunkId, 1),
                                                  op.chunkMetaVec()->front().chunkId,
                                                  UINT32_MAX);
    ASSERT_OK(folly::coro::blockingWait(storageClient_->listChunks(std::span(&op2, 1), flat::UserInfo())));
    ASSERT_TRUE(op2.status().isOK());
    ASSERT_EQ(op2.chunkMetaVec()->size(), numChunks - 2);
    ASSERT_EQ(op2.numProcessedChunks(), numChunks - 2);
    ASSERT_EQ(op2.chunkMetaVec()->back().chunkId, ChunkId(chunkId, 1));
  }

  {
    std::vector<ListChunksOp> ops;
    ops.push_back(storageClient_->createListChunksOp(chainId, ChunkId(chunkId, 0), ChunkId(chunkId, 5), UINT32_MAX));
    ops.push_back(storageClient_->createListChunksOp(chainId, ChunkId(chunkId, 5), ChunkId(chunkId, 99), UINT32_MAX));
    ASSERT_OK(folly::coro::blockingWait(storageClient_->listChunks(ops, flat::UserInfo())));

    ASSERT_TRUE(ops[0].status().isOK());
    ASSERT_EQ(ops[0].chunkMetaVec()->size(), 5);
    ASSERT_EQ(ops[0].numProcessedChunks(), 5);
    ASSERT_TRUE(ops[1].status().isOK());
    ASSERT_EQ(ops[1].chunkMetaVec()->size(), 5);
    ASSERT_EQ(ops[1].numProcessedChunks(), 5);
  }
}

TEST_P(TestStorageClientInterface, OrderedChunkRanges) {
  if (setupConfig_.client_impl_type() == StorageClient::ImplementationType::Blob) {
    GTEST_SKIP() << "The blob namespace uses legacy chunk IDs";
  }

  const auto id = [](std::string_view bytes) { return ChunkId(bytes); };
  const std::vector<ChunkId> ids{id(std::string_view("\x80", 1)),
                                 id(std::string_view("\x80\0", 2)),
                                 id(std::string_view("\x80\0\0", 3)),
                                 id(std::string_view("\x80"
                                                     "a",
                                                     2)),
                                 id(std::string_view("\x80"
                                                     "a\0",
                                                     3)),
                                 id(std::string_view("\x80"
                                                     "a\xff",
                                                     3)),
                                 id(std::string_view("\x80"
                                                     "b",
                                                     2)),
                                 id(std::string_view("\x81", 1)),
                                 id(std::string_view("\xff", 1)),
                                 id(std::string_view("\xff\0", 2))};
  const auto end = id(std::string_view("\xff\xff", 2));
  const auto legacy = id(std::string_view("\x7f", 1));
  std::vector<uint8_t> data(128, 0xab);
  for (const auto &chunkId : ids) {
    ASSERT_RESULT_EQ(data.size(), writeToChunk(firstChainId_, chunkId, data).lengthInfo);
  }
  ASSERT_RESULT_EQ(data.size(), writeToChunk(firstChainId_, legacy, data).lengthInfo);

  // A page ending at a prefix must resume at its first extension, not skip that subtree.
  ChunkIdRange range{ids.front(), end, 1};
  for (size_t index = 0; index < ids.size(); ++index) {
    auto op = storageClient_->createListChunksOp(firstChainId_, range.begin, range.end, 1);
    ASSERT_OK(folly::coro::blockingWait(storageClient_->listChunks({&op, 1}, {})));
    ASSERT_OK(op.result.statusCode);
    ASSERT_EQ(op.result.chunkMetaVec.size(), 1);
    EXPECT_EQ(op.result.chunkMetaVec.front().chunkId, ids[index]);
    EXPECT_EQ(op.result.moreChunksInRange, index + 1 < ids.size());
    range.advancePast(op.result.chunkMetaVec.back().chunkId);
  }

  auto point = storageClient_->createListChunksOp(firstChainId_, ids.front(), ids.front().rangeEndForCurrentChunk(), 4);
  ASSERT_OK(folly::coro::blockingWait(storageClient_->listChunks({&point, 1}, {})));
  ASSERT_OK(point.result.statusCode);
  ASSERT_EQ(point.result.chunkMetaVec.size(), 1);
  EXPECT_EQ(point.result.chunkMetaVec.front().chunkId, ids.front());
  EXPECT_FALSE(point.result.moreChunksInRange);

  auto last = storageClient_->createQueryOp(firstChainId_, ids.front(), end);
  ASSERT_OK(folly::coro::blockingWait(storageClient_->queryLastChunk({&last, 1}, {})));
  ASSERT_ERROR(last.result.statusCode, StorageClientCode::kInvalidArg);
  auto lastPoint = storageClient_->createQueryOp(firstChainId_, ids.front(), ids.front().rangeEndForCurrentChunk());
  ASSERT_OK(folly::coro::blockingWait(storageClient_->queryLastChunk({&lastPoint, 1}, {})));
  ASSERT_OK(lastPoint.result.statusCode);
  EXPECT_EQ(lastPoint.result.lastChunkId, ids.front());

  auto crossing = storageClient_->createListChunksOp(firstChainId_, legacy, ids[1], 1);
  ASSERT_OK(folly::coro::blockingWait(storageClient_->listChunks({&crossing, 1}, {})));
  ASSERT_ERROR(crossing.result.statusCode, StorageClientCode::kInvalidArg);
  auto low = storageClient_->createListChunksOp(firstChainId_, legacy, ids.front(), 1);
  ASSERT_OK(folly::coro::blockingWait(storageClient_->listChunks({&low, 1}, {})));
  ASSERT_OK(low.result.statusCode);
  ASSERT_EQ(low.result.chunkMetaVec.size(), 1);
  EXPECT_EQ(low.result.chunkMetaVec.front().chunkId, legacy);

  if (auto *rpc = dynamic_cast<StorageClientImpl *>(storageClient_.get())) {
    std::vector<ListChunksOp> validSubs;
    validSubs.push_back(rpc->createListChunksOp(firstChainId_, ids.front(), end, 2));
    validSubs.push_back(rpc->createListChunksOp(firstChainId_, legacy, ids.front(), 2));
    auto invalidSub = rpc->createListChunksOp(firstChainId_, legacy, ids[1], 1);
    std::vector<MultiListChunksOp> parents;
    parents.push_back(rpc->createMultiListChunksOp(validSubs));
    parents.push_back(rpc->createMultiListChunksOp({&invalidSub, 1}));
    ASSERT_OK(folly::coro::blockingWait(rpc->batchMultiListChunks(parents, {})));
    ASSERT_OK(parents[0].result.statusCode);
    ASSERT_ERROR(parents[1].result.statusCode, StorageClientCode::kInvalidArg);
    ASSERT_OK(validSubs[0].result.statusCode);
    ASSERT_EQ(validSubs[0].result.chunkMetaVec.size(), 2);
    EXPECT_EQ(validSubs[0].result.chunkMetaVec[0].chunkId, ids[0]);
    EXPECT_EQ(validSubs[0].result.chunkMetaVec[1].chunkId, ids[1]);
    ASSERT_OK(validSubs[1].result.statusCode);
    ASSERT_EQ(validSubs[1].result.chunkMetaVec.size(), 1);
    EXPECT_EQ(validSubs[1].result.chunkMetaVec.front().chunkId, legacy);
  }

  // More than one internal query page, followed by another limited remove call.
  auto remove = storageClient_->createRemoveOp(firstChainId_, ids.front(), end, 4);
  ASSERT_OK(folly::coro::blockingWait(storageClient_->removeChunks({&remove, 1}, {})));
  ASSERT_OK(remove.result.statusCode);
  EXPECT_EQ(remove.result.numChunksRemoved, 4);
  EXPECT_TRUE(remove.result.moreChunksInRange);
  auto remaining = storageClient_->createListChunksOp(firstChainId_, ids.front(), end, 100);
  ASSERT_OK(folly::coro::blockingWait(storageClient_->listChunks({&remaining, 1}, {})));
  ASSERT_OK(remaining.result.statusCode);
  ASSERT_EQ(remaining.result.chunkMetaVec.size(), ids.size() - 4);
  EXPECT_EQ(remaining.result.chunkMetaVec.front().chunkId, ids[4]);

  auto removeRest = storageClient_->createRemoveOp(firstChainId_, ids.front(), end, UINT32_MAX);
  ASSERT_OK(folly::coro::blockingWait(storageClient_->removeChunks({&removeRest, 1}, {})));
  ASSERT_OK(removeRest.result.statusCode);
  EXPECT_EQ(removeRest.result.numChunksRemoved, ids.size() - 4);
  EXPECT_FALSE(removeRest.result.moreChunksInRange);
  auto empty = storageClient_->createListChunksOp(firstChainId_, ids.front(), end, 1);
  ASSERT_OK(folly::coro::blockingWait(storageClient_->listChunks({&empty, 1}, {})));
  ASSERT_OK(empty.result.statusCode);
  EXPECT_TRUE(empty.result.chunkMetaVec.empty());
  EXPECT_FALSE(empty.result.moreChunksInRange);
  ASSERT_OK(folly::coro::blockingWait(storageClient_->listChunks({&low, 1}, {})));
  ASSERT_OK(low.result.statusCode);
  EXPECT_EQ(low.result.chunkMetaVec.size(), 1);
}

TEST_P(TestStorageClientInterface, OrderedQueryLastChunkServerValidation) {
  if (setupConfig_.client_impl_type() != StorageClient::ImplementationType::RPC) {
    GTEST_SKIP() << "Exercise the server directly, independently of client validation";
  }
  auto &components = StorageServerHelper::components(*storageServers_.front());
  auto target = components.targetMap.getByChainId({firstChainId_}, true);
  ASSERT_OK(target);
  storage::QueryLastChunkReq req;
  req.payloads.push_back(
      {(*target)->vChainId, {ChunkId(std::string_view("\x80", 1)), ChunkId(std::string_view("\x81", 1)), 1}});
  ServiceRequestContext context;
  auto result = folly::coro::blockingWait(components.storageOperator.queryLastChunk(context, req));
  ASSERT_OK(result);
  ASSERT_EQ(result->results.size(), 1);
  ASSERT_ERROR(result->results.front().statusCode, StatusCode::kInvalidArg);
}

TEST_P(TestStorageClientInterface, BatchCopy) {
  // todo: fix this
  if (setupConfig_.client_impl_type() == StorageClient::ImplementationType::Blob) {
    GTEST_SKIP();
  }

  ChainId chainId = firstChainId_;
  ChunkId srcChunkId(1, 0), dstChunkId(2, 0);

  // 0(full), 1 (3bytes at begin), 2 (not exist), 3 (4bytes)
  std::vector<uint8_t> data(setupConfig_.chunk_size(), 0xFF);
  ASSERT_OK(writeToChunk(chainId, ChunkId(1, 0), data).lengthInfo);
  ASSERT_OK(writeToChunk(chainId, ChunkId(1, 1), data, 0, 3).lengthInfo);
  ASSERT_OK(writeToChunk(chainId, ChunkId(1, 3), data, 0, 4).lengthInfo);

  std::vector<client::CopyIO> copyIOs{};
  // read and check fill zero
  copyIOs.push_back(
      storageClient_->createCopyIO(chainId,
                                   ChunkId(2, 0),
                                   setupConfig_.chunk_size() * 4,
                                   {SourceChunk(chainId, ChunkId(1, 0), ChunkVer{1}, 0, setupConfig_.chunk_size()),
                                    SourceChunk(chainId, ChunkId(1, 1), ChunkVer{1}, 0, setupConfig_.chunk_size()),
                                    SourceChunk(chainId, ChunkId(1, 2), ChunkVer{0}, 0, setupConfig_.chunk_size()),
                                    SourceChunk(chainId, ChunkId(1, 3), ChunkVer{1}, 0, 128)}));
  // no source chunks
  copyIOs.push_back(storageClient_->createCopyIO(chainId, ChunkId(2, 0), setupConfig_.chunk_size() * 4, {}));
  // chunk version not same
  copyIOs.push_back(
      storageClient_->createCopyIO(chainId,
                                   ChunkId(2, 1),
                                   setupConfig_.chunk_size() * 4,
                                   {SourceChunk(chainId, ChunkId(1, 0), ChunkVer{2}, 0, setupConfig_.chunk_size())}));
  copyIOs.push_back(
      storageClient_->createCopyIO(chainId,
                                   ChunkId(2, 2),
                                   setupConfig_.chunk_size() * 4,
                                   {SourceChunk(chainId, ChunkId(1, 0), ChunkVer{0}, 0, setupConfig_.chunk_size())}));
  copyIOs.push_back(
      storageClient_->createCopyIO(chainId,
                                   ChunkId(2, 3),
                                   setupConfig_.chunk_size() * 4,
                                   {SourceChunk(chainId, ChunkId(1, 2), ChunkVer{1}, 0, setupConfig_.chunk_size())}));
  ASSERT_OK(folly::coro::blockingWait(
      storageClient_->batchCopy(std::span(copyIOs.begin(), copyIOs.end()), flat::UserInfo())));
  ASSERT_EQ(copyIOs[0].statusCode(), StatusCode::kOK);
  ASSERT_EQ(copyIOs[1].statusCode(), StorageClientCode::kInvalidArg);
  ASSERT_EQ(copyIOs[2].statusCode(), StorageClientCode::kChunkVersionChanged) << copyIOs[2].status().describe();
  ASSERT_EQ(copyIOs[3].statusCode(), StorageClientCode::kChunkVersionChanged) << copyIOs[3].status().describe();
  ASSERT_EQ(copyIOs[4].statusCode(), StorageClientCode::kChunkVersionChanged) << copyIOs[4].status().describe();

  std::vector<uint8_t> readData(setupConfig_.chunk_size() * 4, 0xAA);
  auto readResult = readFromChunk(chainId, ChunkId(2, 0), readData);
  ASSERT_OK(readResult.lengthInfo);
  ASSERT_EQ(setupConfig_.chunk_size() * 3 + 128, readResult.lengthInfo.value());

  std::vector<uint8_t> expectedData(setupConfig_.chunk_size() * 3 + 128, 0xFF);
  memset(expectedData.data() + setupConfig_.chunk_size() + 3, 0, 2 * setupConfig_.chunk_size() - 3);
  memset(expectedData.data() + 3 * setupConfig_.chunk_size() + 4, 0, 128 - 4);
  ASSERT_EQ(memcmp(expectedData.data(), readData.data(), expectedData.size()), 0);
}

SystemSetupConfig testInMemClient = {
    128_KB /*chunkSize*/,
    1 /*numChains*/,
    1 /*numReplicas*/,
    1 /*numStorageNodes*/,
    {folly::fs::temp_directory_path()} /*dataPaths*/,
    hf3fs::Path() /*clientConfig*/,
    hf3fs::Path() /*serverConfig*/,
    {} /*storageEndpoints*/,
    0 /*serviceLevel*/,
    0 /*listenPort*/,
    StorageClient::ImplementationType::InMem /*clientImplType*/,
};

SystemSetupConfig testRpcClient = {
    128_KB /*chunkSize*/,
    1 /*numChains*/,
    2 /*numReplicas*/,
    2 /*numStorageNodes*/,
    {folly::fs::temp_directory_path()} /*dataPaths*/,
};

SystemSetupConfig testBlobClient = {
    128_KB /*chunkSize*/,
    1 /*numChains*/,
    2 /*numReplicas*/,
    2 /*numStorageNodes*/,
    {folly::fs::temp_directory_path()} /*dataPaths*/,
    hf3fs::Path() /*clientConfig*/,
    hf3fs::Path() /*serverConfig*/,
    {} /*storageEndpoints*/,
    0 /*serviceLevel*/,
    0 /*listenPort*/,
    StorageClient::ImplementationType::Blob /*clientImplType*/,
};

SystemSetupConfig testSmallChunk = {
    512 /*chunkSize*/,
    1 /*numChains*/,
    2 /*numReplicas*/,
    2 /*numStorageNodes*/,
    {folly::fs::temp_directory_path()} /*dataPaths*/,
};

SystemSetupConfig testSmallChunkBlob = {
    512 /*chunkSize*/,
    1 /*numChains*/,
    2 /*numReplicas*/,
    2 /*numStorageNodes*/,
    {folly::fs::temp_directory_path()} /*dataPaths*/,
    hf3fs::Path() /*clientConfig*/,
    hf3fs::Path() /*serverConfig*/,
    {} /*storageEndpoints*/,
    0 /*serviceLevel*/,
    0 /*listenPort*/,
    StorageClient::ImplementationType::Blob /*clientImplType*/,
};

INSTANTIATE_TEST_SUITE_P(
    StorageSubsystem,
    TestStorageClientInterface,
    ::testing::Values(testInMemClient, testRpcClient, testSmallChunk, testBlobClient, testSmallChunkBlob),
    SystemSetupConfig::prettyPrintConfig);

}  // namespace
}  // namespace hf3fs::storage::client
