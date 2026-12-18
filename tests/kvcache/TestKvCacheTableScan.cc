#include <algorithm>
#include <folly/experimental/coro/BlockingWait.h>
#include <gtest/gtest.h>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "client/kvcache/KvCacheClient.h"
#include "client/storage/StorageClientImpl.h"
#include "common/serde/Serde.h"
#include "tests/GtestHelpers.h"
#include "tests/common/net/ib/SetupIB.h"
#include "tests/lib/UnitTestFabric.h"

namespace hf3fs::kvcache {
namespace {

class KvCacheTableScanTest : public test::UnitTestFabric, public ::testing::Test {
 protected:
  KvCacheTableScanTest()
      : UnitTestFabric(test::SystemSetupConfig{128_KB,
                                               1 /*numChains*/,
                                               1 /*numReplicas*/,
                                               1 /*numStorageNodes*/,
                                               {folly::fs::temp_directory_path()}}) {}

  void SetUp() override {
    net::test::SetupIB::SetUpTestSuite();
    ASSERT_TRUE(setUpStorageSystem());
    clientConfig_.retry().set_max_retry_time(1_s);
    ASSERT_TRUE(kvConfig_.table_configs().empty());
    kvClient_ = std::make_unique<KvCacheClient>(kvConfig_, clientConfig_, *mgmtdForClient_);
    ASSERT_OK(kvClient_->start(folly::getKeepAliveToken(&requestExe_)));
  }

  void TearDown() override {
    if (kvClient_) {
      kvClient_->stop();
      kvClient_.reset();
    }
    tearDownStorageSystem();
  }

  struct ExpectedBlob {
    std::string table;
    KvBlobKey key;
    StorageType storageType;
    uint64_t length;
    ETag etag;
  };

  static std::vector<std::string> prefixScanKeys(const std::string &root) {
    return {root,
            root + "-d1",
            root + "-d13",
            "binary",
            std::string("binary\0", 7),
            std::string("binary\0\xff", 8),
            std::string("binary\xff", 7),
            std::string("binary\xff\xff", 8),
            std::string("binary\xff\xff\0", 9),
            "binary" + std::string(32, '\0'),
            "binary" + std::string(32, '\0') + '\xff'};
  }

  void writeInlineChunk(const ChunkId &id,
                        const std::string &bytes,
                        const std::string &etag,
                        std::optional<flat::ChainId> chainId = std::nullopt) {
    auto *raw = dynamic_cast<storage::client::StorageClientImpl *>(storageClient_.get());
    ASSERT_NE(raw, nullptr);
    std::vector<uint8_t> data(bytes.begin(), bytes.end());
    auto checksum = ChecksumInfo::create(ChecksumType::CRC32C, data.data(), data.size());
    auto op = raw->createWriteUpdate(
        chainId.value_or(firstChainId_),
        id,
        0,
        data.size(),
        4_KB,
        data.data(),
        nullptr,
        storage::UpdateFlags::InlineChunk | storage::UpdateFlags::FromBlobClient | storage::UpdateFlags::FailIfExists,
        "",
        etag,
        checksum);
    auto update = raw->createMultiUpdateIO({&op, 1});
    ASSERT_OK(folly::coro::blockingWait(raw->batchMultiUpdate({&update, 1}, flat::UserInfo{})));
    ASSERT_OK(op.result.lengthInfo);
  }

  void writeBlob(const std::string &table, KvBlobKey key, StorageType storageType = StorageType::CR) {
    auto meta = KvCacheBlobMeta::createCR(137, 42, key.root, key.depth, "", {});
    meta.storageType = storageType;
    if (storageType == StorageType::EC) {
      KvCacheEcGroup group;
      group.ecChainTable = Varint32{123};
      group.ecChainTableVer = Varint32{7};
      group.ecDataFragments = 2;
      group.ecParityFragments = 1;
      group.ecEncoding = EncodingType::ISA_L_RS_VAND;
      meta.ec_groups.push_back(group);
    }
    auto serialized = serde::serializeBytes(meta);
    auto physicalKey = makePhysicalKey(table, key.key);
    auto id = getKvChunkId(blobKeyToChunkId(physicalKey), KvMetaChunk);
    auto etag = Uuid::random().asString();
    ASSERT_NO_FATAL_FAILURE(writeInlineChunk(id, serialized.toString(), etag));
    expected_.emplace(physicalKey.str, ExpectedBlob{table, std::move(key), storageType, meta.length, std::move(etag)});
  }

  void removeChunk(const ChunkId &id, const ETag &etag) {
    auto *raw = dynamic_cast<storage::client::StorageClientImpl *>(storageClient_.get());
    ASSERT_NE(raw, nullptr);
    auto op = raw->createRemoveUpdate(firstChainId_, id, storage::UpdateFlags::FromBlobClient, etag);
    auto update = raw->createMultiUpdateIO({&op, 1});
    ASSERT_OK(folly::coro::blockingWait(raw->batchMultiUpdate({&update, 1}, flat::UserInfo{})));
    ASSERT_OK(op.result.lengthInfo);
  }

  void setKnownTables(const std::vector<std::string> &knownTables) {
    std::vector<KvTableConfig> tables;
    for (const auto &name : knownTables) {
      KvTableConfig table;
      table.set_name(name);
      table.set_chains_per_tree(1);
      table.set_cr_chain_table_id(kTableId());
      table.set_cr_chain_table_version(flat::ChainTableVersion(1));
      tables.push_back(std::move(table));
    }
    // Setters do not publish callbacks. Update the TOML tree directly so the
    // binary-name cases do not round-trip through a UTF-8 text formatter.
    toml::array definitions;
    for (const auto &table : tables) definitions.push_back(table.toToml());
    toml::table update;
    update.insert("table_configs", std::move(definitions));
    ASSERT_OK(kvConfig_.update(update, /*isHotUpdate=*/true));
  }

