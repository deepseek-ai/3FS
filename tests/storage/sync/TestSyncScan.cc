#include <algorithm>
#include <folly/ScopeGuard.h>
#include <folly/executors/ManualExecutor.h>
#include <folly/experimental/coro/BlockingWait.h>

#include "common/serde/Serde.h"
#include "fbs/storage/Service.h"
#include "tests/GtestHelpers.h"
#include "tests/common/net/ib/SetupIB.h"
#include "tests/lib/Helper.h"
#include "tests/lib/UnitTestFabric.h"

namespace hf3fs::storage::test {
namespace {

using namespace hf3fs::test;

struct LegacyGetAllChunkMetadataReq {
  SERDE_STRUCT_FIELD(targetId, TargetId{});
  SERDE_STRUCT_FIELD(vChainId, VersionedChainId{});
  SERDE_STRUCT_FIELD(ignoreTargetState, false);
};

struct LegacyGetAllChunkMetadataRsp {
  SERDE_STRUCT_FIELD(chunkMetaVec, ChunkMetaVector{});
};

TEST(TestChunkMetadataProtocol, PaginationPreservesLegacyWireFields) {
  LegacyGetAllChunkMetadataReq legacy{.targetId = TargetId{3},
                                      .vChainId = {ChainId{1}, ChainVer{2}},
                                      .ignoreTargetState = true};
  GetAllChunkMetadataReq full;
  ASSERT_OK(serde::deserialize(full, serde::serialize(legacy)));
  EXPECT_EQ(full.targetId, legacy.targetId);
  EXPECT_EQ(full.vChainId, legacy.vChainId);
  EXPECT_TRUE(full.ignoreTargetState);
  EXPECT_EQ(full.pageSize, 0u);
  EXPECT_EQ(full.begin, ChunkId{});

  const ChunkId cursor(std::string("\x80\0", 2));
  GetAllChunkMetadataReq paged{.targetId = legacy.targetId,
                               .vChainId = legacy.vChainId,
                               .pageSize = 1,
                               .begin = cursor};
  LegacyGetAllChunkMetadataReq oldServer;
  ASSERT_OK(serde::deserialize(oldServer, serde::serialize(paged)));
  EXPECT_EQ(oldServer.targetId, legacy.targetId);
  EXPECT_EQ(oldServer.vChainId, legacy.vChainId);
  GetAllChunkMetadataReq newServer;
  ASSERT_OK(serde::deserialize(newServer, serde::serialize(paged)));
  EXPECT_EQ(newServer.pageSize, 1u);
  EXPECT_EQ(newServer.begin, cursor);

  LegacyGetAllChunkMetadataRsp oldResponse;
  oldResponse.chunkMetaVec.emplace_back().chunkId = cursor;
  GetAllChunkMetadataRsp response;
  ASSERT_OK(serde::deserialize(response, serde::serialize(oldResponse)));
  EXPECT_FALSE(response.paginated);
  EXPECT_FALSE(response.nextBegin);
  response.paginated = true;
  response.nextBegin = cursor;
  LegacyGetAllChunkMetadataRsp oldClient;
  ASSERT_OK(serde::deserialize(oldClient, serde::serialize(response)));
  ASSERT_EQ(oldClient.chunkMetaVec.size(), 1u);
  EXPECT_EQ(oldClient.chunkMetaVec.front().chunkId, cursor);
}

SyncChunkMeta syncMeta(std::string_view id) {
  SyncChunkMeta meta;
  meta.chunkId = ChunkId(id);
  return meta;
}

TEST(TestSyncScanProtocol, BinaryOrderAndSentinels) {
  const std::vector<std::string> ids{{},
                                     std::string("\x80", 1),
                                     std::string("\x80\0", 2),
                                     std::string("\x80\xff", 2),
                                     std::string("\x81", 1),
                                     std::string("\xff", 1),
                                     std::string("\xff\0", 2),
                                     std::string("\xff\xff", 2),
                                     std::string("\x7f", 1),
                                     std::string("\x7f\xff", 2),
                                     std::string("\x7f\0", 2),
                                     "a",
                                     std::string("a\0", 2),
                                     std::string("\0", 1),
                                     std::string("\0\xff", 2)};
  for (size_t i = 0; i < ids.size(); ++i) {
    auto boundary = SyncChunkBoundary::fromChunkId(ids[i]);
    EXPECT_TRUE(boundary.valid());
    EXPECT_LT(SyncChunkBoundary::start(), boundary);
    EXPECT_LT(boundary, SyncChunkBoundary::end());
    for (size_t j = 0; j < ids.size(); ++j) {
      EXPECT_EQ(compareSyncChunkIds(ids[i], ids[j]), i <=> j);
      EXPECT_EQ(boundary <=> SyncChunkBoundary::fromChunkId(ids[j]), i <=> j);
      EXPECT_EQ(boundary.compareChunkId(ids[j]), i <=> j);
    }
  }
  auto invalid = SyncChunkBoundary::start();
  invalid.chunkId = "a";
  EXPECT_FALSE(invalid.valid());
  invalid.kind = SyncChunkBoundaryKind::End;
  EXPECT_FALSE(invalid.valid());
  invalid.chunkId.clear();
  invalid.kind = static_cast<SyncChunkBoundaryKind>(255);
  EXPECT_FALSE(invalid.valid());
}

TEST(TestChunkIdRange, EncodingBoundariesAndPagination) {
  const auto id = [](std::string_view value) { return ChunkId(value); };
  const auto split = id(std::string_view("\x80", 1));
  EXPECT_FALSE(ChunkId{}.isOrdered());
  EXPECT_FALSE(id(std::string_view("\x7f\xff", 2)).isOrdered());
  EXPECT_TRUE(split.isOrdered());
  EXPECT_TRUE(id(std::string_view("\xff", 1)).isOrdered());

  ChunkIdRange legacy{ChunkId{}, split, 1};
  ASSERT_OK(validateChunkIdRangeEncoding(legacy));
  legacy.advancePast(id("a"));
  EXPECT_EQ(legacy.begin, ChunkId{});
  EXPECT_EQ(legacy.end, id("a"));

  ChunkIdRange ordered{split, id(std::string_view("\x81", 1)), 1};
  ASSERT_OK(validateChunkIdRangeEncoding(ordered));
  const auto last = id(std::string_view("\x80\xff", 2));
  ordered.advancePast(last);
  EXPECT_EQ(ordered.begin, id(std::string_view("\x80\xff\0", 3)));
  EXPECT_EQ(ordered.end, id(std::string_view("\x81", 1)));
  ASSERT_OK(validateChunkIdRangeEncoding(ordered));

  // Including the split ID is a crossing even when the count is zero.
  for (auto limit : {0u, 1u}) {
    ASSERT_ERROR(validateChunkIdRangeEncoding({id("a"), split.rangeEndForCurrentChunk(), limit}),
                 StatusCode::kInvalidArg);
    ASSERT_ERROR(validateChunkIdRangeEncoding({ChunkId{}, id(std::string_view("\xff", 1)), limit}),
                 StatusCode::kInvalidArg);
  }
  ASSERT_OK(validateChunkIdRangeEncoding({split, split, 1}));
  ASSERT_OK(validateChunkIdRangeEncoding({split, id("a"), 1}));
}

TEST(TestSyncScanProtocol, BinaryCursorAndCompactMetadataRoundTrip) {
  SyncScanReq req;
  req.vChainId = {ChainId{3}, ChainVer{7}};
  req.targetId = TargetId{5};
  req.begin = SyncChunkBoundary::fromChunkId(std::string_view("\xff\0", 2));
  req.upperBound = SyncChunkBoundary::fromChunkId(std::string_view("\0\xff", 2));
  req.maxCommitted = 1;
  SyncScanReq decoded;
  ASSERT_OK(serde::deserialize(decoded, serde::serialize(req)));
  EXPECT_TRUE(serde::equals(req, decoded));

  SyncChunkPage page;
  page.entries.push_back(syncMeta(req.begin.chunkId));
  auto &meta = page.entries.back();
  meta.updateVer = ChunkVer{4};
  meta.commitVer = ChunkVer{3};
  meta.chainVer = ChainVer{7};
  meta.chunkState = ChunkState::CLEAN;
  meta.checksum = {ChecksumType::CRC32C, 0xff00ff00};
  page.coveredEnd = req.upperBound;
  page.reachedUpperBound = true;
  SyncChunkPage decodedPage;
  ASSERT_OK(serde::deserialize(decodedPage, serde::serialize(page)));
  EXPECT_EQ(page.coveredEnd, decodedPage.coveredEnd);
  EXPECT_EQ(page.reachedUpperBound, decodedPage.reachedUpperBound);
  ASSERT_EQ(page.entries.size(), decodedPage.entries.size());
  for (size_t i = 0; i < page.entries.size(); ++i) {
    EXPECT_TRUE(serde::equals(page.entries[i], decodedPage.entries[i]));
  }
  ASSERT_OK(validateSyncChunkPage(decodedPage, req.begin, req.upperBound));

  EXPECT_NE(std::find(StorageSerde<>::kAdminMethodIds.begin(),
                      StorageSerde<>::kAdminMethodIds.end(),
                      StorageSerde<>::syncScanMethodId),
            StorageSerde<>::kAdminMethodIds.end());
}

TEST(TestSyncScanProtocol, RejectsInvalidCoverageAndUnorderedEntries) {
  const auto begin = SyncChunkBoundary::fromChunkId("z");
  const auto upper = SyncChunkBoundary::fromChunkId("a");
  SyncChunkPage page;
  page.entries = {syncMeta("z"), syncMeta("x")};
  page.coveredEnd = SyncChunkBoundary::fromChunkId("m");
  ASSERT_OK(validateSyncChunkPage(page, begin, upper));

  auto malformed = page;
  malformed.coveredEnd = begin;
  ASSERT_ERROR(validateSyncChunkPage(malformed, begin, upper), StatusCode::kDataCorruption);
  malformed = page;
  malformed.coveredEnd = SyncChunkBoundary::end();
  ASSERT_ERROR(validateSyncChunkPage(malformed, begin, upper), StatusCode::kDataCorruption);
  malformed = page;
  malformed.reachedUpperBound = true;
  ASSERT_ERROR(validateSyncChunkPage(malformed, begin, upper), StatusCode::kDataCorruption);
  malformed = page;
  malformed.entries.push_back(syncMeta("m"));
  ASSERT_ERROR(validateSyncChunkPage(malformed, begin, upper), StatusCode::kDataCorruption);
  malformed = page;
  malformed.entries.push_back(syncMeta("x"));
  ASSERT_ERROR(validateSyncChunkPage(malformed, begin, upper), StatusCode::kDataCorruption);
  malformed = page;
  std::reverse(malformed.entries.begin(), malformed.entries.end());
  ASSERT_ERROR(validateSyncChunkPage(malformed, begin, upper), StatusCode::kDataCorruption);
  ASSERT_ERROR(validateSyncChunkPage(page, upper, begin), StatusCode::kInvalidArg);
}

TEST(TestSyncScanProtocol, EmptyCompletedRangesAreValid) {
  for (const auto &boundary :
       {SyncChunkBoundary::start(), SyncChunkBoundary::fromChunkId(""), SyncChunkBoundary::end()}) {
    SyncChunkPage page;
    page.coveredEnd = boundary;
    page.reachedUpperBound = true;
    ASSERT_OK(validateSyncChunkPage(page, boundary, boundary));
    page.reachedUpperBound = false;
    ASSERT_ERROR(validateSyncChunkPage(page, boundary, boundary), StatusCode::kDataCorruption);
  }
  SyncChunkPage page;
  page.coveredEnd = SyncChunkBoundary::end();
  page.reachedUpperBound = true;
  ASSERT_OK(validateSyncChunkPage(page, SyncChunkBoundary::start(), SyncChunkBoundary::end()));
}

TEST(TestSyncScanProtocol, ValidatesMixedEncodingPages) {
  const auto start = SyncChunkBoundary::start();
  const auto end = SyncChunkBoundary::end();
  SyncChunkPage page;
  page.entries = {syncMeta(std::string_view("\x80\0", 2)),
                  syncMeta(std::string_view("\x80\xff", 2)),
                  syncMeta(std::string_view("\x81", 1)),
                  syncMeta(std::string_view("\xff", 1)),
                  syncMeta("z"),
                  syncMeta("a")};
  page.coveredEnd = end;
  page.reachedUpperBound = true;
  ASSERT_OK(validateSyncChunkPage(page, start, end));

  auto malformed = page;
  std::swap(malformed.entries[0], malformed.entries[1]);
  ASSERT_ERROR(validateSyncChunkPage(malformed, start, end), StatusCode::kDataCorruption);
  malformed = page;
  std::swap(malformed.entries[2], malformed.entries[3]);
  ASSERT_ERROR(validateSyncChunkPage(malformed, start, end), StatusCode::kDataCorruption);

  const auto upper = SyncChunkBoundary::fromChunkId(std::string_view("\x81", 1));
  page.entries.resize(2);
  page.coveredEnd = upper;
  ASSERT_OK(validateSyncChunkPage(page, start, upper));
  page.entries.push_back(syncMeta(upper.chunkId));
  ASSERT_ERROR(validateSyncChunkPage(page, start, upper), StatusCode::kDataCorruption);
}

class TestSyncScan : public UnitTestFabric, public ::testing::Test {
 protected:
  TestSyncScan()
      : UnitTestFabric(SystemSetupConfig{}) {
    setupConfig_.set_data_paths({folly::fs::temp_directory_path()});
  }

