#include <algorithm>
#include <array>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <fmt/core.h>
#include <fmt/ranges.h>
#include <folly/FileUtil.h>
#include <folly/Indestructible.h>
#include <folly/Subprocess.h>
#include <folly/experimental/TestUtil.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <fstream>
#include <map>
#include <optional>
#include <stdexcept>
#include <thread>

#include "client/blob_kv/Metrics.h"
#include "client/blob_kv/TableCatalog.h"
#include "client/blob_kv/internal/TableAccess.h"
#include "client/blob_kv/lib/BlobKvLib.h"
#include "common/monitor/Monitor.h"
#include "common/net/ib/IBDevice.h"
#include "common/utils/Duration.h"
#include "common/utils/Path.h"
#include "common/utils/Uuid.h"
#include "fdb/FDBContext.h"
#include "memory/common/GlobalMemoryAllocator.h"
#include "tests/blob_kv_e2e/BlobKvE2EFixture.h"

namespace hf3fs::testing {
namespace {

bool waitUntil(auto &&predicate, std::chrono::seconds timeout = std::chrono::seconds(5)) {
  using namespace std::chrono_literals;
  constexpr auto kPollInterval = 10ms;
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  do {
    if (predicate()) return true;
    std::this_thread::sleep_for(kPollInterval);
  } while (std::chrono::steady_clock::now() < deadline);
  return false;
}

enum class SdkScenario { kRequestsAndReload, kHostMonitor, kMonitorStartFailure, kMaintenanceService, kTableLifecycle };

// Each scenario runs in a death-test child with a cluster of its own; the parent needs none.
class BlobKvLibE2ETest : public BlobKvE2EFixture, public ::testing::WithParamInterface<SdkScenario> {
 protected:
  static void SetUpTestSuite() {}