  void expectScan(const std::vector<std::string> &knownTables,
                  uint32_t pageSize,
                  std::optional<flat::TargetId> targetId = std::nullopt) {
    ASSERT_NO_FATAL_FAILURE(setKnownTables(knownTables));
    std::set<std::string> expectedKeys;
    for (const auto &[physicalKey, expected] : expected_) {
      if (std::find(knownTables.begin(), knownTables.end(), expected.table) == knownTables.end()) {
        expectedKeys.insert(physicalKey);
      }
    }

    std::set<std::string> seen;
    std::optional<ListCursor> cursor;
    auto previousEnd = kvMetaChunkRange().second;
    // The bound also catches a cursor that repeatedly visits an empty complement interval.
    const auto maxPages = expected_.size() + knownTables.size() + 10;
    for (size_t page = 0; page < maxPages; ++page) {
      auto result =
          folly::coro::blockingWait(kvClient_->listUnknownTableBlobs(firstChainId_, cursor, pageSize, targetId));
      ASSERT_OK(result);
      ASSERT_LE(result->blobs.size(), pageSize);
      for (const auto &entry : result->blobs) {
        auto physicalKey = makePhysicalKey(entry.tableName, entry.blob.key.key).str;
        ASSERT_TRUE(expectedKeys.contains(physicalKey)) << entry.tableName;
        ASSERT_TRUE(seen.insert(physicalKey).second) << "blob returned more than once";
        const auto &expected = expected_.at(physicalKey);
        EXPECT_EQ(entry.tableName, expected.table);
        EXPECT_EQ(entry.blob.key.root, expected.key.root);
        EXPECT_EQ(entry.blob.key.depth, expected.key.depth);
        EXPECT_EQ(entry.blob.chainId, firstChainId_);
        EXPECT_EQ(entry.blob.meta.storageType, expected.storageType);
        EXPECT_EQ(entry.blob.meta.length, expected.length);
        EXPECT_EQ(entry.blob.meta.checksum, 42u);
        EXPECT_EQ(entry.blob.meta.root, expected.key.root);
        EXPECT_EQ(entry.blob.meta.depth, expected.key.depth);
        EXPECT_EQ(entry.blob.meta.etag, expected.etag);
        EXPECT_EQ(entry.blob.meta.ec_groups.size(), expected.storageType == StorageType::EC ? 1u : 0u);
      }
      if (!result->nextCursor) {
        EXPECT_EQ(seen, expectedKeys);
        return;
      }
      ASSERT_TRUE(storage::compareSyncChunkIds(previousEnd.data(), result->nextCursor->chunkIdEnd.data()) < 0);
      previousEnd = result->nextCursor->chunkIdEnd;
      cursor = std::move(result->nextCursor);
    }
    FAIL() << "scan did not finish within " << maxPages << " pages";
  }