  void SetUp() override {
    net::test::SetupIB::SetUpTestSuite();
    ASSERT_TRUE(setUpStorageSystem());
  }

  void TearDown() override { tearDownStorageSystem(); }

  Result<SyncChunkPage> scan(const SyncScanReq &req, Duration elapsed = 1_s, Duration timeout = 0_s) {
    serde::MessagePacket<> packet;
    if (timeout > 0_s) {
      packet.timestamp.emplace();
      packet.timestamp->timeout = timeout.asUs().count();
    }
    serde::CallContext::ServiceWrapper wrapper;
    serde::CallContext ctx(packet, nullptr, wrapper, RelativeTime::now() - elapsed);
    return folly::coro::blockingWait(components().storageOperator.syncScan(ctx, req));
  }

  Components &components() { return StorageServerHelper::components(*storageServers_.front()); }
};

TEST_F(TestSyncScan, GetAllChunkMetadataSharesSyncStartAdmission) {
  auto target = components().targetMap.getByChainId({firstChainId_}, true);
  ASSERT_OK(target);
  const SyncStartReq syncReq{.vChainId = (*target)->vChainId};
  const GetAllChunkMetadataReq metadataReq{.targetId = (*target)->targetId};
  serde::MessagePacket<> packet;
  serde::CallContext::ServiceWrapper wrapper;
  serde::CallContext ctx(packet, nullptr, wrapper);
  folly::ManualExecutor syncExecutor, metadataExecutor;

  auto &config = serverConfigs_.front().storage();
  auto restore = fmt::format("sync_start_max_concurrency = {}", config.sync_start_max_concurrency());
  auto cleanup = folly::makeGuard([&] {
    EXPECT_TRUE(config.atomicallyUpdate(std::string_view(restore)));
    syncExecutor.drain();
    metadataExecutor.drain();
  });
  ASSERT_OK(config.atomicallyUpdate(std::string_view("sync_start_max_concurrency = 0")));
  auto &op = components().storageOperator;
  auto sync = op.syncStart(ctx, syncReq).scheduleOn(&syncExecutor).start();
  syncExecutor.drain();
  EXPECT_FALSE(sync.isReady());

  // The sole token is now assigned to syncStart, whose executor stays paused.
  ASSERT_OK(config.atomicallyUpdate(std::string_view("sync_start_max_concurrency = 1")));
  auto metadata = op.getAllChunkMetadata(metadataReq, &ctx).scheduleOn(&metadataExecutor).start();
  metadataExecutor.drain();
  EXPECT_FALSE(metadata.isReady());

  syncExecutor.drain();
  metadataExecutor.drain();
  ASSERT_TRUE(sync.isReady());
  ASSERT_ERROR(std::move(sync).get(), StorageCode::kSyncStartFailed);  // The target is serving.
  ASSERT_TRUE(metadata.isReady());
  ASSERT_OK(std::move(metadata).get());
}

TEST_F(TestSyncScan, GetAllChunkMetadataPageValidatesLimitAndReplica) {
  auto target = components().targetMap.getByChainId({firstChainId_}, true);
  ASSERT_OK(target);
  GetAllChunkMetadataReq req{.targetId = (*target)->targetId, .vChainId = (*target)->vChainId};
  auto fetch = [&] { return folly::coro::blockingWait(components().storageOperator.getAllChunkMetadata(req)); };
  req.pageSize = kMaxChunkMetadataPageSize + 1;
  ASSERT_ERROR(fetch(), StatusCode::kInvalidArg);
  req.pageSize = kMaxChunkMetadataPageSize;
  auto empty = fetch();
  ASSERT_OK(empty);
  ASSERT_TRUE(empty->paginated);
  ASSERT_TRUE(empty->chunkMetaVec.empty());
  ASSERT_FALSE(empty->nextBegin);

  ++req.targetId.toUnderType();
  ASSERT_ERROR(fetch(), StorageClientCode::kRoutingError);

  const ChunkId id(1, 2);
  std::vector<uint8_t> data(4096, 0xab);
  ASSERT_RESULT_EQ(data.size(), writeToChunk(firstChainId_, id, data).lengthInfo);
  req.targetId = (*target)->targetId;
  req.pageSize = 0;
  req.begin = ChunkId(1, 1);
  auto full = fetch();
  ASSERT_OK(full);
  ASSERT_FALSE(full->paginated);
  ASSERT_FALSE(full->nextBegin);
  ASSERT_EQ(full->chunkMetaVec.size(), 1u);
  EXPECT_EQ(full->chunkMetaVec.front().chunkId, id);
}

TEST_F(TestSyncScan, ScansPagesAndRejectsWrongIdentityStateAndExpiredRequests) {
  const ChunkId high(1, 2);
  const ChunkId low(1, 1);
  std::vector<uint8_t> data(4096, 0xab);
  ASSERT_RESULT_EQ(data.size(), writeToChunk(firstChainId_, high, data).lengthInfo);
  ASSERT_RESULT_EQ(data.size(), writeToChunk(firstChainId_, low, data).lengthInfo);

  auto target = components().targetMap.getByChainId({firstChainId_}, true);
  ASSERT_OK(target);
  SyncScanReq req;
  req.vChainId = (*target)->vChainId;
  req.targetId = (*target)->targetId;
  req.maxCommitted = 1;
  ASSERT_ERROR(scan(req), StorageCode::kSyncStartFailed);

  ASSERT_TRUE(updateRoutingInfo([&](auto &routing) {
    auto &chain = routing.chains.at(firstChainId_);
    ++chain.chainVersion.toUnderType();
    chain.targets.front().publicState = flat::PublicTargetState::SYNCING;
    auto &info = routing.targets.at(req.targetId);
    info.publicState = flat::PublicTargetState::SYNCING;
    info.localState = flat::LocalTargetState::ONLINE;
    req.vChainId.chainVer = chain.chainVersion;
  }));
  TargetMapHelper::setLocalTargetState(*storageServers_.front(), flat::LocalTargetState::ONLINE);

  EXPECT_EQ(&components().getCoroutinesPool(StorageSerde<>::syncScanMethodId), &components().syncPool);
  auto first = scan(req);
  ASSERT_OK(first);
  ASSERT_EQ(first->entries.size(), 1);
  EXPECT_EQ(first->entries.front().chunkId, high);
  EXPECT_EQ(first->coveredEnd, SyncChunkBoundary::fromChunkId(low.data()));
  EXPECT_FALSE(first->reachedUpperBound);

  req.begin = first->coveredEnd;
  net::Client::Config messengerConfig;
  client::StorageMessenger messenger(messengerConfig);
  ASSERT_OK(messenger.start());
  const auto addresses = net::AddressList::from(storageServers_.front()->groups().front()->addressList());
  auto last = folly::coro::blockingWait(messenger.syncScan(addresses, req));
  ASSERT_OK(last);
  ASSERT_EQ(last->entries.size(), 1);
  EXPECT_EQ(last->entries.front().chunkId, low);
  EXPECT_EQ(last->coveredEnd, SyncChunkBoundary::end());
  EXPECT_TRUE(last->reachedUpperBound);

  ASSERT_ERROR(scan(req, 1_s, 1_us), RPCCode::kRequestExpired);
  ASSERT_ERROR(scan(req, 2_min, 3_min), StorageClientCode::kResourceBusy);
  auto invalid = req;
  ++invalid.targetId.toUnderType();
  ASSERT_ERROR(scan(invalid), StorageCode::kSyncStartFailed);
  invalid = req;
  --invalid.vChainId.chainVer.toUnderType();
  ASSERT_ERROR(scan(invalid), StorageClientCode::kRoutingVersionMismatch);
  invalid = req;
  invalid.maxCommitted = 0;
  ASSERT_ERROR(scan(invalid), StatusCode::kInvalidArg);

  // Finishing the last page does not permit an old round to complete after the
  // chain changes. Both another page and syncDone must reject the original version.
  ASSERT_TRUE(updateRoutingInfo([&](auto &routing) { ++routing.chains.at(firstChainId_).chainVersion.toUnderType(); }));
  ASSERT_ERROR(scan(req), StorageClientCode::kRoutingVersionMismatch);
  SyncDoneReq done;
  done.vChainId = req.vChainId;
  ASSERT_ERROR(folly::coro::blockingWait(components().storageOperator.syncDone(done)),
               StorageClientCode::kRoutingVersionMismatch);
  ASSERT_TRUE(TargetMapHelper::checkLocalTargetState(*storageServers_.front(), flat::LocalTargetState::ONLINE));
  ++req.vChainId.chainVer.toUnderType();
  TargetMapHelper::setLocalTargetState(*storageServers_.front(), flat::LocalTargetState::OFFLINE);
  ASSERT_ERROR(scan(req), StorageCode::kTargetOffline);
}

}  // namespace
}  // namespace hf3fs::storage::test