  void runClientScenario();
  void checkTableLifecycle(const Path &servicePath);
  void checkRequestsAndReload(const Path &clusterPath,
                              const Path &servicePath,
                              const Path &reportPath,
                              const std::string &clientName);
};

void BlobKvLibE2ETest::checkRequestsAndReload(const Path &clusterPath,
                                              const Path &servicePath,
                                              const Path &reportPath,
                                              const std::string &clientName) {
  folly::test::TemporaryDirectory entryDir;
  const auto link = entryDir.path() / "service.toml";
  boost::filesystem::create_symlink(servicePath, link);
  blob_kv::lib::BlobKvLibClient client(link.string());
  ASSERT_TRUE(boost::filesystem::remove(link));  // Reload must use the resolved path.
  EXPECT_EQ(monitor::Monitor::getDefaultInstance().getCollectorCount(), 0);

  auto named = client.createTable("sdk-table", std::nullopt);
  ASSERT_TRUE(named.status.ok()) << named.status.message;
  ASSERT_TRUE(named.table);
  EXPECT_EQ(client.createTable("sdk-table", std::nullopt).status.code, StorageClientCode::kChunkAlreadyExists);
  EXPECT_EQ(client.openTable("absent-table", std::nullopt).status.code, StorageClientCode::kChunkNotFound);
  constexpr uint64_t kSmallValueLimit = 16 << 20;
  constexpr uint64_t kLargeFooter = 256 << 10;
  auto other = client.createTable("other-table", std::nullopt);
  ASSERT_TRUE(other.status.ok()) << other.status.message;
  ASSERT_TRUE(other.table);
  EXPECT_NE(named.table->info().id, other.table->info().id);
  auto sessions = folly::coro::blockingWait(fsClient_->mgmtd_client()->listClientSessions(false));
  ASSERT_OK(sessions);
  std::optional<String> keySessionId;
  std::optional<String> chunkSessionId;
  size_t ownSessions = 0;
  for (const auto &session : sessions->sessions) {
    if (session.description.starts_with(clientName + "-")) ++ownSessions;
    if (session.description.starts_with(clientName + "-key:")) keySessionId = session.clientId;
    if (session.description.starts_with(clientName + "-chunk:")) chunkSessionId = session.clientId;
  }
  ASSERT_TRUE(keySessionId.has_value());
  ASSERT_TRUE(chunkSessionId.has_value());
  EXPECT_NE(*keySessionId, *chunkSessionId);
  EXPECT_EQ(ownSessions, 2);  // Catalog and Table handles do not start sessions.

  // SDK adaptation of packed, multipart, empty and missing values.
  std::vector<uint8_t> data(bkvConfig_.chunk_size().toInt() + 1, 0xA7);
  const std::array<blob_kv::lib::PutRequest, 3> puts{{
      {.key = "packed", .data = data.data(), .size = 1024},
      {.key = "multipart", .data = data.data(), .size = data.size()},
      {.key = "empty", .size = 0},
  }};
  auto written = named.table->batchPut(puts.data(), puts.size(), true, std::nullopt);
  ASSERT_EQ(written.size(), puts.size());
  for (const auto &result : written) ASSERT_TRUE(result.status.ok()) << result.status.message;
  const std::array<blob_kv::lib::GetRequest, 4> gets{
      {{.key = "packed"}, {.key = "multipart"}, {.key = "empty"}, {.key = "missing"}}};
  for (bool metaOnly : {false, true}) {
    const auto results = named.table->batchGet(gets.data(), gets.size(), metaOnly, std::nullopt);
    ASSERT_EQ(results.size(), gets.size());
    for (size_t i = 0; i < results.size(); ++i) {
      const auto &result = results[i];
      ASSERT_TRUE(result.status.ok()) << result.status.message;
      EXPECT_EQ(result.found, i < puts.size());
      const auto expectedSize = i < puts.size() ? puts[i].size : 0;
      EXPECT_EQ(result.size, expectedSize);
      const auto bytes = metaOnly ? 0 : expectedSize;
      EXPECT_EQ(result.data, (std::vector<uint8_t>(data.begin(), data.begin() + bytes)));
    }
  }
  {
    // Meta-only batches read no value, so there is nothing to attach.
    auto metaOnly =
        blob_kv::internal::TableAccess::prepareBatchGet(*named.table, gets, /*metaOnly=*/true, std::nullopt);
    EXPECT_FALSE(metaOnly.hasHddReads());
    for (size_t i = 0; i < metaOnly.size(); ++i) {
      EXPECT_EQ(metaOnly.valueSize(i), 0u);
    }
    const auto metaResults = blob_kv::internal::TableAccess::finishBatchGet(*named.table, std::move(metaOnly));
    ASSERT_EQ(metaResults.size(), gets.size());
    const auto &metaResult = metaResults[0].result;
    EXPECT_TRUE(metaResult.status.ok() && metaResult.found && metaResult.data.empty());
    EXPECT_EQ(metaResult.size, puts[0].size);
    EXPECT_FALSE(metaResults[0].readIntoOutputBuffer);
  }
  {
    // Experimental enableInlineValues sets incompat:inline_values and maxInlineMetaChunkSize=4096, and stores small
    // values inline in SSD MetaChunks without HDD locations.
    auto inlineTable = client.createTable("inline-sdk-table",
                                          blob_kv::lib::CreateTableOptions{.enableInlineValues = true},
                                          std::nullopt);
    ASSERT_TRUE(inlineTable.status.ok()) << inlineTable.status.message;
    ASSERT_TRUE(inlineTable.table);
    blob_kv::TableCatalog catalog(keys());
    auto openedRecord = folly::coro::blockingWait(
        catalog.open("inline-sdk-table", blob_kv::Client::makeUserInfo(), blob_kv::Deadline::fromTimeout(30'000'000)));
    ASSERT_OK(openedRecord);
    EXPECT_TRUE(openedRecord->features.has(blob_kv::TableFeatures::kInlineValues));
    EXPECT_EQ(openedRecord->maxInlineMetaChunkSize, blob_kv::kInlineValueMaxSize);

    const std::vector<uint8_t> smallPayload(1024, 0x5A);
    const std::array<blob_kv::lib::PutRequest, 1> inlinePut{
        {{.key = "small-inline", .data = smallPayload.data(), .size = smallPayload.size()}}};
    const auto inlinePutRes = inlineTable.table->batchPut(inlinePut.data(), inlinePut.size(), true, std::nullopt);
    ASSERT_EQ(inlinePutRes.size(), 1u);
    ASSERT_TRUE(inlinePutRes[0].status.ok()) << inlinePutRes[0].status.message;

    const auto metaChunkId = blob_kv::makeMetaChunkId(openedRecord->id, "small-inline");
    const auto rawReads = folly::coro::blockingWait(keys().batchRead(openedRecord->id,
                                                                     {&metaChunkId, 1},
                                                                     blob_kv::Client::makeUserInfo(),
                                                                     blob_kv::Deadline::fromTimeout(30'000'000)));
    ASSERT_OK(rawReads);
    ASSERT_EQ(rawReads->size(), 1u);
    ASSERT_TRUE((*rawReads)[0].found);
    const auto &rawData = (*rawReads)[0].data;
    const auto decoded = blob_kv::decodeMetaChunkRecord(
        std::string_view(reinterpret_cast<const char *>(rawData.data()), rawData.size()));
    ASSERT_OK(decoded);
    EXPECT_TRUE(decoded->isInlineValue());
    EXPECT_EQ(decoded->inlineSize, smallPayload.size());
    EXPECT_TRUE(decoded->locations.empty());

    const std::array<blob_kv::lib::GetRequest, 1> inlineGet{{{.key = "small-inline"}}};
    const auto inlineGetRes = inlineTable.table->batchGet(inlineGet.data(), inlineGet.size(), false, std::nullopt);
    ASSERT_EQ(inlineGetRes.size(), 1u);
    ASSERT_TRUE(inlineGetRes[0].status.ok()) << inlineGetRes[0].status.message;
    EXPECT_TRUE(inlineGetRes[0].found);
    EXPECT_EQ(inlineGetRes[0].data, smallPayload);

    // Public two-phase batchGet also reads SSD-inline values directly into caller-attached buffers via local
    // completion.
    {
      auto preparedInline = inlineTable.table->prepareBatchGet(inlineGet.data(), inlineGet.size(), std::nullopt);
      ASSERT_EQ(preparedInline.size(), 1u);
      ASSERT_EQ(preparedInline.valueSize(0), smallPayload.size());
      std::vector<uint8_t> inlineBuf(smallPayload.size(), 0);
      preparedInline.setOutputBuffer(0, inlineBuf.data(), inlineBuf.size());
      const auto finishedInline = inlineTable.table->finishBatchGet(std::move(preparedInline));
      ASSERT_EQ(finishedInline.size(), 1u);
      ASSERT_TRUE(finishedInline[0].status.ok()) << finishedInline[0].status.message;
      EXPECT_TRUE(finishedInline[0].found);
      EXPECT_EQ(finishedInline[0].size, smallPayload.size());
      EXPECT_TRUE(finishedInline[0].data.empty());
      EXPECT_EQ(inlineBuf, smallPayload);
    }

    // Verify scanTableStats counts inlineKeys/inlineBytes, mergeStats filters liveKeys/logicalBytes on kInlineValues
    // tables, and setMaxInlineMetaChunkSize(0) keeps kInlineValues monotonically set.
    const std::atomic<bool> stop{false};
    const auto scanned = folly::coro::blockingWait(
        bkvClient_->scanTableStats(openedRecord->id, bkvConfig_, blob_kv::TableScanOptions{}, stop));
    ASSERT_OK(scanned);
    EXPECT_EQ(scanned->liveKeys, 1u);
    EXPECT_EQ(scanned->logicalBytes, smallPayload.size());
    EXPECT_EQ(scanned->inlineKeys, 1u);
    EXPECT_EQ(scanned->inlineBytes, smallPayload.size());

    const auto nowUs = UtcTime::now().toMicroseconds();
    const blob_kv::TableStatsRecord statsRec{.startedAtUs = nowUs,
                                             .completedAtUs = nowUs,
                                             .stats = *scanned,
                                             .sampleEvery = 1};
    ASSERT_OK(folly::coro::blockingWait(catalog.updateStats(openedRecord->id,
                                                            statsRec,
                                                            blob_kv::Client::makeUserInfo(),
                                                            blob_kv::Deadline::fromTimeout(30'000'000))));
    const blob_kv::TableStatsDelta delta{.liveKeys = -1,
                                         .logicalBytes = -static_cast<int64_t>(smallPayload.size()),
                                         .hddBlobs = 2,
                                         .hddCapacityBytes = 8192};
    ASSERT_OK(folly::coro::blockingWait(catalog.mergeStats(openedRecord->id,
                                                           openedRecord->features,
                                                           delta,
                                                           blob_kv::Client::makeUserInfo(),
                                                           blob_kv::Deadline::fromTimeout(30'000'000))));
    const auto mergedStats = folly::coro::blockingWait(catalog.readStats(openedRecord->id,
                                                                         blob_kv::Client::makeUserInfo(),
                                                                         blob_kv::Deadline::fromTimeout(30'000'000)));
    ASSERT_OK(mergedStats);
    EXPECT_EQ(mergedStats->stats.liveKeys, 1u);
    EXPECT_EQ(mergedStats->stats.logicalBytes, smallPayload.size());
    EXPECT_EQ(mergedStats->stats.hddBlobs, 2u);
    EXPECT_EQ(mergedStats->stats.hddCapacityBytes, 8192u);
    EXPECT_EQ(mergedStats->sampleEvery, 1u);

    ASSERT_OK(folly::coro::blockingWait(catalog.setMaxInlineMetaChunkSize("inline-sdk-table",
                                                                          openedRecord->id,
                                                                          /*maxInlineMetaChunkSize=*/0,
                                                                          /*allowExternalMetaChunk=*/false,
                                                                          blob_kv::Client::makeUserInfo(),
                                                                          blob_kv::Deadline::fromTimeout(30'000'000))));
    const auto disabledRecord = folly::coro::blockingWait(
        catalog.open("inline-sdk-table", blob_kv::Client::makeUserInfo(), blob_kv::Deadline::fromTimeout(30'000'000)));
    ASSERT_OK(disabledRecord);
    EXPECT_EQ(disabledRecord->maxInlineMetaChunkSize, 0u);
    EXPECT_TRUE(disabledRecord->features.has(blob_kv::TableFeatures::kInlineValues));
  }
  {
    // Per-table maxKeyLen=1024 sets incompat:long_keys and works end-to-end across put/overwrite/get/openBlob/delete,
    // stats scan, and pending maintenance.
    auto zeroCreate =
        client.createTable("zero-key-len-table", blob_kv::lib::CreateTableOptions{.maxKeyLen = 0}, std::nullopt);
    EXPECT_FALSE(zeroCreate.status.ok());

    auto badCreate =
        client.createTable("bad-key-len-table",
                           blob_kv::lib::CreateTableOptions{.maxKeyLen = blob_kv::kMaxConfigurableKeyLen + 1},
                           std::nullopt);
    EXPECT_FALSE(badCreate.status.ok());

    auto longTable = client.createTable("long-key-sdk-table",
                                        blob_kv::lib::CreateTableOptions{.maxKeyLen = blob_kv::kMaxConfigurableKeyLen},
                                        std::nullopt);
    ASSERT_TRUE(longTable.status.ok()) << longTable.status.message;
    ASSERT_TRUE(longTable.table);
    blob_kv::TableCatalog catalog(keys());
    const auto longRecord = folly::coro::blockingWait(catalog.open("long-key-sdk-table",
                                                                   blob_kv::Client::makeUserInfo(),
                                                                   blob_kv::Deadline::fromTimeout(30'000'000)));
    ASSERT_OK(longRecord);
    EXPECT_EQ(longRecord->maxKeyLen, blob_kv::kMaxConfigurableKeyLen);
    EXPECT_TRUE(longRecord->features.has(blob_kv::TableFeatures::kLongKeys));

    std::string longKey = "s3/bucket/prefix/";
    longKey.resize(blob_kv::kMaxConfigurableKeyLen, 'k');
    std::string longKey2 = "s3/bucket/prefix2/";
    longKey2.resize(blob_kv::kMaxConfigurableKeyLen, 'm');
    const std::string overKey(blob_kv::kMaxConfigurableKeyLen + 1, 'x');
    const std::vector<uint8_t> payload1(4096, 0x31);
    const std::vector<uint8_t> payload2(4096, 0x62);

    const std::array<blob_kv::lib::PutRequest, 2> longPuts{
        {{.key = longKey, .data = payload1.data(), .size = payload1.size()},
         {.key = overKey, .data = payload1.data(), .size = payload1.size()}}};
    const auto longPutRes =
        longTable.table->batchPut(longPuts.data(), longPuts.size(), /*overwrite=*/true, std::nullopt);
    ASSERT_EQ(longPutRes.size(), 2u);
    EXPECT_TRUE(longPutRes[0].status.ok()) << longPutRes[0].status.message;
    EXPECT_EQ(longPutRes[1].status.code, StatusCode::kInvalidArg);

    // Overwrite the 1024B key to generate a RemoveRef hint carrying the 1024B key, then write a second 1024B key
    // in a separate batch so compaction has two sparse HDD chunks to consolidate into one.
    const std::array<blob_kv::lib::PutRequest, 1> overwritePut{
        {{.key = longKey, .data = payload2.data(), .size = payload2.size()}}};
    const auto overwriteRes =
        longTable.table->batchPut(overwritePut.data(), overwritePut.size(), /*overwrite=*/true, std::nullopt);
    ASSERT_EQ(overwriteRes.size(), 1u);
    ASSERT_TRUE(overwriteRes[0].status.ok()) << overwriteRes[0].status.message;

    const std::array<blob_kv::lib::PutRequest, 1> secondLongPut{
        {{.key = longKey2, .data = payload2.data(), .size = payload2.size()}}};
    const auto secondLongPutRes =
        longTable.table->batchPut(secondLongPut.data(), secondLongPut.size(), /*overwrite=*/true, std::nullopt);
    ASSERT_EQ(secondLongPutRes.size(), 1u);
    ASSERT_TRUE(secondLongPutRes[0].status.ok()) << secondLongPutRes[0].status.message;

    const std::array<blob_kv::lib::GetRequest, 2> longGets{{{.key = longKey}, {.key = overKey}}};
    const auto longGetRes =
        longTable.table->batchGet(longGets.data(), longGets.size(), /*metaOnly=*/false, std::nullopt);
    ASSERT_EQ(longGetRes.size(), 2u);
    ASSERT_TRUE(longGetRes[0].status.ok()) << longGetRes[0].status.message;
    EXPECT_TRUE(longGetRes[0].found);
    EXPECT_EQ(longGetRes[0].data, payload2);
    EXPECT_EQ(longGetRes[1].status.code, StatusCode::kInvalidArg);

    auto openedBlob = longTable.table->openBlob(longKey, std::nullopt);
    ASSERT_TRUE(openedBlob.status.ok()) << openedBlob.status.message;
    ASSERT_TRUE(openedBlob.reader.has_value());
    std::vector<uint8_t> streamed(payload2.size());
    const auto readRes = openedBlob.reader->readNext(streamed.data(), streamed.size(), std::nullopt);
    ASSERT_TRUE(readRes.status.ok()) << readRes.status.message;
    EXPECT_EQ(readRes.bytesRead, payload2.size());
    EXPECT_EQ(streamed, payload2);

    // Verify stats scan, Pending collection, and HDD compaction relocation all handle 1024B keys even under a
    // stale 128B TableConfig snapshot (simulating maintenance before Catalog refresh after increase-max-key-len).
    ASSERT_EQ(bkvConfig_.max_key_len(), blob_kv::kMaxKeyLen);
    const std::atomic<bool> stop{false};
    const auto stats = folly::coro::blockingWait(
        bkvClient_->scanTableStats(longRecord->id, bkvConfig_, blob_kv::TableScanOptions{}, stop));
    ASSERT_OK(stats);
    EXPECT_EQ(stats->liveKeys, 2u);
    EXPECT_EQ(stats->logicalBytes, 2 * payload2.size());

    blob_kv::maintenance::CandidatePassOptions collectOpts;
    collectOpts.mode = blob_kv::maintenance::CandidatePassOptions::Mode::kCollect;
    collectOpts.pendingMinAge = 0_s;
    blob_kv::TableStatsDelta collectDelta;
    const auto collected = folly::coro::blockingWait(
        bkvClient_->maintainCandidates(longRecord->id, bkvConfig_, collectOpts, stop, {}, collectDelta));
    ASSERT_OK(collected);
    EXPECT_EQ(collected->skipped, 0u);
    EXPECT_GT(collected->pendingFinished, 0u);

    // Exercise HDD Footer directory parsing and Compaction repacking with 1024B keys under stale 128B config.
    blob_kv::maintenance::CompactionOptions hddRelocate;
    hddRelocate.source = blob_kv::maintenance::CompactionOptions::Source::kHddRelocate;
    hddRelocate.minChunkAge = 0_s;
    hddRelocate.sourceUtilizationThreshold = 1.0;
    blob_kv::TableStatsDelta compactDelta;
    const auto compacted = folly::coro::blockingWait(
        bkvClient_->compactTable(longRecord->id, bkvConfig_, hddRelocate, stop, {}, compactDelta));
    ASSERT_OK(compacted);
    EXPECT_EQ(compacted->errors, 0u);
    EXPECT_GT(compacted->scanned, 0u);
    EXPECT_EQ(compacted->keysMoved, 2u);
    EXPECT_EQ(compacted->chunksWritten, 1u);

    const std::array<blob_kv::lib::GetRequest, 2> postCompactGets{{{.key = longKey}, {.key = longKey2}}};
    const auto postCompactGet =
        longTable.table->batchGet(postCompactGets.data(), postCompactGets.size(), /*metaOnly=*/false, std::nullopt);
    ASSERT_EQ(postCompactGet.size(), 2u);
    for (const auto &res : postCompactGet) {
      ASSERT_TRUE(res.status.ok()) << res.status.message;
      EXPECT_TRUE(res.found);
      EXPECT_EQ(res.data, payload2);
    }

    const std::array<blob_kv::lib::DeleteRequest, 2> longDels{{{.key = longKey}, {.key = overKey}}};
    const auto longDelRes = longTable.table->batchDelete(longDels.data(), longDels.size(), std::nullopt);
    ASSERT_EQ(longDelRes.size(), 2u);
    ASSERT_TRUE(longDelRes[0].status.ok()) << longDelRes[0].status.message;
    EXPECT_TRUE(longDelRes[0].found);
    EXPECT_EQ(longDelRes[1].status.code, StatusCode::kInvalidArg);

    // Raising max_key_len on an existing default table via Catalog and reopening enables 1024B keys.
    auto defaultTable = client.createTable("upgradable-key-len-table", std::nullopt);
    ASSERT_TRUE(defaultTable.status.ok()) << defaultTable.status.message;
    ASSERT_TRUE(defaultTable.table);
    const auto prePut =
        defaultTable.table->batchPut(overwritePut.data(), overwritePut.size(), /*overwrite=*/true, std::nullopt);
    ASSERT_EQ(prePut.size(), 1u);
    EXPECT_EQ(prePut[0].status.code, StatusCode::kInvalidArg);

    const auto defaultRecord = folly::coro::blockingWait(catalog.open("upgradable-key-len-table",
                                                                      blob_kv::Client::makeUserInfo(),
                                                                      blob_kv::Deadline::fromTimeout(30'000'000)));
    ASSERT_OK(defaultRecord);
    EXPECT_EQ(defaultRecord->maxKeyLen, 0u);
    EXPECT_FALSE(defaultRecord->features.has(blob_kv::TableFeatures::kLongKeys));
    ASSERT_OK(folly::coro::blockingWait(catalog.increaseMaxKeyLen("upgradable-key-len-table",
                                                                  defaultRecord->id,
                                                                  blob_kv::kMaxConfigurableKeyLen,
                                                                  blob_kv::Client::makeUserInfo(),
                                                                  blob_kv::Deadline::fromTimeout(30'000'000))));
    auto reopenedLong = client.openTable("upgradable-key-len-table", std::nullopt);
    ASSERT_TRUE(reopenedLong.status.ok()) << reopenedLong.status.message;
    ASSERT_TRUE(reopenedLong.table);
    const auto postPut =
        reopenedLong.table->batchPut(overwritePut.data(), overwritePut.size(), /*overwrite=*/true, std::nullopt);
    ASSERT_EQ(postPut.size(), 1u);
    EXPECT_TRUE(postPut[0].status.ok()) << postPut[0].status.message;
  }
  {
    auto prepared =
        blob_kv::internal::TableAccess::prepareBatchGet(*named.table, gets, /*metaOnly=*/false, std::nullopt);
    ASSERT_EQ(prepared.size(), gets.size());
    EXPECT_TRUE(prepared.hasHddReads());
    EXPECT_EQ(prepared.valueSize(0), puts[0].size);
    EXPECT_EQ(prepared.valueSize(1), puts[1].size);
    EXPECT_EQ(prepared.valueSize(2), 0u);
    EXPECT_EQ(prepared.valueSize(3), 0u);
    std::map<size_t, std::vector<uint8_t>> placedValues;
    for (size_t i = 0; i < prepared.size(); ++i) {
      const uint64_t valueSize = prepared.valueSize(i);
      if (valueSize == 0) {
        continue;
      }
      auto &buf = placedValues[i];
      buf.resize(valueSize);
      prepared.setOutputBuffer(i, buf);
    }
    const auto placed = blob_kv::internal::TableAccess::finishBatchGet(*named.table, std::move(prepared));
    ASSERT_EQ(placed.size(), gets.size());
    EXPECT_EQ(placedValues.size(), 2u);  // packed and multipart
    for (size_t i = 0; i < placed.size(); ++i) {
      const auto &result = placed[i].result;
      ASSERT_TRUE(result.status.ok()) << result.status.message;
      EXPECT_EQ(result.found, i < puts.size());
      EXPECT_TRUE(result.data.empty());
      EXPECT_EQ(placed[i].readIntoOutputBuffer, placedValues.contains(i));
      if (placedValues.contains(i)) {
        EXPECT_EQ(placedValues[i], (std::vector<uint8_t>(data.begin(), data.begin() + puts[i].size)));
      }
    }

    placedValues.clear();
    auto failedSlot =
        blob_kv::internal::TableAccess::prepareBatchGet(*named.table, gets, /*metaOnly=*/false, std::nullopt);
    ASSERT_EQ(failedSlot.size(), gets.size());
    placedValues[0].resize(failedSlot.valueSize(0));
    failedSlot.setOutputBuffer(0, placedValues[0]);
    failedSlot.failOutputAllocation(1);
    const auto unplaced = blob_kv::internal::TableAccess::finishBatchGet(*named.table, std::move(failedSlot));
    EXPECT_TRUE(unplaced[0].result.status.ok() && unplaced[0].result.found);  // Placed slot still succeeds.
    EXPECT_TRUE(unplaced[0].readIntoOutputBuffer);
    EXPECT_EQ(placedValues[0], (std::vector<uint8_t>(data.begin(), data.begin() + puts[0].size)));
    EXPECT_EQ(unplaced[1].result.status.code, StorageClientCode::kMemoryError);
    EXPECT_TRUE(unplaced[2].result.status.ok() && unplaced[2].result.found);  // Empty value needs no slot.
    EXPECT_TRUE(unplaced[3].result.status.ok() && !unplaced[3].result.found);
  }
  {
    // Public C++ SDK two-phase batchGet: contiguous caller-allocated output buffer, move semantics,
    // unattached fallback, size mismatch, empty batch, and mismatched-table guard.
    auto prepared = named.table->prepareBatchGet(gets.data(), gets.size(), std::nullopt);
    ASSERT_EQ(prepared.size(), gets.size());
    EXPECT_EQ(prepared.valueSize(0), puts[0].size);
    EXPECT_EQ(prepared.valueSize(1), puts[1].size);
    EXPECT_EQ(prepared.valueSize(2), 0u);
    EXPECT_EQ(prepared.valueSize(3), 0u);
    EXPECT_EQ(prepared.valueSize(gets.size()), 0u);

    std::vector<uint64_t> offsets(prepared.size(), 0);
    uint64_t totalBytes = 0;
    for (size_t i = 0; i < prepared.size(); ++i) {
      offsets[i] = totalBytes;
      totalBytes += prepared.valueSize(i);
    }
    std::vector<uint8_t> contiguous(totalBytes, 0);
    for (size_t i = 0; i < prepared.size(); ++i) {
      const uint64_t valueSize = prepared.valueSize(i);
      if (valueSize > 0) {
        prepared.setOutputBuffer(i, contiguous.data() + offsets[i], valueSize);
      } else {
        // No-op for zero-size, missing, and out-of-range slots.
        prepared.setOutputBuffer(i, nullptr, 0);
      }
    }
    prepared.setOutputBuffer(gets.size(), nullptr, 0);

    auto moved = std::move(prepared);
    EXPECT_EQ(prepared.size(), 0u);
    EXPECT_EQ(prepared.valueSize(0), 0u);
    prepared.setOutputBuffer(0, nullptr, 0);
    EXPECT_TRUE(named.table->finishBatchGet(std::move(prepared)).empty());

    const auto finished = named.table->finishBatchGet(std::move(moved));
    ASSERT_EQ(finished.size(), gets.size());
    for (size_t i = 0; i < finished.size(); ++i) {
      const auto &res = finished[i];
      ASSERT_TRUE(res.status.ok()) << res.status.message;
      EXPECT_EQ(res.found, i < puts.size());
      const uint64_t expectedSize = i < puts.size() ? puts[i].size : 0;
      EXPECT_EQ(res.size, expectedSize);
      EXPECT_TRUE(res.data.empty());
      if (expectedSize > 0) {
        EXPECT_TRUE(
            std::equal(contiguous.begin() + offsets[i], contiguous.begin() + offsets[i] + expectedSize, data.begin()));
      }
    }

    // Mixed attached slot (0) + unattached fallback slot (1) + empty (2) + missing (3).
    auto mixed = named.table->prepareBatchGet(gets.data(), gets.size(), std::nullopt);
    ASSERT_EQ(mixed.size(), gets.size());
    std::vector<uint8_t> slot0Buf(mixed.valueSize(0), 0);
    mixed.setOutputBuffer(0, slot0Buf.data(), slot0Buf.size());
    const auto mixedRes = named.table->finishBatchGet(std::move(mixed));
    ASSERT_EQ(mixedRes.size(), gets.size());
    ASSERT_TRUE(mixedRes[0].status.ok() && mixedRes[0].found);
    EXPECT_EQ(mixedRes[0].size, puts[0].size);
    EXPECT_TRUE(mixedRes[0].data.empty());
    EXPECT_EQ(slot0Buf, (std::vector<uint8_t>(data.begin(), data.begin() + puts[0].size)));
    ASSERT_TRUE(mixedRes[1].status.ok() && mixedRes[1].found);
    EXPECT_EQ(mixedRes[1].size, puts[1].size);
    EXPECT_EQ(mixedRes[1].data, (std::vector<uint8_t>(data.begin(), data.begin() + puts[1].size)));
    EXPECT_TRUE(mixedRes[2].status.ok() && mixedRes[2].found && mixedRes[2].size == 0 && mixedRes[2].data.empty());
    EXPECT_TRUE(mixedRes[3].status.ok() && !mixedRes[3].found);

    // Mismatched output buffer size fails only that item with kInvalidArg.
    auto badSize = named.table->prepareBatchGet(gets.data(), gets.size(), std::nullopt);
    std::vector<uint8_t> shortBuf(badSize.valueSize(0) - 1, 0);
    badSize.setOutputBuffer(0, shortBuf.data(), shortBuf.size());
    const auto badSizeRes = named.table->finishBatchGet(std::move(badSize));
    ASSERT_EQ(badSizeRes.size(), gets.size());
    EXPECT_EQ(badSizeRes[0].status.code, StatusCode::kInvalidArg);
    ASSERT_TRUE(badSizeRes[1].status.ok() && badSizeRes[1].found);
    EXPECT_EQ(badSizeRes[1].data, (std::vector<uint8_t>(data.begin(), data.begin() + puts[1].size)));

    // Mismatched Table handle returns per-item kInvalidArg instead of reading through the wrong table.
    auto wrongTable = named.table->prepareBatchGet(gets.data(), gets.size(), std::nullopt);
    const auto wrongTableRes = other.table->finishBatchGet(std::move(wrongTable));
    ASSERT_EQ(wrongTableRes.size(), gets.size());
    for (const auto &res : wrongTableRes) {
      EXPECT_EQ(res.status.code, StatusCode::kInvalidArg);
    }

    // Empty request batch and drop-without-finish both behave cleanly.
    auto emptyPrepared = named.table->prepareBatchGet(nullptr, 0, std::nullopt);
    EXPECT_EQ(emptyPrepared.size(), 0u);
    EXPECT_TRUE(named.table->finishBatchGet(std::move(emptyPrepared)).empty());
    {
      auto dropped = named.table->prepareBatchGet(gets.data(), gets.size(), std::nullopt);
      EXPECT_EQ(dropped.size(), gets.size());
    }
  }
  const auto isolated = other.table->batchGet(gets.data(), gets.size(), false, std::nullopt);
  for (const auto &result : isolated) {
    ASSERT_TRUE(result.status.ok()) << result.status.message;
    EXPECT_FALSE(result.found);
  }
  // New defaults do not change existing records. An opened handle also keeps
  // the shared runtime alive after its creating facade has been destroyed.
  const auto originalCluster = toml::parse_file(clusterPath.string());
  auto changedDefaults = originalCluster;
  changedDefaults["blob_kv"].as_table()->insert_or_assign("max_value_size", static_cast<int64_t>(kSmallValueLimit));
  changedDefaults["blob_kv"].as_table()->insert_or_assign("footer_reserved", static_cast<int64_t>(kLargeFooter));
  // Reverse the chains in a new version so using the wrong version cannot pass by chance.
  auto chains = hddChains(flat::ChainTableVersion(1));
  std::reverse(chains.begin(), chains.end());
  auto version = appendHddChainTable(chains);
  ASSERT_OK(version);
  changedDefaults["blob_kv"].as_table()->insert_or_assign("chunk_chain_table_version",
                                                          static_cast<int64_t>(version->toUnderType()));
  ASSERT_EQ(folly::writeFileAtomicNoThrow(clusterPath.string(), config::tomlToString(changedDefaults), {}), 0);
  auto temporary = std::make_unique<blob_kv::lib::BlobKvLibClient>(servicePath.string());
  auto fromDefaults = temporary->createTable("new-defaults", std::nullopt);
  ASSERT_TRUE(fromDefaults.status.ok()) << fromDefaults.status.message;
  ASSERT_TRUE(fromDefaults.table);
  auto limited = fromDefaults.table->batchPut(puts.data(), puts.size(), true, std::nullopt);
  ASSERT_EQ(limited.size(), puts.size());
  EXPECT_TRUE(limited[0].status.ok());
  EXPECT_EQ(limited[1].status.code, StatusCode::kInvalidArg);
  fromDefaults.table.reset();
  auto reopened = temporary->openTable("sdk-table", std::nullopt);
  temporary.reset();
  ASSERT_TRUE(reopened.status.ok()) << reopened.status.message;
  ASSERT_TRUE(reopened.table);
  EXPECT_EQ(reopened.table->info().id, named.table->info().id);
  EXPECT_EQ(reopened.table->info().createdAtUs, named.table->info().createdAtUs);
  const auto retained = reopened.table->batchGet(gets.data(), gets.size(), false, std::nullopt);
  ASSERT_EQ(retained.size(), gets.size());
  ASSERT_TRUE(retained[1].status.ok()) << retained[1].status.message;
  EXPECT_EQ(retained[1].data, data);
  const blob_kv::lib::PutRequest afterExpansion{.key = "after-expansion", .data = data.data(), .size = 1024};
  const auto newWrite = reopened.table->batchPut(&afterExpansion, 1, true, std::nullopt);
  ASSERT_TRUE(newWrite.front().status.ok()) << newWrite.front().status.message;
  const blob_kv::lib::GetRequest newKey{.key = afterExpansion.key};
  const auto newRead = reopened.table->batchGet(&newKey, 1, false, std::nullopt);
  ASSERT_TRUE(newRead.front().status.ok()) << newRead.front().status.message;
  EXPECT_EQ(newRead.front().data, std::vector<uint8_t>(data.begin(), data.begin() + afterExpansion.size));
  reopened.table.reset();
  ASSERT_EQ(folly::writeFileAtomicNoThrow(clusterPath.string(), config::tomlToString(originalCluster), {}), 0);
  const std::array<blob_kv::lib::DeleteRequest, 2> deletes{{{.key = "packed"}, {.key = "missing"}}};
  const auto removed = named.table->batchDelete(deletes.data(), deletes.size(), std::nullopt);
  ASSERT_EQ(removed.size(), deletes.size());
  for (const auto &result : removed) ASSERT_TRUE(result.status.ok()) << result.status.message;
  EXPECT_TRUE(removed[0].found);
  EXPECT_FALSE(removed[1].found);

  auto cluster = toml::parse_file(clusterPath.string());
  auto service = toml::parse_file(servicePath.string());
  const auto writeConfig = [](const Path &path, const auto &config) {
    return folly::writeFileAtomicNoThrow(path.string(), config::tomlToString(config), {});
  };
  const auto getStatus = [&] {
    return named.table->batchGet(gets.data(), gets.size(), true, std::nullopt).at(0).status.code;
  };
  service["blob_kv"].as_table()->insert_or_assign("max_batch_get_meta_count", 1);
  service["blob_kv"].as_table()->insert_or_assign("max_batch_get_bytes", 536870912);  // Below table max_value_size.
  ASSERT_EQ(writeConfig(servicePath, service), 0);
  ASSERT_TRUE(waitUntil([&] { return getStatus() == StatusCode::kInvalidArg; }));
  service["blob_kv"].as_table()->insert_or_assign("max_batch_get_meta_count", 4);
  service["blob_kv"].as_table()->insert_or_assign("max_batch_get_bytes", 1073741824);
  ASSERT_EQ(writeConfig(servicePath, service), 0);
  ASSERT_TRUE(waitUntil([&] { return getStatus() == 0; }));

  const auto checkUpdate = [&](const Path &path, const auto &candidate, std::string_view message, int32_t status) {
    std::string report;
    ASSERT_TRUE(folly::readFile(reportPath.c_str(), report));
    const auto offset = report.size();
    ASSERT_EQ(writeConfig(path, candidate), 0);
    // Observe an actual reload attempt instead of assuming a fixed sleep was enough.
    ASSERT_TRUE(waitUntil([&] {
      return folly::readFile(reportPath.c_str(), report) && report.find(message, offset) != std::string::npos;
    }));
    EXPECT_EQ(getStatus(), status);
  };
  auto rejected = service;
  rejected["blob_kv"].as_table()->insert_or_assign("max_batch_get_meta_count", 1);
  rejected["blob_kv"].as_table()->insert_or_assign("verify_read_crc", false);
  checkUpdate(servicePath, rejected, "Not support hot update: blob_kv.verify_read_crc", 0);
  rejected["blob_kv"].as_table()->erase("verify_read_crc");
  rejected.insert_or_assign("monitor", toml::table{{"reporters", toml::array{toml::table{{"type", "clickhouse"}}}}});
  checkUpdate(servicePath, rejected, "Monitor configuration requires restarting the process", 0);
  rejected.erase("monitor");
  rejected.insert_or_assign("cluster_config", "other-cluster.toml");
  checkUpdate(servicePath, rejected, "Not support hot update: cluster_config", 0);

  // A rejected service update must not stop reloads of the original cluster file.
  cluster["key_mgmtd"].as_table()->insert_or_assign("auto_refresh_interval", "11s");
  const auto clusterReloaded = fmt::format("config hot-reloaded successfully: {}", clusterPath);
  checkUpdate(clusterPath, cluster, clusterReloaded, 0);
  ASSERT_EQ(writeConfig(servicePath, service), 0);
  auto badCluster = cluster;
  badCluster["blob_kv"].as_table()->insert_or_assign("max_batch_get_meta_count", 1);
  checkUpdate(clusterPath, badCluster, "Invalid key: blob_kv.max_batch_get_meta_count", 0);

  // A rejected cluster update must not block or roll back a valid service update.
  service["blob_kv"].as_table()->insert_or_assign("max_batch_get_meta_count", 1);
  ASSERT_EQ(writeConfig(servicePath, service), 0);
  ASSERT_TRUE(waitUntil([&] { return getStatus() == StatusCode::kInvalidArg; }));
  checkUpdate(clusterPath, cluster, clusterReloaded, StatusCode::kInvalidArg);
  client.close();
  EXPECT_NO_THROW(client.close());
  EXPECT_THROW(client.openTable("sdk-table", std::nullopt), std::runtime_error);
  EXPECT_THROW(named.table->batchGet(gets.data(), gets.size(), true, std::nullopt), std::runtime_error);
}

std::filesystem::path maintenanceBinary(std::string_view name) {
  auto directory = std::filesystem::canonical("/proc/self/exe").parent_path();
  auto binary = directory / name;
  if (!std::filesystem::exists(binary)) binary = directory.parent_path() / "bin" / name;
  return binary;
}

// Runs a BlobKV command-line program; returns its exit status and stdout.
std::pair<int, std::string> runCli(std::string_view binary, const Path &servicePath, std::vector<std::string> args) {
  args.insert(args.begin(), {maintenanceBinary(binary).string(), "--config=" + servicePath.string()});
  folly::Subprocess cli(args, folly::Subprocess::Options().pipeStdout().parentDeathSignal(SIGKILL));
  auto output = cli.communicate();
  return {cli.wait().exitStatus(), std::move(output.first)};
}

void BlobKvLibE2ETest::checkTableLifecycle(const Path &servicePath) {
  blob_kv::lib::BlobKvLibClient client(servicePath.string());
  auto created = client.createTable("life-table", std::nullopt);
  ASSERT_TRUE(created.status.ok()) << created.status.message;
  const auto uuid = created.table->info().id;
  const auto id = Uuid::fromHexString(uuid);
  ASSERT_TRUE(id);
  const std::vector<uint8_t> data(4096, 'l');
  const blob_kv::lib::PutRequest put{.key = "key", .data = data.data(), .size = data.size()};
  const blob_kv::lib::GetRequest get{.key = "key"};
  const blob_kv::lib::DeleteRequest delReq{.key = "key"};
  ASSERT_TRUE(created.table->batchPut(&put, 1, true, std::nullopt).front().status.ok());

  // The CLI runs as its own process on the test cluster's IB network.
  auto service = toml::parse_file(servicePath.string());
  service.insert_or_assign("ib_devices", net::IBManager::instance().config().toToml());
  ASSERT_EQ(folly::writeFileAtomicNoThrow(servicePath.string(), config::tomlToString(service), {}), 0);

  const auto cli = [&](std::vector<std::string> args) {
    return runCli("blob_kv_maintenance", servicePath, std::move(args));
  };
  const auto expectRun = [&](std::string_view binary, std::vector<std::string> args, std::string_view expected) {
    auto [status, output] = runCli(binary, servicePath, args);
    EXPECT_EQ(status, EXIT_SUCCESS) << fmt::format("{}", fmt::join(args, " ")) << "\n" << output;
    EXPECT_NE(output.find(expected), std::string::npos) << fmt::format("{}", fmt::join(args, " ")) << "\n" << output;
  };
  const auto expectAction = [&](std::string_view action, bool execute, std::string_view expected) {
    std::vector<std::string> args{fmt::format("--action={}", action),
                                  "--table=life-table",
                                  "--expected_table_uuid=" + uuid};
    if (execute) args.push_back("--execute");
    expectRun("blob_kv_maintenance", std::move(args), expected);
  };
  const auto expectListed = [&](std::string_view state, std::string_view expected) {
    expectRun("blob_kv_tool", {"list-tables", fmt::format("--state={}", state)}, expected);
  };
  const auto putStatus = [&](std::string_view name) {
    auto opened = client.openTable(name, std::nullopt);
    return opened.status.ok() ? opened.table->batchPut(&put, 1, true, std::nullopt).front().status.code
                              : opened.status.code;
  };
  const auto getData = [&](std::string_view name) {
    auto opened = client.openTable(name, std::nullopt);
    return opened.status.ok() ? opened.table->batchGet(&get, 1, false, std::nullopt).front().data
                              : std::vector<uint8_t>{};
  };
  expectListed("active", "life-table\t" + uuid + "\tactive\t");

  // Mismatched lifecycle flags are rejected up front.
  EXPECT_NE(cli({"--expected_table_uuid=" + uuid}).first, EXIT_SUCCESS);
  EXPECT_NE(cli({"--action=delete-table", "--table=life-table"}).first, EXIT_SUCCESS);
  EXPECT_NE(
      cli({"--action=archive-table", "--retention=2h", "--table=life-table", "--expected_table_uuid=" + uuid}).first,
      EXIT_SUCCESS);

  // Archive: dry-run changes nothing; an archived table still reads and rejects writes with kReadOnlyMode.
  expectAction("archive-table", false, "state=active");
  EXPECT_EQ(putStatus("life-table"), 0);
  EXPECT_NE(cli({"--action=archive-table",
                 "--execute",
                 "--table=life-table",
                 "--expected_table_uuid=" + Uuid::random().toHexString()})
                .first,
            EXIT_SUCCESS);
  expectAction("archive-table", true, "state=archived");
  auto archivedHandle = client.openTable("life-table", std::nullopt);
  ASSERT_TRUE(archivedHandle.status.ok()) << archivedHandle.status.message;
  const auto takeSamples = [](auto &recorder, const monitor::TagSet &tag) {
    std::vector<monitor::Sample> samples;
    recorder.getRecoderWithTag(tag)->collect(samples);
    int64_t total = 0;
    for (const auto &sample : samples) {
      total += sample.number();
    }
    return total;
  };
  const auto readOnlyCode = StatusCode::toString(StatusCode::kReadOnlyMode);
  for (std::string_view api : {blob_kv::kPutApi, blob_kv::kDeleteApi}) {
    const auto tag = blob_kv::tableMetricTag(*id, api);
    takeSamples(blob_kv::num_ops, tag);
    takeSamples(blob_kv::num_failed_blobs, tag.newTagSet(monitor::TagKey::kStatusCode, readOnlyCode));
  }
  EXPECT_EQ(archivedHandle.table->batchPut(&put, 1, true, std::nullopt).front().status.code, StatusCode::kReadOnlyMode);
  EXPECT_EQ(archivedHandle.table->batchDelete(&delReq, 1, std::nullopt).front().status.code, StatusCode::kReadOnlyMode);
  for (std::string_view api : {blob_kv::kPutApi, blob_kv::kDeleteApi}) {
    const auto tag = blob_kv::tableMetricTag(*id, api);
    EXPECT_EQ(takeSamples(blob_kv::num_ops, tag), 1);
    EXPECT_EQ(takeSamples(blob_kv::num_failed_blobs, tag.newTagSet(monitor::TagKey::kStatusCode, readOnlyCode)), 1);
  }
  EXPECT_EQ(getData("life-table"), data);
  expectAction("unarchive-table", true, "state=active");
  EXPECT_EQ(putStatus("life-table"), 0);

  // Delete marks the table deleted in place (keeping the name reserved), blocks SDK open, and allows undelete.
  expectAction("delete-table", true, "state=deleted");
  EXPECT_EQ(client.openTable("life-table", std::nullopt).status.code, StorageClientCode::kChunkNotFound);
  EXPECT_EQ(client.createTable("life-table", std::nullopt).status.code, StorageClientCode::kChunkAlreadyExists);
  expectListed("deleted", "life-table\t" + uuid + "\tdeleted\t");
  expectRun("blob_kv_tool", {"describe-table", "--table=life-table"}, "state=deleted");
  expectRun("blob_kv_tool", {"list-events", "--table=life-table", "--limit=5"}, "\tdelete\tlife-table\t" + uuid);

  expectAction("undelete-table", true, "table=life-table uuid=" + uuid + " state=active");
  EXPECT_EQ(getData("life-table"), data);

  // Once marked purged after expiry, `blob_kv_tool` lists it as `purged` and CLI `undelete-table` is rejected.
  blob_kv::TableCatalog catalog(keys());
  catalog.TEST_setMinDeleteRetention(1_ms);
  ASSERT_OK(folly::coro::blockingWait(catalog.deleteTable("life-table", *id, 1_ms, {}, blob_kv::Deadline::infinite())));
  std::this_thread::sleep_for(std::chrono::milliseconds(5));
  ASSERT_OK(folly::coro::blockingWait(catalog.markPurged("life-table", *id, {}, blob_kv::Deadline::infinite())));
  expectListed("purged", "life-table\t" + uuid + "\tpurged\t");
  EXPECT_NE(cli({"--action=undelete-table", "--execute", "--table=life-table", "--expected_table_uuid=" + uuid}).first,
            EXIT_SUCCESS);
  EXPECT_EQ(client.openTable("life-table", std::nullopt).status.code, StorageClientCode::kChunkNotFound);
  auto cleaned = cleanupTable(*id);
  ASSERT_OK(cleaned);
  ASSERT_OK(folly::coro::blockingWait(catalog.removePurged(
      "life-table",
      *id,
      {.hddBlobsRemoved = cleaned->hddBlobsRemoved, .ssdRecordsRemoved = cleaned->ssdChunksRemoved},
      {},
      blob_kv::Deadline::infinite())));
  auto recreated = client.createTable("life-table", std::nullopt);
  ASSERT_TRUE(recreated.status.ok()) << recreated.status.message;
  EXPECT_NE(recreated.table->info().id, uuid);
  expectRun("blob_kv_tool", {"list-events", "--table_uuid=" + uuid}, "\tremove\tlife-table\t" + uuid);
  EXPECT_EQ(getData("life-table"), std::vector<uint8_t>{});
  client.close();
}

void BlobKvLibE2ETest::runClientScenario() {
  const auto clientName = fmt::format("blobkv-e2e-{}", Uuid::random().toHexString());
  folly::test::TemporaryFile clusterFile, serviceFile, reportFile;
  {
    std::ofstream out(clusterFile.path());
    ASSERT_TRUE(out);
    out << fmt::format(R"(
key_cluster_id = "{}"
[key_mgmtd]
mgmtd_server_addresses = ["{}"]
[blob_kv]
key_chain_table_id = {}
key_chain_table_version = 1
chunk_chain_table_id = {}
chunk_chain_table_version = 1
max_value_size = "1GB"
)",
                       clusterId(),
                       mgmtdAddress(),
                       kSsdTableId.toUnderType(),
                       kHddTableId.toUnderType());
  }
  {
    std::ofstream out(serviceFile.path());
    ASSERT_TRUE(out);
    out << fmt::format(R"(
cluster_config = "{}"
client_name = "{}"
log = "INFO:normal; normal=file:path={},async=false"
check_config_interval = "20ms"
[blob_kv]
chunk_buf_total = "64MB"
max_batch_put_bytes = 1073741824
max_batch_get_bytes = 1073741824
)",
                       clusterFile.path().filename().string(),
                       clientName,
                       reportFile.path().string());
  }
  if (GetParam() == SdkScenario::kTableLifecycle) {
    checkTableLifecycle(serviceFile.path());
    return;
  }
  if (GetParam() == SdkScenario::kMaintenanceService) {
    blob_kv::lib::BlobKvLibClient client(serviceFile.path().string());
    auto table = client.createTable("maintenance-service", std::nullopt);
    ASSERT_TRUE(table.status.ok()) << table.status.message;
    const std::vector<uint8_t> data(1024, 'm');
    const blob_kv::lib::PutRequest put{.key = "key", .data = data.data(), .size = data.size()};
    for (int i = 0; i < 2; ++i) {
      auto result = table.table->batchPut(&put, 1, true, std::nullopt);
      ASSERT_TRUE(result.front().status.ok()) << result.front().status.message;
    }
    blob_kv::TableCatalog catalog(keys());
    catalog.TEST_setMinDeleteRetention(1_ms);
    const auto makeDeleted = [&](std::string_view name, Duration retention) {
      auto created = client.createTable(name, std::nullopt);
      EXPECT_TRUE(created.status.ok()) << created.status.message;
      const auto id = *Uuid::fromHexString(created.table->info().id);
      EXPECT_TRUE(created.table->batchPut(&put, 1, true, std::nullopt).front().status.ok());
      created.table.reset();
      auto deleted =
          folly::coro::blockingWait(catalog.deleteTable(name, id, retention, {}, blob_kv::Deadline::infinite()));
      EXPECT_TRUE(deleted) << deleted.error().describe();
      return id;
    };
    const auto purgedId = makeDeleted("purged-by-service", 1_ms);
    const auto retainedId = makeDeleted("retained-deleted", 7_d);
    std::this_thread::sleep_for(std::chrono::milliseconds(5));

    auto service = toml::parse_file(serviceFile.path().string());
    // The standalone process must use the test cluster's IB network settings.
    service.insert_or_assign("ib_devices", net::IBManager::instance().config().toToml());
    service.insert_or_assign(
        "monitor",
        toml::table{{"collect_period", "100ms"}, {"reporters", toml::array{toml::table{{"type", "log"}}}}});
    service.insert_or_assign(
        "maintenance",
        toml::table{
            {"tables", toml::array{"absent-table", "maintenance-service", "purged-by-service", "retained-deleted"}},
            {"threads", 2},
            {"page_size", 1},
            {"pages_per_chain", 2},
            {"batch_timeout", "30s"},
            {"candidate", toml::table{{"interval", "1s"}, {"reclaim_sweep_interval", "1s"}}},
            {"compaction", toml::table{{"interval", "1s"}}},
            {"purge", toml::table{{"interval", "1s"}}},
            // An SDK-created table counts by the stats journal: calibrate it at once.
            {"stats", toml::table{{"first_scan_after", "0s"}}}});
    ASSERT_EQ(folly::writeFileAtomicNoThrow(serviceFile.path().string(), config::tomlToString(service), {}), 0);
    folly::Subprocess child(
        {maintenanceBinary("blob_kv_maintenance_service").string(), "--config=" + serviceFile.path().string()},
        folly::Subprocess::Options().parentDeathSignal(SIGKILL).killChildOnDestruction());
    std::string report;
    ASSERT_TRUE(waitUntil(
        [&] {
          return folly::readFile(reportFile.path().c_str(), report) &&
                 report.find("Stats table=maintenance-service") != std::string::npos &&
                 report.find("Compaction table=maintenance-service") != std::string::npos &&
                 report.find("Candidate table=maintenance-service work=pending") != std::string::npos &&
                 // A journaled table runs no Candidate checks; Reclaim takes full bitmaps only, and a leak
                 // sweep starts at once.
                 report.find("Candidate table=maintenance-service work=reclaim") != std::string::npos &&
                 report.find("LeakSweep table=maintenance-service") != std::string::npos &&
                 report.find("Purge table=purged-by-service") != std::string::npos &&
                 report.find("blobkv.maintenance.items:") != std::string::npos &&
                 report.find("blobkv.maintenance.pending_backlog:") != std::string::npos &&
                 report.find("blobkv.maintenance.step_latency:") != std::string::npos &&
                 report.find("blobkv.maintenance.cycle_latency:") != std::string::npos &&
                 report.find("blobkv.maintenance.leak_sweep:") != std::string::npos &&
                 report.find("blobkv.maintenance.last_progress_seconds:") != std::string::npos &&
                 report.find("blobkv.table_stats:") != std::string::npos;
        },
        std::chrono::seconds(30)))
        << report;
    child.sendSignal(SIGTERM);
    ASSERT_TRUE(waitUntil([&] { return child.poll().exited(); }, std::chrono::seconds(30)));
    EXPECT_EQ(child.returnCode().exitStatus(), EXIT_SUCCESS);
    EXPECT_EQ(report.find("Purge table=retained-deleted"), std::string::npos) << report;

    // Expired deleted table was physically wiped and removed from Catalog, freeing its name while keeping audit
    // history.
    ASSERT_ERROR(folly::coro::blockingWait(catalog.open("purged-by-service", {}, blob_kv::Deadline::infinite())),
                 StorageClientCode::kChunkNotFound);
    auto purgedEvents = folly::coro::blockingWait(
        catalog.events().list({.tableName = {}, .tableId = purgedId, .limit = 0, .concurrency = 4},
                              {},
                              blob_kv::Deadline::infinite()));
    ASSERT_OK(purgedEvents);
    ASSERT_GE(purgedEvents->size(), 4u);
    EXPECT_EQ(purgedEvents->front().kind, blob_kv::TableEventKind::kRemove);
    EXPECT_NE(purgedEvents->front().detail.find("hdd_blobs_removed=1"), std::string::npos);
    auto purgedLeft = cleanupTable(purgedId);
    ASSERT_OK(purgedLeft);
    EXPECT_EQ(purgedLeft->hddBlobsScanned + purgedLeft->ssdChunksRemoved, 0u);
    auto recreated = client.createTable("purged-by-service", std::nullopt);
    ASSERT_TRUE(recreated.status.ok()) << recreated.status.message;
    EXPECT_NE(recreated.table->info().id, purgedId.toHexString());

    // Unexpired deleted table stayed deleted with its data intact and can still be undeleted.
    auto stillDeleted = folly::coro::blockingWait(catalog.open("retained-deleted", {}, blob_kv::Deadline::infinite()));
    ASSERT_OK(stillDeleted);
    EXPECT_EQ(stillDeleted->lifecycle.state, blob_kv::TableState::kDeleted);
    ASSERT_OK(
        folly::coro::blockingWait(catalog.undelete("retained-deleted", retainedId, {}, blob_kv::Deadline::infinite())));
    auto restoredHandle = client.openTable("retained-deleted", std::nullopt);
    ASSERT_TRUE(restoredHandle.status.ok()) << restoredHandle.status.message;
    const blob_kv::lib::GetRequest get{.key = put.key};
    EXPECT_EQ(restoredHandle.table->batchGet(&get, 1, false, std::nullopt).front().data, data);
    EXPECT_EQ(table.table->batchGet(&get, 1, false, std::nullopt).front().data, data);
    return;
  }
  if (GetParam() == SdkScenario::kRequestsAndReload) {
    checkRequestsAndReload(clusterFile.path(), serviceFile.path(), reportFile.path(), clientName);
    ASSERT_FALSE(HasFatalFailure());
  }