  KvCacheClientConfig kvConfig_;
  std::unique_ptr<KvCacheClient> kvClient_;
  std::map<std::string, ExpectedBlob> expected_;
};

TEST_F(KvCacheTableScanTest, EmptyConfigListsUnknownBlobsAndPreservesMetadata) {
  ASSERT_NO_FATAL_FAILURE(expectScan({}, 1));
  ASSERT_NO_FATAL_FAILURE(expectScan({"missing"}, 1));
  ASSERT_NO_FATAL_FAILURE(setKnownTables({}));
  ASSERT_NO_FATAL_FAILURE(writeBlob("alpha", KvBlobKey("same", "same", 0)));
  ASSERT_NO_FATAL_FAILURE(writeBlob("beta", KvBlobKey("same", "same", 0), StorageType::EC));
  ASSERT_NO_FATAL_FAILURE(writeBlob("beta", KvBlobKey(std::string("key\0:\xff", 6), "root", 3)));
  // Keys have different lengths and binary contents, without being prefixes of one another.
  for (const auto &key : {std::string("a1"), std::string("b22"), std::string("c333"), std::string("d\0", 2)}) {
    ASSERT_NO_FATAL_FAILURE(writeBlob("beta", KvBlobKey(key, key, 0)));
  }

  // Data, GC and EC fragments without a MetaChunk are not blobs returned by this API.
  for (auto type : {KvDataChunk, KvGcChunk, KvECFragmentChunk}) {
    auto id = getKvChunkId(blobKeyToChunkId(makePhysicalKey("orphan", "key")), type);
    ASSERT_NO_FATAL_FAILURE(writeInlineChunk(id, "not blob metadata", Uuid::random().asString()));
  }

  ASSERT_TRUE(kvConfig_.table_configs().empty());
  ASSERT_ERROR(kvClient_->getTableConfig("alpha"), StorageClientCode::kInvalidArg);
  for (auto pageSize : {1u, 2u, 100u}) {
    SCOPED_TRACE(pageSize);
    ASSERT_NO_FATAL_FAILURE(expectScan({}, pageSize));
  }
  auto targetId = replicaChains_.at(firstChainId_).servingTargets.front().targetId;
  ASSERT_NO_FATAL_FAILURE(expectScan({}, 1, targetId));
  ASSERT_NO_FATAL_FAILURE(expectScan({"alpha", "beta"}, 1));
}

TEST_F(KvCacheTableScanTest, PrefixAndBinaryKeysAreCompleteAcrossPagesAndKnownTableGaps) {
  const std::string table = "testmig";
  const std::string root = "testroot-r0-t20-tree001776";
  const auto prefixKey = root + "-d1";
  const auto extendedKey = root + "-d13";
  ASSERT_NO_FATAL_FAILURE(writeBlob(table, KvBlobKey(prefixKey, root, 1)));
  ASSERT_NO_FATAL_FAILURE(writeBlob(table, KvBlobKey(extendedKey, root, 13)));
  for (auto pageSize : {1u, 2u, 100u}) {
    SCOPED_TRACE(pageSize);
    ASSERT_NO_FATAL_FAILURE(expectScan({}, pageSize));
  }

  // Include the root itself, carry boundaries and NUL extensions longer than
  // the legacy storage seek's 16-byte padding, all on the same storage chain.
  for (const auto &key : prefixScanKeys(root)) {
    if (key == prefixKey || key == extendedKey) continue;
    ASSERT_NO_FATAL_FAILURE(writeBlob(table, KvBlobKey(key, root, key == root ? 0 : 2)));
  }
  // Carrying an all-FF logical key increments the ':' table separator.
  for (const auto &key : {std::string(1, '\xff'), std::string(2, '\xff'), std::string(2, '\xff') + '\0'}) {
    ASSERT_NO_FATAL_FAILURE(writeBlob(table, KvBlobKey(key, root, 2)));
  }
  for (const auto &other : {"a", "testmig0", "testmig;", "z"}) {
    ASSERT_NO_FATAL_FAILURE(writeBlob(other, KvBlobKey(root, root, 0)));
    ASSERT_NO_FATAL_FAILURE(writeBlob(other, KvBlobKey(prefixKey, root, 1)));
  }
  for (const auto &known :
       std::vector<std::vector<std::string>>{{}, {"testmig0"}, {"testmig;"}, {"testmig"}, {"a", "z"}}) {
    for (auto pageSize : {1u, 2u, 100u}) {
      SCOPED_TRACE(pageSize);
      SCOPED_TRACE(::testing::PrintToString(known));
      ASSERT_NO_FATAL_FAILURE(expectScan(known, pageSize));
    }
  }
}

TEST_F(KvCacheTableScanTest, DeletedLookaheadKeepsItsBinaryPrefixDescendantsReachable) {
  const std::string table = "testmig";
  const std::string lookahead("carry\xff\xff", 7);
  const std::vector<std::string> keys{"z", lookahead, lookahead + '\0', lookahead + std::string(32, '\0'), "a"};
  for (const auto &key : keys) ASSERT_NO_FATAL_FAILURE(writeBlob(table, KvBlobKey(key, key, 0)));

  auto first = folly::coro::blockingWait(kvClient_->listUnknownTableBlobs(firstChainId_, std::nullopt, 1));
  ASSERT_OK(first);
  ASSERT_EQ(first->blobs.size(), 1u);
  EXPECT_EQ(first->blobs.front().blob.key.key, "z");
  ASSERT_TRUE(first->nextCursor);
  ASSERT_TRUE(first->nextCursor->inclusive);
  const auto physicalKey = makePhysicalKey(table, lookahead);
  const auto lookaheadId = getKvChunkId(blobKeyToChunkId(physicalKey), KvMetaChunk);
  ASSERT_EQ(first->nextCursor->chunkIdEnd, lookaheadId);
  ASSERT_NO_FATAL_FAILURE(removeChunk(lookaheadId, expected_.at(physicalKey.str).etag));

  std::set<std::string> expected(keys.begin(), keys.end());
  expected.erase(lookahead);
  std::set<std::string> seen{"z"};
  auto cursor = first->nextCursor;
  for (size_t page = 0; page < keys.size() + 2 && cursor; ++page) {
    SCOPED_TRACE(page);
    auto result = folly::coro::blockingWait(kvClient_->listUnknownTableBlobs(firstChainId_, cursor, 1));
    ASSERT_OK(result);
    ASSERT_LE(result->blobs.size(), 1u);
    for (const auto &entry : result->blobs) {
      EXPECT_EQ(entry.tableName, table);
      ASSERT_TRUE(seen.insert(entry.blob.key.key).second) << "blob returned more than once";
    }
    if (result->nextCursor) {
      ASSERT_TRUE(storage::compareSyncChunkIds(cursor->chunkIdEnd.data(), result->nextCursor->chunkIdEnd.data()) < 0);
    }
    cursor = result->nextCursor;
  }
  EXPECT_FALSE(cursor);
  EXPECT_EQ(seen, expected);
}

TEST_F(KvCacheTableScanTest, KnownTablesUseExactPhysicalRangesAcrossPages) {
  for (const auto &table : {"a", "foo", "foo0", "foo00", "foo;", "foo_test", "z"}) {
    ASSERT_NO_FATAL_FAILURE(writeBlob(table, KvBlobKey("one", "one", 0)));
    ASSERT_NO_FATAL_FAILURE(writeBlob(table, KvBlobKey("two", "root", 2)));
  }
  // A table's complete namespace must exclude none of the other names that share its prefix.
  for (const auto &known :
       std::vector<std::vector<std::string>>{{"foo"}, {"foo", "foo0"}, {"foo0", "foo"}, {"absent", "z"}}) {
    for (auto pageSize : {1u, 3u, 100u}) {
      SCOPED_TRACE(pageSize);
      ASSERT_NO_FATAL_FAILURE(expectScan(known, pageSize));
    }
  }

  // Resuming inside an excluded table or at either boundary preserves the lower unknown tables.
  ASSERT_NO_FATAL_FAILURE(setKnownTables({"foo"}));
  for (const auto &physicalEnd : {"foo:one", "foo;", "foo:"}) {
    auto end = ChunkId(std::string(1, KvMetaChunk) + physicalEnd);
    auto result = folly::coro::blockingWait(kvClient_->listUnknownTableBlobs(firstChainId_, ListCursor{end}, 100));
    ASSERT_OK(result);
    ASSERT_EQ(result->blobs.size(), 6u);  // a, foo0 and foo00, with two blobs each.
    EXPECT_FALSE(result->nextCursor);
    for (const auto &entry : result->blobs) {
      EXPECT_NE(entry.tableName, "foo");
    }
  }

  // A skipped table must not be read and deserialized, even if its metadata is damaged.
  auto corruptKnown = getKvChunkId(blobKeyToChunkId(makePhysicalKey("known_bad", "key")), KvMetaChunk);
  ASSERT_NO_FATAL_FAILURE(writeInlineChunk(corruptKnown, "x", Uuid::random().asString()));
  ASSERT_NO_FATAL_FAILURE(expectScan({"foo", "foo0", "known_bad"}, 1));

  const std::string nulTable("f\0", 2);
  const std::string highTable("f\xff", 2);
  for (const auto &table : {nulTable, nulTable + "0", highTable, highTable + "0"}) {
    ASSERT_NO_FATAL_FAILURE(writeBlob(table, KvBlobKey("key", "key", 0)));
  }
  for (auto pageSize : {1u, 100u}) {
    ASSERT_NO_FATAL_FAILURE(expectScan({highTable, "foo", nulTable, "known_bad"}, pageSize));
  }
}

TEST_F(KvCacheTableScanTest, EmptyComplementPageStillContinuesToUnknownTable) {
  ASSERT_NO_FATAL_FAILURE(writeBlob("aaa", KvBlobKey("key", "key", 0)));
  const std::vector<std::string> known{"zzz"};
  ASSERT_NO_FATAL_FAILURE(setKnownTables(known));
  auto result = folly::coro::blockingWait(kvClient_->listUnknownTableBlobs(firstChainId_, std::nullopt, 1));
  ASSERT_OK(result);
  EXPECT_TRUE(result->blobs.empty());
  ASSERT_TRUE(result->nextCursor);
  ASSERT_NO_FATAL_FAILURE(expectScan(known, 1));
}

TEST_F(KvCacheTableScanTest, InvalidInputAndStorageErrorsAreReturned) {
  auto zeroLimit = folly::coro::blockingWait(kvClient_->listUnknownTableBlobs(firstChainId_, std::nullopt, 0));
  ASSERT_ERROR(zeroLimit, StorageClientCode::kInvalidArg);
  auto oversizedLimit = folly::coro::blockingWait(
      kvClient_->listUnknownTableBlobs(firstChainId_, std::nullopt, std::numeric_limits<uint32_t>::max()));
  ASSERT_ERROR(oversizedLimit, StorageClientCode::kInvalidArg);

  for (const auto &end : {std::string{}, std::string(1, '\x10'), std::string(1, '\x11'), std::string(1, '\x13')}) {
    auto result = folly::coro::blockingWait(kvClient_->listUnknownTableBlobs(firstChainId_, ListCursor{ChunkId(end)}));
    ASSERT_ERROR(result, StorageClientCode::kInvalidArg);
  }
  for (const auto &physical :
       std::vector<std::string>{"", "missing-separator", ":key", "table:", std::string(17, 'x') + ":key"}) {
    auto id = ChunkId(std::string(1, KvMetaChunk) + physical);
    auto result = folly::coro::blockingWait(kvClient_->listUnknownTableBlobs(firstChainId_, ListCursor{id, true}));
    ASSERT_ERROR(result, StorageClientCode::kInvalidArg);
  }
  auto wrongType = getKvChunkId(blobKeyToChunkId(makePhysicalKey("unknown", "key")), KvGcChunk);
  auto invalidType =
      folly::coro::blockingWait(kvClient_->listUnknownTableBlobs(firstChainId_, ListCursor{wrongType, true}));
  ASSERT_ERROR(invalidType, StorageClientCode::kInvalidArg);
  auto carryId = getKvChunkId(blobKeyToChunkId(makePhysicalKey("unknown", std::string("key\xff", 4))), KvMetaChunk);
  auto overflow = folly::coro::blockingWait(kvClient_->listUnknownTableBlobs(firstChainId_,
                                                                             ListCursor{carryId, true},
                                                                             std::numeric_limits<uint32_t>::max() - 1));
  ASSERT_ERROR(overflow, StorageClientCode::kInvalidArg);
  auto missingChain = folly::coro::blockingWait(kvClient_->listUnknownTableBlobs(flat::ChainId(999999)));
  EXPECT_TRUE(missingChain.hasError());
}

TEST_F(KvCacheTableScanTest, MalformedKeysAndMetadataFailWithoutClaimingCompletion) {
  auto validMeta = KvCacheBlobMeta::createCR(137, 42, "key", 0, "", {});
  auto serialized = serde::serializeBytes(validMeta);
  auto validBytes = serialized.toString();
  const std::vector<std::string> malformedPhysicalKeys{"missing-separator",
                                                       ":key",
                                                       std::string(17, 'x') + ":key",
                                                       "tbl:"};
  for (const auto &physicalKey : malformedPhysicalKeys) {
    auto id = ChunkId(std::string(1, KvMetaChunk) + physicalKey);
    ASSERT_NO_FATAL_FAILURE(writeInlineChunk(id, validBytes, Uuid::random().asString()));
    // All test IDs end below 0xff; advancing the final byte puts this record first below the exclusive bound.
    auto result = folly::coro::blockingWait(
        kvClient_->listUnknownTableBlobs(firstChainId_, ListCursor{id.incrementedAsBigEndian()}, 1));
    ASSERT_ERROR(result, StorageClientCode::kDataCorruption);
  }

  auto badMetaId = getKvChunkId(blobKeyToChunkId(makePhysicalKey("tbl", "broken")), KvMetaChunk);
  ASSERT_NO_FATAL_FAILURE(writeInlineChunk(badMetaId, "x", Uuid::random().asString()));
  auto result = folly::coro::blockingWait(
      kvClient_->listUnknownTableBlobs(firstChainId_, ListCursor{badMetaId.incrementedAsBigEndian()}, 1));
  ASSERT_ERROR(result, StorageClientCode::kDataCorruption);
}

class KvCacheMaintenanceTest : public KvCacheTableScanTest {
 protected:
  void SetUp() override {
    setupConfig_.set_num_chains(4);
    KvCacheTableScanTest::SetUp();
  }