  const bool monitorFailure = GetParam() == SdkScenario::kMonitorStartFailure;
  monitor::Monitor::Config monitorConfig;
  monitorConfig.set_collect_period(20_ms);
  monitorConfig.set_reporters_length(1);
  monitorConfig.reporters(0).set_type("log");
  if (monitorFailure) {
    monitorConfig.reporters(0).set_type("clickhouse");
    monitorConfig.reporters(0).clickhouse().set_port("invalid");
  } else if (GetParam() == SdkScenario::kHostMonitor) {
    static const folly::Indestructible<monitor::Monitor::Config> hostConfig(monitorConfig.clone());
    ASSERT_OK(monitor::Monitor::start(*hostConfig));
  }
  auto service = toml::parse_file(serviceFile.path().string());
  const auto writeMonitorConfig = [&] {
    service.insert_or_assign("monitor", monitorConfig.toToml());
    return folly::writeFileAtomicNoThrow(serviceFile.path().string(), config::tomlToString(service), {});
  };
  ASSERT_EQ(writeMonitorConfig(), 0);
  auto first = std::make_unique<blob_kv::lib::BlobKvLibClient>(serviceFile.path().string());
  constexpr std::string_view kStartupFailure = "BlobKvLib: Monitor start failed:";
  std::string report;
  if (monitorFailure) {
    ASSERT_TRUE(folly::readFile(reportFile.path().c_str(), report));
    ASSERT_NE(report.find(kStartupFailure), std::string::npos);
    // Clear the failed-start flag: an unintended retry would append a collector.
    monitor::Monitor::stop();
  }
  monitorConfig.set_collect_period(40_ms);
  monitorConfig.reporters(0).set_type("log");
  ASSERT_EQ(writeMonitorConfig(), 0);
  blob_kv::lib::BlobKvLibClient second(serviceFile.path().string());
  EXPECT_EQ(monitor::Monitor::getDefaultInstance().getCollectorCount(), 1);
  first.reset();  // Monitor must not borrow the first client's config.
  EXPECT_TRUE(net::IBManager::initialized());
  auto table = second.createTable("monitor-table", std::nullopt);
  ASSERT_TRUE(table.status.ok()) << table.status.message;
  ASSERT_TRUE(table.table);
  const blob_kv::lib::GetRequest get{.key = "missing"};
  ASSERT_TRUE(table.table->batchGet(&get, 1, true, std::nullopt).at(0).status.ok());
  second.close();
  EXPECT_TRUE(net::IBManager::initialized());  // The cluster owns this IB runtime.
  if (monitorFailure) {
    ASSERT_TRUE(folly::readFile(reportFile.path().c_str(), report));
    EXPECT_EQ(report.find(kStartupFailure), report.rfind(kStartupFailure));
  } else {
    monitor::CountRecorder probe("blobkv.sdk_monitor_test", true);
    constexpr int64_t kProbeValue = 137;
    probe.addSample(kProbeValue);  // Reporting continues after both clients close.
    ASSERT_TRUE(waitUntil([&] {
      return folly::readFile(reportFile.path().c_str(), report) &&
             report.find(fmt::format("blobkv.sdk_monitor_test: {}", kProbeValue)) != std::string::npos;
    }));
    EXPECT_NE(report.find("blobkv.num_ops:"), std::string::npos);
  }
  EXPECT_NE(report.find("Monitor configuration differs from the first SDK client"), std::string::npos);
}

TEST_P(BlobKvLibE2ETest, ClientLifecycle) {
  // Process isolation is required for global SDK/host Monitor initialization.
  ::testing::FLAGS_gtest_death_test_style = "threadsafe";
  ASSERT_EXIT(
      {
        startCluster();
        if (!HasFatalFailure()) runClientScenario();
        stopCluster();
        // std::exit bypasses TestMain's runtime cleanup.
        net::IBManager::stop();
        memory::shutdown();
        kv::fdb::FDBNetworkGuard::stop();
        std::exit(::testing::Test::HasFailure() ? EXIT_FAILURE : EXIT_SUCCESS);
      },
      ::testing::ExitedWithCode(EXIT_SUCCESS),
      "");
}

INSTANTIATE_TEST_SUITE_P(ConfigFiles,
                         BlobKvLibE2ETest,
                         ::testing::Values(SdkScenario::kRequestsAndReload,
                                           SdkScenario::kHostMonitor,
                                           SdkScenario::kMonitorStartFailure,
                                           SdkScenario::kMaintenanceService,
                                           SdkScenario::kTableLifecycle));

}  // namespace
}  // namespace hf3fs::testing