  static ChunkId chunkId(const std::string &table, const std::string &key, KvChunkType type) {
    return getKvChunkId(blobKeyToChunkId(makePhysicalKey(table, key)), type);
  }

  KvCacheEcGroup ecGroup() const {
    KvCacheEcGroup group;
    group.ecChainTable = Varint32{kTableId().toUnderType()};
    group.ecChainTableVer = Varint32{1};
    group.ecDataFragments = 2;
    group.ecParityFragments = 2;
    group.ecEncoding = EncodingType::ISA_L_RS_VAND;
    return group;
  }

  KvBlobInfo blob(const std::string &key, std::optional<KvCacheEcGroup> group = std::nullopt) const {
    auto meta = KvCacheBlobMeta::createCR(137, 42, key, 0, "", {});
    meta.etag = Uuid::random().asString();
    if (group) {
      meta.storageType = StorageType::EC;
      meta.ec_groups.push_back(*group);
    }
    return {KvBlobKey(key, key, 0), std::move(meta), firstChainId_};
  }

  void writeMeta(const std::string &table, const KvBlobInfo &info) {
    ASSERT_NO_FATAL_FAILURE(writeInlineChunk(chunkId(table, info.key.key, KvMetaChunk),
                                             serde::serializeBytes(info.meta).toString(),
                                             info.meta.etag,
                                             info.chainId));
  }

  void writeGc(const std::string &table, const std::string &key, const KvCacheGcInfo &gc) {
    ASSERT_NO_FATAL_FAILURE(
        writeInlineChunk(chunkId(table, key, KvGcChunk), serde::serializeBytes(gc).toString(), gc.gcEtag));
  }

  void writeFragments(const std::string &table, const std::string &key, const ETag &etag) {
    for (auto chain : chainIds_) {
      ASSERT_NO_FATAL_FAILURE(writeInlineChunk(chunkId(table, key, KvECFragmentChunk), "fragment", etag, chain));
    }
  }

  void expectChunk(const std::string &table,
                   const std::string &key,
                   KvChunkType type,
                   bool exists,
                   std::optional<flat::ChainId> chainId = std::nullopt) {
    storage::QueryChunkReq request;
    request.chainId = chainId.value_or(firstChainId_);
    request.chunkId = chunkId(table, key, type);
    auto result = folly::coro::blockingWait(storageClient_->queryChunk(request));
    ASSERT_OK(result);
    ASSERT_EQ(result->size(), 1u);
    ASSERT_OK(result->front());
    EXPECT_EQ(result->front()->meta.hasValue(), exists) << fmt::to_string(request.chunkId);
  }
};

TEST_F(KvCacheMaintenanceTest, UnknownTableConditionalRemovalPreservesValidationAndCasGuards) {
  const std::string table = "unknown";
  auto info = blob("key");
  ASSERT_NO_FATAL_FAILURE(writeMeta(table, info));
  ASSERT_NO_FATAL_FAILURE(writeInlineChunk(chunkId(table, "key", KvDataChunk), "data", info.meta.etag));

  // Force removal still needs configured key-to-chain placement.
  auto key = info.key;
  auto force = folly::coro::blockingWait(kvClient_->remove(table, std::span<KvBlobKey>{&key, 1}));
  ASSERT_ERROR(force.at(0), StorageClientCode::kInvalidArg);
  ASSERT_NO_FATAL_FAILURE(expectChunk(table, "key", KvMetaChunk, true));
  ASSERT_NO_FATAL_FAILURE(expectChunk(table, "key", KvDataChunk, true));

  // The unknown-table fallback must not mask initialization or table-name errors.
  KvCacheClient notStarted(kvConfig_, clientConfig_, *mgmtdForClient_);
  auto uninitialized = folly::coro::blockingWait(notStarted.remove(table, {&info, 1}));
  ASSERT_ERROR(uninitialized.at(0), StorageClientCode::kNotInitialized);
  for (const auto &invalidTable : std::vector<std::string>{"", "bad:name", std::string(17, 'a')}) {
    auto invalidName = folly::coro::blockingWait(kvClient_->remove(invalidTable, {&info, 1}));
    ASSERT_ERROR(invalidName.at(0), StorageClientCode::kInvalidArg);
  }
  std::vector<KvBlobInfo> invalid(6, info);
  invalid[0].chainId.reset();
  invalid[1].chainId = flat::ChainId(0);
  invalid[2].meta.etag = ETag{};
  invalid[3].meta.storageType = static_cast<StorageType>(99);
  invalid[4].meta.ec_groups.push_back(ecGroup());  // CR metadata cannot contain EC groups.
  invalid[5].key.key.clear();
  auto invalidResults = folly::coro::blockingWait(kvClient_->remove(table, invalid));
  ASSERT_EQ(invalidResults.size(), invalid.size());
  for (const auto &result : invalidResults) ASSERT_ERROR(result, StorageClientCode::kInvalidArg);

  auto stale = info;
  stale.meta.etag = Uuid::random().asString();
  auto staleResult = folly::coro::blockingWait(kvClient_->remove(table, {&stale, 1}));
  ASSERT_ERROR(staleResult.at(0), StorageClientCode::kStaleVersion);
  // A nonzero guard older than the creation timestamp must preserve both chunks.
  stale = info;
  stale.meta.accessTimestamp = storage::AccessTimestamp{1};
  auto accessed = folly::coro::blockingWait(kvClient_->remove(table, {&stale, 1}));
  ASSERT_FALSE(accessed.at(0));
  ASSERT_NO_FATAL_FAILURE(expectChunk(table, "key", KvMetaChunk, true));
  ASSERT_NO_FATAL_FAILURE(expectChunk(table, "key", KvDataChunk, true));

  auto listed = folly::coro::blockingWait(kvClient_->listUnknownTableBlobs(firstChainId_));
  ASSERT_OK(listed);
  ASSERT_EQ(listed->blobs.size(), 1u);
  auto &target = listed->blobs.front();
  auto removed = folly::coro::blockingWait(kvClient_->remove(target.tableName, {&target.blob, 1}));
  ASSERT_OK(removed.at(0));
  ASSERT_NO_FATAL_FAILURE(expectChunk(table, "key", KvMetaChunk, false));
  ASSERT_NO_FATAL_FAILURE(expectChunk(table, "key", KvDataChunk, false));
}

TEST_F(KvCacheMaintenanceTest, UnknownTableConditionalEcRemovalCleansGroupsAndProtectsActiveWriter) {
  const std::string table = "unknown";
  auto info = blob("removed", ecGroup());
  ASSERT_NO_FATAL_FAILURE(writeMeta(table, info));
  ASSERT_NO_FATAL_FAILURE(writeFragments(table, info.key.key, info.meta.etag));
  auto removed = folly::coro::blockingWait(kvClient_->remove(table, {&info, 1}));
  ASSERT_OK(removed.at(0));
  ASSERT_NO_FATAL_FAILURE(expectChunk(table, "removed", KvMetaChunk, false));
  ASSERT_NO_FATAL_FAILURE(expectChunk(table, "removed", KvGcChunk, false));
  for (auto chain : chainIds_) ASSERT_NO_FATAL_FAILURE(expectChunk(table, "removed", KvECFragmentChunk, false, chain));

  auto live = blob("writer", ecGroup());
  ASSERT_NO_FATAL_FAILURE(writeMeta(table, live));
  ASSERT_NO_FATAL_FAILURE(writeFragments(table, live.key.key, live.meta.etag));
  auto inProgress = KvCacheGcInfo::forMigrationInProgress(Uuid::random().asString(), ecGroup(), true);
  ASSERT_NO_FATAL_FAILURE(writeGc(table, live.key.key, inProgress));
  auto conflict = folly::coro::blockingWait(kvClient_->remove(table, {&live, 1}));
  ASSERT_FALSE(conflict.at(0));
  ASSERT_NO_FATAL_FAILURE(expectChunk(table, "writer", KvMetaChunk, true));
  ASSERT_NO_FATAL_FAILURE(expectChunk(table, "writer", KvGcChunk, true));
  for (auto chain : chainIds_) ASSERT_NO_FATAL_FAILURE(expectChunk(table, "writer", KvECFragmentChunk, true, chain));
}

TEST_F(KvCacheMaintenanceTest, UnknownGcRecoversFailedCleanupAfterLastMetaDisappears) {
  const std::string table = "orphan";
  auto missingGroup = ecGroup();
  missingGroup.ecChainTable = Varint32{2};
  auto info = blob("key", missingGroup);
  ASSERT_NO_FATAL_FAILURE(writeMeta(table, info));
  ASSERT_NO_FATAL_FAILURE(writeFragments(table, info.key.key, info.meta.etag));
  auto removed = folly::coro::blockingWait(kvClient_->remove(table, {&info, 1}));
  ASSERT_OK(removed.at(0));  // Logical removal succeeds; missing EC routing leaves a recoverable GC marker.
  ASSERT_NO_FATAL_FAILURE(expectChunk(table, "key", KvMetaChunk, false));
  ASSERT_NO_FATAL_FAILURE(expectChunk(table, "key", KvGcChunk, true));
  auto listed = folly::coro::blockingWait(kvClient_->listUnknownTableBlobs(firstChainId_));
  ASSERT_OK(listed);
  ASSERT_TRUE(listed->blobs.empty());

  auto failed = folly::coro::blockingWait(kvClient_->scanAndGCUnknownTables(firstChainId_));
  ASSERT_OK(failed);
  EXPECT_EQ(failed->failed, 1u);
  EXPECT_EQ(failed->processed, 0u);
  ASSERT_NO_FATAL_FAILURE(expectChunk(table, "key", KvGcChunk, true));
  ASSERT_TRUE(updateRoutingInfo([](flat::RoutingInfo &routing) {
    routing.chainTables[flat::ChainTableId(2)][flat::ChainTableVersion(1)] =
        routing.chainTables.at(kTableId()).at(flat::ChainTableVersion(1));
    routing.chainTables[flat::ChainTableId(2)][flat::ChainTableVersion(1)].chainTableId = flat::ChainTableId(2);
  }));
  auto recovered = folly::coro::blockingWait(kvClient_->scanAndGCUnknownTables(firstChainId_));
  ASSERT_OK(recovered);
  EXPECT_EQ(recovered->processed, 1u);
  EXPECT_EQ(recovered->failed, 0u);
  EXPECT_FALSE(recovered->nextCursor);
  ASSERT_NO_FATAL_FAILURE(expectChunk(table, "key", KvGcChunk, false));
  for (auto chain : chainIds_) ASSERT_NO_FATAL_FAILURE(expectChunk(table, "key", KvECFragmentChunk, false, chain));
}

TEST_F(KvCacheMaintenanceTest, UnknownGcUsesAcceptedGraceUntilPublished) {
  const std::string table = "active";
  auto gc = KvCacheGcInfo::forMigrationInProgress(Uuid::random().asString(), ecGroup(), true);
  gc.timestamp = UtcClock::now() - 1_s;
  ASSERT_NO_FATAL_FAILURE(writeGc(table, "key", gc));
  ASSERT_NO_FATAL_FAILURE(writeFragments(table, "key", gc.pendingGroups.front().etag));
  auto before = kvClient_->getEffectiveConfig();
  ASSERT_GT(before->gc_mark_started_after, 1_s);
  // Raw settings may change before a candidate is accepted; maintenance must not use them.
  ASSERT_TRUE(kvConfig_.set_gc_mark_started_after(0_s));
  auto retained = folly::coro::blockingWait(kvClient_->scanAndGCUnknownTables(firstChainId_));
  ASSERT_OK(retained);
  EXPECT_EQ(retained->processed, 0u);
  EXPECT_EQ(retained->skipped, 1u);
  ASSERT_NO_FATAL_FAILURE(expectChunk(table, "key", KvGcChunk, true));

  ASSERT_OK(kvConfig_.atomicallyUpdate(std::string_view(R"(gc_mark_started_after = "0s")")));
  auto cleaned = folly::coro::blockingWait(kvClient_->scanAndGCUnknownTables(firstChainId_));
  ASSERT_OK(cleaned);
  EXPECT_EQ(cleaned->processed, 1u);
  EXPECT_EQ(cleaned->failed, 0u);
  ASSERT_NO_FATAL_FAILURE(expectChunk(table, "key", KvGcChunk, false));
  for (auto chain : chainIds_) ASSERT_NO_FATAL_FAILURE(expectChunk(table, "key", KvECFragmentChunk, false, chain));
}

TEST_F(KvCacheMaintenanceTest, UnknownGcPaginationSkipsConfiguredTablesAndHonorsWriterGrace) {
  ASSERT_NO_FATAL_FAILURE(setKnownTables({"foo", "zzz"}));
  for (const auto &table : {"a", "foo", "foo0", "foo;", "zzz"}) {
    auto gc = KvCacheGcInfo::createForRemovingGroups({ecGroup().withEtag(Uuid::random().asString())});
    ASSERT_NO_FATAL_FAILURE(writeGc(table, "key", gc));
    ASSERT_NO_FATAL_FAILURE(writeFragments(table, "key", gc.removingGroups.front().etag));
  }
  auto active = KvCacheGcInfo::forMigrationInProgress(Uuid::random().asString(), ecGroup(), true);
  ASSERT_NO_FATAL_FAILURE(writeGc("active", "key", active));
  ASSERT_NO_FATAL_FAILURE(writeFragments("active", "key", active.pendingGroups.front().etag));
  auto abandoned = KvCacheGcInfo::forMigrationInProgress(Uuid::random().asString(), ecGroup(), true);
  abandoned.timestamp = UtcTime{};
  ASSERT_NO_FATAL_FAILURE(writeGc("abandoned", "key", abandoned));
  ASSERT_NO_FATAL_FAILURE(writeFragments("abandoned", "key", abandoned.pendingGroups.front().etag));

  std::optional<GcScanCursor> cursor;
  ChunkId previousEnd(std::string(1, KvGcChunk + 1));
  uint32_t processed = 0, skipped = 0;
  bool completed = false, emptyGap = false;
  for (size_t page = 0; page < 20; ++page) {
    auto result = folly::coro::blockingWait(kvClient_->scanAndGCUnknownTables(firstChainId_, cursor, 1, 1));
    ASSERT_OK(result);
    ASSERT_EQ(result->failed, 0u);
    ASSERT_LE(result->processed + result->skipped, 1u);
    processed += result->processed;
    skipped += result->skipped;
    if (!result->nextCursor) {
      completed = true;
      break;
    }
    emptyGap |= result->processed + result->skipped == 0;
    ASSERT_TRUE(storage::compareSyncChunkIds(previousEnd.data(), result->nextCursor->chunkIdEnd.data()) < 0);
    previousEnd = result->nextCursor->chunkIdEnd;
    cursor = result->nextCursor;
  }
  EXPECT_TRUE(completed);
  EXPECT_TRUE(emptyGap);
  EXPECT_EQ(processed, 4u);
  EXPECT_EQ(skipped, 1u);
  for (const auto &table : {"foo", "zzz", "active"}) {
    ASSERT_NO_FATAL_FAILURE(expectChunk(table, "key", KvGcChunk, true));
    for (auto chain : chainIds_) ASSERT_NO_FATAL_FAILURE(expectChunk(table, "key", KvECFragmentChunk, true, chain));
  }
  for (const auto &table : {"a", "foo0", "foo;", "abandoned"}) {
    ASSERT_NO_FATAL_FAILURE(expectChunk(table, "key", KvGcChunk, false));
    for (auto chain : chainIds_) ASSERT_NO_FATAL_FAILURE(expectChunk(table, "key", KvECFragmentChunk, false, chain));
  }
}

TEST_F(KvCacheMaintenanceTest, UnknownGcPrefixAndBinaryPaginationSurvivesDeletedLookahead) {
  const std::string table = "testmig";
  const std::string root = "testroot-r0-t20-tree001776";
  const auto keys = prefixScanKeys(root);
  ASSERT_NO_FATAL_FAILURE(setKnownTables({"known"}));
  auto knownGc = KvCacheGcInfo::createForRemovingGroups({ecGroup().withEtag(Uuid::random().asString())});
  ASSERT_NO_FATAL_FAILURE(writeGc("known", root, knownGc));
  ASSERT_NO_FATAL_FAILURE(writeFragments("known", root, knownGc.removingGroups.front().etag));

  for (auto pageSize : {1u, 2u, 100u}) {
    SCOPED_TRACE(pageSize);
    for (const auto &key : keys) {
      auto gc = KvCacheGcInfo::createForRemovingGroups({ecGroup().withEtag(Uuid::random().asString())});
      ASSERT_NO_FATAL_FAILURE(writeGc(table, key, gc));
      ASSERT_NO_FATAL_FAILURE(writeFragments(table, key, gc.removingGroups.front().etag));
    }

    std::optional<GcScanCursor> cursor;
    ChunkId previousEnd(std::string(1, KvGcChunk + 1));
    uint32_t processed = 0;
    bool completed = false;
    for (size_t page = 0; page < keys.size() + 5; ++page) {
      SCOPED_TRACE(page);
      auto result = folly::coro::blockingWait(kvClient_->scanAndGCUnknownTables(firstChainId_, cursor, pageSize, 1));
      ASSERT_OK(result);
      ASSERT_EQ(result->failed, 0u);
      ASSERT_EQ(result->skipped, 0u);
      ASSERT_LE(result->processed, pageSize);
      processed += result->processed;

      // Another scanner deletes the next unread prefix before this scan resumes.
      // Resuming its saved cursor must still reach the prefix's descendants.
      if (pageSize == 1 && page == 0) {
        ASSERT_EQ(result->processed, 1u);
        ASSERT_TRUE(result->nextCursor);
        ASSERT_TRUE(result->nextCursor->inclusive);
        ASSERT_EQ(result->nextCursor->chunkIdEnd, chunkId(table, root + "-d1", KvGcChunk));
        auto concurrent =
            folly::coro::blockingWait(kvClient_->scanAndGCUnknownTables(firstChainId_, result->nextCursor, 1, 1));
        ASSERT_OK(concurrent);
        ASSERT_EQ(concurrent->processed, 1u);
        ASSERT_EQ(concurrent->skipped + concurrent->failed, 0u);
        processed += concurrent->processed;
        ASSERT_NO_FATAL_FAILURE(expectChunk(table, root + "-d1", KvGcChunk, false));
        ASSERT_NO_FATAL_FAILURE(expectChunk(table, root + "-d13", KvGcChunk, true));
      }

      if (!result->nextCursor) {
        completed = true;
        break;
      }
      ASSERT_TRUE(storage::compareSyncChunkIds(previousEnd.data(), result->nextCursor->chunkIdEnd.data()) < 0);
      previousEnd = result->nextCursor->chunkIdEnd;
      cursor = result->nextCursor;
    }
    EXPECT_TRUE(completed);
    EXPECT_EQ(processed, keys.size());
    for (const auto &key : keys) {
      ASSERT_NO_FATAL_FAILURE(expectChunk(table, key, KvGcChunk, false));
      for (auto chain : chainIds_) ASSERT_NO_FATAL_FAILURE(expectChunk(table, key, KvECFragmentChunk, false, chain));
    }
    ASSERT_NO_FATAL_FAILURE(expectChunk("known", root, KvGcChunk, true));
    for (auto chain : chainIds_) ASSERT_NO_FATAL_FAILURE(expectChunk("known", root, KvECFragmentChunk, true, chain));
  }
}

TEST_F(KvCacheMaintenanceTest, UnknownGcRejectsBadInputsAndCorruptedRecords) {
  for (auto limit : {0u, std::numeric_limits<uint32_t>::max()}) {
    auto result = folly::coro::blockingWait(kvClient_->scanAndGCUnknownTables(firstChainId_, std::nullopt, limit));
    ASSERT_ERROR(result, StorageClientCode::kInvalidArg);
  }
  for (const auto &end :
       {std::string{}, std::string(1, KvMetaChunk), std::string(1, KvGcChunk), std::string(1, '\x14')}) {
    auto result =
        folly::coro::blockingWait(kvClient_->scanAndGCUnknownTables(firstChainId_, GcScanCursor{ChunkId(end)}));
    ASSERT_ERROR(result, StorageClientCode::kInvalidArg);
  }
  auto absent = folly::coro::blockingWait(kvClient_->scanAndGCUnknownTables(flat::ChainId(999999)));
  EXPECT_TRUE(absent.hasError());

  auto empty = folly::coro::blockingWait(kvClient_->scanAndGCUnknownTables(firstChainId_));
  ASSERT_OK(empty);
  EXPECT_EQ(empty->processed + empty->skipped + empty->failed, 0u);
  EXPECT_FALSE(empty->nextCursor);
  for (const auto &physical : {"bad", ":key", "bad:"}) {
    auto id = ChunkId(std::string(1, KvGcChunk) + physical);
    ASSERT_NO_FATAL_FAILURE(writeInlineChunk(id, "x", Uuid::random().asString()));
    auto result = folly::coro::blockingWait(
        kvClient_->scanAndGCUnknownTables(firstChainId_, GcScanCursor{id.incrementedAsBigEndian()}, 1));
    ASSERT_ERROR(result, StorageClientCode::kDataCorruption);
  }
  auto id = chunkId("unknown", "broken", KvGcChunk);
  ASSERT_NO_FATAL_FAILURE(writeInlineChunk(id, "x", Uuid::random().asString()));
  auto broken = folly::coro::blockingWait(
      kvClient_->scanAndGCUnknownTables(firstChainId_, GcScanCursor{id.incrementedAsBigEndian()}, 1));
  ASSERT_ERROR(broken, StorageClientCode::kDataCorruption);
  // A group with no ownership etag must not become an unconditional fragment deletion.
  auto unsafe = KvCacheGcInfo::createForRemovingGroups({ecGroup()});
  ASSERT_NO_FATAL_FAILURE(writeGc("unknown", "unsafe", unsafe));
  auto unsafeId = chunkId("unknown", "unsafe", KvGcChunk);
  auto invalid = folly::coro::blockingWait(
      kvClient_->scanAndGCUnknownTables(firstChainId_, GcScanCursor{unsafeId.incrementedAsBigEndian()}, 1));
  ASSERT_ERROR(invalid, StorageClientCode::kDataCorruption);
}

}  // namespace
}  // namespace hf3fs::kvcache
