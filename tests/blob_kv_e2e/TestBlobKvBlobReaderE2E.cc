#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fmt/core.h>
#include <folly/FileUtil.h>
#include <folly/ScopeGuard.h>
#include <folly/experimental/TestUtil.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <fstream>
#include <gtest/gtest.h>
#include <limits>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "client/blob_kv/BlobReader.h"
#include "client/blob_kv/TableCatalog.h"
#include "client/blob_kv/lib/BlobKvLib.h"
#include "common/net/ib/IBDevice.h"
#include "common/utils/Crc32c.h"
#include "common/utils/Uuid.h"
#include "tests/blob_kv_e2e/BlobKvE2EFixture.h"

namespace hf3fs::testing {
namespace {

using namespace std::chrono_literals;

bool waitUntil(auto &&predicate, std::chrono::seconds timeout = std::chrono::seconds(5)) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  do {
    if (predicate()) {
      return true;
    }
    std::this_thread::sleep_for(10ms);
  } while (std::chrono::steady_clock::now() < deadline);
  return false;
}

class BlobKvBlobReaderE2ETest : public BlobKvE2EFixture {
 protected:
  struct ConfigFiles {
    folly::test::TemporaryFile clusterFile;
    folly::test::TemporaryFile serviceFile;
  };

  ConfigFiles makeSdkConfig(uint64_t maxBatchGetBytes = 1073741824ULL, bool includeIbDevices = false) {
    ConfigFiles cfg;
    std::ofstream(cfg.clusterFile.path()) << fmt::format(
        "key_cluster_id = \"{}\"\n[key_mgmtd]\nmgmtd_server_addresses = [\"{}\"]\n"
        "[blob_kv]\nkey_chain_table_id = {}\nkey_chain_table_version = 1\n"
        "chunk_chain_table_id = {}\nchunk_chain_table_version = 1\nmax_value_size = \"1GB\"\n",
        clusterId(),
        mgmtdAddress(),
        kSsdTableId.toUnderType(),
        kHddTableId.toUnderType());
    auto serviceToml = toml::parse(fmt::format(
        "cluster_config = \"{}\"\nclient_name = \"blobkv-reader-e2e\"\ncheck_config_interval = \"20ms\"\n"
        "[blob_kv]\nchunk_buf_total = \"64MB\"\nmax_batch_put_bytes = 1073741824\nmax_batch_get_bytes = {}\n",
        cfg.clusterFile.path().filename().string(),
        maxBatchGetBytes));
    if (includeIbDevices) {
      serviceToml.insert_or_assign("ib_devices", net::IBManager::instance().config().toToml());
    }
    EXPECT_EQ(folly::writeFileAtomicNoThrow(cfg.serviceFile.path().string(), config::tomlToString(serviceToml), {}), 0);
    return cfg;
  }

  template <typename Fn>
  void withTable(std::string_view prefix, Fn &&fn, uint64_t maxBatchGetBytes = 1073741824ULL) {
    auto cfg = makeSdkConfig(maxBatchGetBytes);
    blob_kv::lib::BlobKvLibClient client(cfg.serviceFile.path().string());
    const std::string tableName = fmt::format("{}-{}", prefix, Uuid::random().toHexString());
    auto created = client.createTable(tableName, std::nullopt);
    ASSERT_TRUE(created.status.ok() && created.table.has_value()) << created.status.message;
    auto table = *created.table;
    const auto tableUuid = *Uuid::fromHexString(table.info().id);
    SCOPE_EXIT {
      client.close();
      EXPECT_TRUE(cleanupTable(tableUuid).hasValue());
      blob_kv::TableCatalog catalog(keys());
      EXPECT_TRUE(folly::coro::blockingWait(catalog.remove(tableName, tableUuid, {}, blob_kv::Deadline::infinite()))
                      .hasValue());
    };
    fn(client, table, tableUuid, cfg);
  }

  static std::vector<uint8_t> makePattern(size_t size, uint8_t seed) {
    std::vector<uint8_t> buf(size);
    for (size_t i = 0; i < size; ++i) {
      buf[i] = static_cast<uint8_t>((i * 29U + seed) & 0xFFU);
    }
    return buf;
  }

  static void putOne(blob_kv::lib::Table &table,
                     std::string_view key,
                     std::span<const uint8_t> data,
                     std::map<std::string, std::string> tags = {}) {
    const blob_kv::lib::PutRequest req{.key = std::string(key),
                                       .data = data.data(),
                                       .size = data.size(),
                                       .tags = std::move(tags)};
    auto res = table.batchPut(&req, 1, true, std::nullopt);
    ASSERT_TRUE(res.size() == 1 && res[0].status.ok()) << res[0].status.message;
  }

  static blob_kv::lib::BlobReader openReader(blob_kv::lib::Table &table, std::string_view key) {
    auto res = table.openBlob(key, std::nullopt);
    EXPECT_TRUE(res.status.ok() && res.reader.has_value()) << res.status.message;
    return std::move(*res.reader);
  }

  std::pair<blob_kv::KeyRecord, storage::ETag> readKeyRecord(const Uuid &tableUuid, std::string_view key) {
    const auto metaId = blob_kv::makeMetaChunkId(tableUuid, key);
    auto raw = folly::coro::blockingWait(keys().batchRead(tableUuid, {&metaId, 1}, {}, blob_kv::Deadline::infinite()));
    EXPECT_TRUE(raw.hasValue() && raw->size() == 1 && raw->front().found);
    auto decoded = blob_kv::decodeKeyRecord(
        std::string_view(reinterpret_cast<const char *>(raw->front().data.data()), raw->front().data.size()),
        bkvConfig_);
    EXPECT_TRUE(decoded.hasValue());
    return {std::move(decoded->record), std::move(raw->front().etag)};
  }

  void writeKeyRecord(const Uuid &tableUuid,
                      std::string_view key,
                      const blob_kv::KeyRecord &record,
                      storage::ETag expectedTag = {}) {
    const auto bytes = serde::serialize(record);
    blob_kv::KeyStore::WriteOp op{.chunkId = blob_kv::makeMetaChunkId(tableUuid, key),
                                  .data = {reinterpret_cast<const uint8_t *>(bytes.data()), bytes.size()},
                                  .expectedTag = std::move(expectedTag)};
    ASSERT_OK(folly::coro::blockingWait(keys().batchWrite(tableUuid, {&op, 1}, {}, blob_kv::Deadline::infinite())));
    ASSERT_TRUE(op.result.isOK()) << op.result.describe();
  }

  static void removeBlobs(const Uuid &tableUuid, const blob_kv::KeyRecord &meta) {
    auto routing = fsClient_->mgmtd_client()->getRoutingInfo();
    const auto *route = blob_kv::ChunkStore::findHistoricalChainTable(
        routing->raw().get(),
        flat::ChainTableId(static_cast<uint32_t>(meta.chunkChainTableId)),
        flat::ChainTableVersion(static_cast<uint32_t>(meta.chunkChainTableVersion)));
    ASSERT_NE(route, nullptr);
    auto started = startChunkStore();
    ASSERT_OK(started);
    std::vector<blob_kv::ChunkStore::RemoveOp> removes;
    for (const auto &loc : meta.locations) {
      auto blobId = blob_kv::makeBlobId(tableUuid, *blob_kv::uuidFromLocation(loc));
      const auto chainId =
          route->chains[(*started)->chainMapper()->mapToIndex(tableUuid, blobId, route->chains.size())];
      removes.push_back({.chunkId = std::move(blobId), .chainId = chainId});
    }
    ASSERT_OK(
        folly::coro::blockingWait((*started)->batchRemove(tableUuid, removes, {}, blob_kv::Deadline::infinite())));
    for (const auto &op : removes) {
      ASSERT_TRUE(op.result.isOK()) << op.result.describe();
    }
  }
};

TEST_F(BlobKvBlobReaderE2ETest, PackedMultipartZeroAndMissing) {
  withTable("reader-basic", [&](auto &client, auto &table, const Uuid &, const ConfigFiles &) {
    const auto packedData = makePattern(12345, 0x11);
    const auto multipartSize = static_cast<size_t>(bkvConfig_.chunkDataCapacity()) * 2 + 12345;
    const auto multipartData = makePattern(multipartSize, 0x37);
    putOne(table, "packed", packedData, {{"k", "p"}});
    putOne(table, "multipart", multipartData, {{"k", "m"}});
    putOne(table, "empty", {}, {{"k", "e"}});

    auto missing = table.openBlob("missing", std::nullopt);
    EXPECT_TRUE(missing.status.ok() && !missing.reader.has_value());

    auto emptyReader = openReader(table, "empty");
    EXPECT_EQ(emptyReader.size(), 0u);
    EXPECT_EQ(emptyReader.remaining(), 0u);
    EXPECT_EQ(emptyReader.crc32c(), 0u);
    EXPECT_EQ(emptyReader.tags(), (std::map<std::string, std::string>{{"k", "e"}}));
    std::vector<uint8_t> smallBuf(16);
    EXPECT_EQ(emptyReader.readNext(smallBuf.data(), smallBuf.size(), std::nullopt).bytesRead, 0u);
    EXPECT_TRUE(emptyReader.readRanges(nullptr, 0, std::nullopt).ok());
    EXPECT_EQ(emptyReader.readRanges(nullptr, 1, std::nullopt).code, StatusCode::kInvalidArg);
    const blob_kv::lib::BlobReadRange emptyAtEnd{.offset = 0, .dst = nullptr, .size = 0};
    EXPECT_TRUE(emptyReader.readRanges(&emptyAtEnd, 1, std::nullopt).ok());
    const blob_kv::lib::BlobReadRange emptyOob{.offset = 1, .dst = nullptr, .size = 0};
    EXPECT_EQ(emptyReader.readRanges(&emptyOob, 1, std::nullopt).code, StatusCode::kInvalidArg);
    const blob_kv::lib::BlobReadRange nullDst{.offset = 0, .dst = nullptr, .size = 4};
    EXPECT_EQ(emptyReader.readRanges(&nullDst, 1, std::nullopt).code, StatusCode::kInvalidArg);

    auto packedReader = openReader(table, "packed");
    std::vector<uint8_t> packedFooter(64);
    const blob_kv::lib::BlobReadRange packedFooterReq{.offset = packedData.size() - 64,
                                                      .dst = packedFooter.data(),
                                                      .size = packedFooter.size()};
    ASSERT_TRUE(packedReader.readRanges(&packedFooterReq, 1, std::nullopt).ok());
    EXPECT_EQ(packedFooter, std::vector<uint8_t>(packedData.end() - 64, packedData.end()));

    std::vector<uint8_t> pOut0(512), pOut1(600), pOut2(128);
    const blob_kv::lib::BlobReadRange packedRanges[] = {
        {.offset = 700, .dst = pOut0.data(), .size = pOut0.size()},
        {.offset = 100, .dst = pOut1.data(), .size = pOut1.size()},
        {.offset = packedData.size() - 128, .dst = pOut2.data(), .size = pOut2.size()},
    };
    ASSERT_TRUE(packedReader.readRanges(packedRanges, std::size(packedRanges), std::nullopt).ok());
    EXPECT_EQ(pOut0, std::vector<uint8_t>(packedData.begin() + 700, packedData.begin() + 1212));
    EXPECT_EQ(pOut1, std::vector<uint8_t>(packedData.begin() + 100, packedData.begin() + 700));
    EXPECT_EQ(pOut2, std::vector<uint8_t>(packedData.end() - 128, packedData.end()));
    EXPECT_EQ(packedReader.remaining(), packedData.size());

    auto reader = openReader(table, "multipart");
    EXPECT_EQ(reader.size(), multipartSize);
    EXPECT_EQ(reader.remaining(), multipartSize);
    EXPECT_EQ(reader.crc32c(), crc32c::checksum(multipartData.data(), multipartData.size()));

    // Sequential read in unaligned 7777-byte steps across multipart chunk boundaries,
    // interleaved mid-way with stateless Parquet-style tail + multi-range reads.
    std::vector<uint8_t> reassembled;
    reassembled.reserve(multipartSize);
    std::vector<uint8_t> stepBuf(7777);
    while (reassembled.size() < multipartSize / 2) {
      auto res = reader.readNext(stepBuf.data(), stepBuf.size(), std::nullopt);
      ASSERT_TRUE(res.status.ok()) << res.status.message;
      ASSERT_GT(res.bytesRead, 0u);
      reassembled.insert(reassembled.end(), stepBuf.begin(), stepBuf.begin() + res.bytesRead);
    }

    const uint64_t expectedRemaining = multipartSize - reassembled.size();
    EXPECT_EQ(reader.remaining(), expectedRemaining);

    std::vector<uint8_t> mFooter(64);
    const blob_kv::lib::BlobReadRange mFooterReq{.offset = multipartSize - 64,
                                                 .dst = mFooter.data(),
                                                 .size = mFooter.size()};
    ASSERT_TRUE(reader.readRanges(&mFooterReq, 1, std::nullopt).ok());
    EXPECT_EQ(mFooter, std::vector<uint8_t>(multipartData.end() - 64, multipartData.end()));

    const uint64_t chunkCap = bkvConfig_.chunkDataCapacity();
    std::vector<uint8_t> mOut0(512), mOut1(512), mOut2(1024), mOut3(256);
    const blob_kv::lib::BlobReadRange mRanges[] = {
        {.offset = 512, .dst = mOut0.data(), .size = mOut0.size()},
        {.offset = 0, .dst = mOut1.data(), .size = mOut1.size()},
        {.offset = chunkCap - 300, .dst = mOut2.data(), .size = mOut2.size()},
        {.offset = multipartSize - 256, .dst = mOut3.data(), .size = mOut3.size()},
    };
    ASSERT_TRUE(reader.readRanges(mRanges, std::size(mRanges), std::nullopt).ok());
    EXPECT_EQ(mOut0, std::vector<uint8_t>(multipartData.begin() + 512, multipartData.begin() + 1024));
    EXPECT_EQ(mOut1, std::vector<uint8_t>(multipartData.begin(), multipartData.begin() + 512));
    EXPECT_EQ(mOut2,
              std::vector<uint8_t>(multipartData.begin() + (chunkCap - 300),
                                   multipartData.begin() + (chunkCap - 300 + 1024)));
    EXPECT_EQ(mOut3, std::vector<uint8_t>(multipartData.end() - 256, multipartData.end()));
    EXPECT_EQ(reader.remaining(), expectedRemaining);

    while (true) {
      auto res = reader.readNext(stepBuf.data(), stepBuf.size(), std::nullopt);
      ASSERT_TRUE(res.status.ok()) << res.status.message;
      if (res.bytesRead == 0) {
        break;
      }
      reassembled.insert(reassembled.end(), stepBuf.begin(), stepBuf.begin() + res.bytesRead);
    }
    EXPECT_EQ(reassembled, multipartData);
    EXPECT_EQ(reader.remaining(), 0u);
    EXPECT_EQ(reader.readNext(stepBuf.data(), stepBuf.size(), std::nullopt).bytesRead, 0u);

    client.close();
    EXPECT_THROW(table.openBlob("packed", std::nullopt), std::runtime_error);
    EXPECT_THROW(reader.readNext(stepBuf.data(), stepBuf.size(), std::nullopt), std::runtime_error);
    EXPECT_THROW(reader.readRanges(&mFooterReq, 1, std::nullopt), std::runtime_error);
  });
}

TEST_F(BlobKvBlobReaderE2ETest, SequentialCrcAndHotReloadStep) {
  withTable("reader-crc", [&](auto &, auto &table, const Uuid &tableUuid, const ConfigFiles &cfg) {
    const auto payload = makePattern(8192, 0x5A);
    putOne(table, "corrupt-crc", payload);
    putOne(table, "other-payload", makePattern(8192, 0xA5));

    auto [corruptMeta, corruptEtag] = readKeyRecord(tableUuid, "corrupt-crc");
    auto [otherMeta, otherEtag] = readKeyRecord(tableUuid, "other-payload");
    corruptMeta.locations = otherMeta.locations;
    writeKeyRecord(tableUuid, "corrupt-crc", corruptMeta);

    auto reader = openReader(table, "corrupt-crc");
    std::vector<uint8_t> halfBuf(4096);
    ASSERT_TRUE(reader.readNext(halfBuf.data(), halfBuf.size(), std::nullopt).status.ok());
    EXPECT_EQ(reader.readNext(halfBuf.data(), halfBuf.size(), std::nullopt).status.code, StatusCode::kDataCorruption);
    EXPECT_EQ(reader.remaining(), 4096u);

    // Hot-reload max_batch_get_bytes below read size (256 KiB < 2 MiB) and confirm internal stepping succeeds.
    const auto bigPayload = makePattern(2ULL << 20, 0x73);
    putOne(table, "big-slice", bigPayload);
    auto service = toml::parse_file(cfg.serviceFile.path().string());
    service["blob_kv"].as_table()->insert_or_assign("max_batch_get_bytes", static_cast<int64_t>(256ULL << 10));
    ASSERT_EQ(folly::writeFileAtomicNoThrow(cfg.serviceFile.path().string(), config::tomlToString(service), {}), 0);
    const blob_kv::lib::GetRequest getReq{.key = "big-slice"};
    ASSERT_TRUE(waitUntil([&] {
      return table.batchGet(&getReq, 1, false, std::nullopt).front().status.code == StatusCode::kInvalidArg;
    }));
    auto bigReader = openReader(table, "big-slice");
    std::vector<uint8_t> bigOut(bigPayload.size());
    ASSERT_EQ(bigReader.readNext(bigOut.data(), bigOut.size(), std::nullopt).bytesRead, bigPayload.size());
    EXPECT_EQ(bigOut, bigPayload);

    std::vector<uint8_t> singleBigRange(600ULL << 10);
    const blob_kv::lib::BlobReadRange bigRangeReq{.offset = 1234,
                                                  .dst = singleBigRange.data(),
                                                  .size = singleBigRange.size()};
    auto bigRangeStatus = bigReader.readRanges(&bigRangeReq, 1, std::nullopt);
    ASSERT_TRUE(bigRangeStatus.ok()) << bigRangeStatus.message;
    EXPECT_EQ(singleBigRange,
              std::vector<uint8_t>(bigPayload.begin() + 1234, bigPayload.begin() + 1234 + singleBigRange.size()));

    std::vector<uint8_t> r0(100ULL << 10), r1(100ULL << 10), r2(100ULL << 10), r3(50ULL << 10);
    const blob_kv::lib::BlobReadRange multiBigRanges[] = {
        {.offset = 100ULL << 10, .dst = r0.data(), .size = r0.size()},
        {.offset = 0, .dst = r1.data(), .size = r1.size()},
        {.offset = 512ULL << 10, .dst = r2.data(), .size = r2.size()},
        {.offset = bigPayload.size() - r3.size(), .dst = r3.data(), .size = r3.size()},
    };
    auto multiBigStatus = bigReader.readRanges(multiBigRanges, std::size(multiBigRanges), std::nullopt);
    ASSERT_TRUE(multiBigStatus.ok()) << multiBigStatus.message;
    EXPECT_EQ(r0, std::vector<uint8_t>(bigPayload.begin() + (100ULL << 10), bigPayload.begin() + (200ULL << 10)));
    EXPECT_EQ(r1, std::vector<uint8_t>(bigPayload.begin(), bigPayload.begin() + r1.size()));
    EXPECT_EQ(r2, std::vector<uint8_t>(bigPayload.begin() + (512ULL << 10), bigPayload.begin() + (612ULL << 10)));
    EXPECT_EQ(r3, std::vector<uint8_t>(bigPayload.end() - r3.size(), bigPayload.end()));

    // Step 1 succeeds (256 KiB from intact chunk 0), then step 2 fails on missing chunk 1.
    const auto multiStepPayload = makePattern(bkvConfig_.chunkDataCapacity() + 4096, 0x3D);
    putOne(table, "multi-step-fail", multiStepPayload);
    auto stepFailReader = openReader(table, "multi-step-fail");
    auto [multiStepMeta, multiStepEtag] = readKeyRecord(tableUuid, "multi-step-fail");
    ASSERT_EQ(multiStepMeta.locations.size(), 2u);
    blob_kv::KeyRecord onlyChunk1 = multiStepMeta;
    onlyChunk1.locations = {multiStepMeta.locations[1]};
    removeBlobs(tableUuid, onlyChunk1);

    std::vector<uint8_t> step0Buf(256ULL << 10);
    std::vector<uint8_t> step1Buf(4096);
    const blob_kv::lib::BlobReadRange stepFailRanges[] = {
        {.offset = 0, .dst = step0Buf.data(), .size = step0Buf.size()},
        {.offset = bkvConfig_.chunkDataCapacity(), .dst = step1Buf.data(), .size = step1Buf.size()},
    };
    EXPECT_EQ(stepFailReader.readRanges(stepFailRanges, std::size(stepFailRanges), std::nullopt).code,
              StatusCode::kDataCorruption);
  });
}

TEST_F(BlobKvBlobReaderE2ETest, ReadRangesValidationZeroRpcs) {
  const auto payload = makePattern(4096, 0x4C);
  const blob_kv::PutReq putReq{.key = "val-key", .data = payload.data(), .size = payload.size(), .tags = {}};
  auto putRes = folly::coro::blockingWait(bkvClient_->batchPut(table_, {&putReq, 1}, true, std::nullopt, bkvConfig_));
  ASSERT_EQ(putRes.size(), 1u);
  ASSERT_OK(putRes[0]);

  auto opened = folly::coro::blockingWait(bkvClient_->openBlob(table_, "val-key", std::nullopt, bkvConfig_));
  ASSERT_TRUE(opened.hasValue() && opened->has_value());
  auto reader = std::move(**opened);

  std::atomic<int> ssdReadCount{0}, hddReadCount{0};
  keys().TEST_setBeforeBatchRead([&](std::span<const blob_kv::ChunkId>) { ++ssdReadCount; });
  bkvClient_->TEST_setBeforeGetHddRead([&] { ++hddReadCount; });
  SCOPE_EXIT {
    keys().TEST_setBeforeBatchRead({});
    bkvClient_->TEST_setBeforeGetHddRead({});
  };

  auto runRanges = [&](std::span<const blob_kv::BlobReadRange> ranges) {
    return folly::coro::blockingWait(reader.readRanges(ranges, std::nullopt));
  };

  std::vector<uint8_t> oneByte(1), tenBytes(10), shared(16);
  const blob_kv::BlobReadRange offsetPastEnd{.offset = payload.size() + 1,
                                             .dst = oneByte.data(),
                                             .size = oneByte.size()};
  EXPECT_EQ(runRanges({&offsetPastEnd, 1}).error().code(), StatusCode::kInvalidArg);

  const blob_kv::BlobReadRange lenPastEnd{.offset = payload.size() - 4,
                                          .dst = tenBytes.data(),
                                          .size = tenBytes.size()};
  EXPECT_EQ(runRanges({&lenPastEnd, 1}).error().code(), StatusCode::kInvalidArg);

  const blob_kv::BlobReadRange emptyPastEnd{.offset = payload.size() + 1, .dst = nullptr, .size = 0};
  EXPECT_EQ(runRanges({&emptyPastEnd, 1}).error().code(), StatusCode::kInvalidArg);

  const blob_kv::BlobReadRange overflowRange{.offset = std::numeric_limits<uint64_t>::max() - 2,
                                             .dst = tenBytes.data(),
                                             .size = tenBytes.size()};
  EXPECT_EQ(runRanges({&overflowRange, 1}).error().code(), StatusCode::kInvalidArg);

  const blob_kv::BlobReadRange nullDataRange{.offset = 0, .dst = nullptr, .size = 4};
  EXPECT_EQ(runRanges({&nullDataRange, 1}).error().code(), StatusCode::kInvalidArg);

  std::vector<uint8_t> srcDst0(10), srcDst1(10);
  const blob_kv::BlobReadRange overlappingSrcOrdered[] = {
      {.offset = 10, .dst = srcDst0.data(), .size = 10},
      {.offset = 19, .dst = srcDst1.data(), .size = 10},
  };
  EXPECT_EQ(runRanges(overlappingSrcOrdered).error().code(), StatusCode::kInvalidArg);

  const blob_kv::BlobReadRange overlappingSrcUnordered[] = {
      {.offset = 50, .dst = srcDst0.data(), .size = 10},
      {.offset = 45, .dst = srcDst1.data(), .size = 10},
  };
  EXPECT_EQ(runRanges(overlappingSrcUnordered).error().code(), StatusCode::kInvalidArg);

  const blob_kv::BlobReadRange overlappingDst[] = {
      {.offset = 0, .dst = shared.data(), .size = 10},
      {.offset = 100, .dst = shared.data() + 9, .size = 7},
  };
  EXPECT_EQ(runRanges(overlappingDst).error().code(), StatusCode::kInvalidArg);

  EXPECT_EQ(ssdReadCount.load(), 0);
  EXPECT_EQ(hddReadCount.load(), 0);

  const blob_kv::BlobReadRange emptyAtEnd{.offset = payload.size(), .dst = nullptr, .size = 0};
  ASSERT_OK(runRanges({&emptyAtEnd, 1}));
  ASSERT_OK(runRanges({}));
  EXPECT_EQ(ssdReadCount.load(), 0);
  EXPECT_EQ(hddReadCount.load(), 0);

  const blob_kv::BlobReadRange adjacentSrcAndDst[] = {
      {.offset = 16, .dst = shared.data(), .size = 10},
      {.offset = 10, .dst = shared.data() + 10, .size = 6},
      {.offset = 10, .dst = nullptr, .size = 0},
  };
  ASSERT_OK(runRanges(adjacentSrcAndDst));
  EXPECT_EQ(std::vector<uint8_t>(shared.begin(), shared.begin() + 10),
            std::vector<uint8_t>(payload.begin() + 16, payload.begin() + 26));
  EXPECT_EQ(std::vector<uint8_t>(shared.begin() + 10, shared.end()),
            std::vector<uint8_t>(payload.begin() + 10, payload.begin() + 16));
}

TEST_F(BlobKvBlobReaderE2ETest, ReadEpochStateMachineDeterministic) {
  std::atomic<int64_t> fakeSeconds{1000};
  auto putAsync = [&](std::string_view key, std::span<const uint8_t> data) {
    const blob_kv::PutReq req{.key = std::string(key), .data = data.data(), .size = data.size(), .tags = {}};
    auto res = folly::coro::blockingWait(bkvClient_->batchPut(table_, {&req, 1}, true, std::nullopt, bkvConfig_));
    ASSERT_EQ(res.size(), 1u);
    ASSERT_OK(res[0]);
  };
  auto openWithClock = [&](std::string_view key) {
    auto opened = folly::coro::blockingWait(bkvClient_->openBlob(table_, key, std::nullopt, bkvConfig_));
    EXPECT_TRUE(opened.hasValue() && opened->has_value());
    auto reader = std::move(**opened);
    reader.TEST_setClock(
        [&] { return std::chrono::steady_clock::time_point(std::chrono::seconds(fakeSeconds.load())); });
    return reader;
  };
  auto readNextSync = [](blob_kv::BlobReader &reader, std::span<uint8_t> dst) {
    return folly::coro::blockingWait(reader.readNext(dst, std::nullopt));
  };
  auto readRangesSync = [](blob_kv::BlobReader &reader, std::span<const blob_kv::BlobReadRange> ranges) {
    return folly::coro::blockingWait(reader.readRanges(ranges, std::nullopt));
  };

  // (a) Unchanged key renews indefinitely across >5m steps.
  const auto stableData = makePattern(4096, 0x21);
  putAsync("stable", stableData);
  auto stableReader = openWithClock("stable");
  std::vector<uint8_t> buf(64);
  for (int step = 0; step < 4; ++step) {
    fakeSeconds += 360;
    auto res = readNextSync(stableReader, buf);
    ASSERT_TRUE(res.hasValue() && *res == 64u);
    EXPECT_EQ(buf, std::vector<uint8_t>(stableData.begin() + step * 64, stableData.begin() + (step + 1) * 64));
  }

  // (b) Single-chunk Compaction relocation updates locations transparently.
  const auto compactData = makePattern(4096, 0x42);
  putAsync("compact-key", compactData);
  fakeSeconds = 2000;
  auto compactReader = openWithClock("compact-key");
  auto compactRangesReader = openWithClock("compact-key");
  auto [origMeta, origEtag] = readKeyRecord(table_, "compact-key");
  putAsync("compact-helper", compactData);
  auto [helperMeta, helperEtag] = readKeyRecord(table_, "compact-helper");
  helperMeta.createTimestampUs = origMeta.createTimestampUs;
  writeKeyRecord(table_, "compact-key", helperMeta, origEtag);
  removeBlobs(table_, origMeta);
  fakeSeconds = 2305;
  std::vector<uint8_t> compactBuf(compactData.size());
  ASSERT_OK(readNextSync(compactReader, compactBuf));
  EXPECT_EQ(compactBuf, compactData);
  std::vector<uint8_t> compactRange0(1024), compactRange1(1024);
  const blob_kv::BlobReadRange compactRanges[] = {
      {.offset = 0, .dst = compactRange0.data(), .size = compactRange0.size()},
      {.offset = 2500, .dst = compactRange1.data(), .size = compactRange1.size()},
  };
  ASSERT_OK(readRangesSync(compactRangesReader, compactRanges));
  EXPECT_EQ(compactRange0, std::vector<uint8_t>(compactData.begin(), compactData.begin() + 1024));
  EXPECT_EQ(compactRange1, std::vector<uint8_t>(compactData.begin() + 2500, compactData.begin() + 3524));

  // (c) Overwritten key serves inside [5m, 9m30s), fails with kStaleVersion at 9m30s without SSD/HDD IO.
  const auto v1Data = makePattern(4096, 0x61);
  putAsync("overwritten", v1Data);
  fakeSeconds = 3000;
  auto v1Reader = openWithClock("overwritten");
  putAsync("overwritten", makePattern(4096, 0x62));
  fakeSeconds = 3300;
  std::vector<uint8_t> v1Out(1024);
  auto firstSlice = readNextSync(v1Reader, v1Out);
  ASSERT_TRUE(firstSlice.hasValue() && *firstSlice == 1024u);
  EXPECT_EQ(v1Out, std::vector<uint8_t>(v1Data.begin(), v1Data.begin() + 1024));

  std::atomic<int> ssdReadCount{0}, hddReadCount{0};
  keys().TEST_setBeforeBatchRead([&](std::span<const blob_kv::ChunkId>) { ++ssdReadCount; });
  bkvClient_->TEST_setBeforeGetHddRead([&] { ++hddReadCount; });
  SCOPE_EXIT {
    keys().TEST_setBeforeBatchRead({});
    bkvClient_->TEST_setBeforeGetHddRead({});
    keys().TEST_setBatchReadError(std::nullopt);
  };
  fakeSeconds = 3569;
  auto preFence = readNextSync(v1Reader, v1Out);
  ASSERT_TRUE(preFence.hasValue() && *preFence == 1024u);
  EXPECT_EQ(ssdReadCount.load(), 0);
  EXPECT_EQ(hddReadCount.load(), 1);
  std::vector<uint8_t> v1RangeBuf(512);
  const blob_kv::BlobReadRange v1Range{.offset = 3072, .dst = v1RangeBuf.data(), .size = v1RangeBuf.size()};
  ASSERT_OK(readRangesSync(v1Reader, {&v1Range, 1}));
  EXPECT_EQ(v1RangeBuf, std::vector<uint8_t>(v1Data.begin() + 3072, v1Data.begin() + 3584));
  EXPECT_EQ(ssdReadCount.load(), 0);
  EXPECT_EQ(hddReadCount.load(), 2);

  fakeSeconds = 3570;
  auto postFence = readNextSync(v1Reader, v1Out);
  ASSERT_TRUE(postFence.hasError());
  EXPECT_EQ(postFence.error().code(), StorageClientCode::kStaleVersion);
  auto postFenceRanges = readRangesSync(v1Reader, {&v1Range, 1});
  ASSERT_TRUE(postFenceRanges.hasError());
  EXPECT_EQ(postFenceRanges.error().code(), StorageClientCode::kStaleVersion);
  EXPECT_EQ(ssdReadCount.load(), 0);
  EXPECT_EQ(hddReadCount.load(), 2);
  keys().TEST_setBeforeBatchRead({});
  bkvClient_->TEST_setBeforeGetHddRead({});

  // (d) Transient SSD probe error inside grace proceeds; past grace fails with SSD error.
  fakeSeconds = 4000;
  auto errReader = openWithClock("stable");
  keys().TEST_setBatchReadError(Status(StorageClientCode::kCommError, "blip"));
  fakeSeconds = 4300;
  std::vector<uint8_t> stableOut(1024);
  auto insideGrace = readNextSync(errReader, stableOut);
  ASSERT_TRUE(insideGrace.hasValue() && *insideGrace == 1024u);
  fakeSeconds = 4570;
  auto pastGrace = readNextSync(errReader, stableOut);
  ASSERT_TRUE(pastGrace.hasError());
  EXPECT_EQ(pastGrace.error().code(), StorageClientCode::kCommError);
  keys().TEST_setBatchReadError(std::nullopt);

  // (e) Reclaimed chunk: overwritten -> kStaleVersion, unchanged -> kDataCorruption.
  const auto r1Data = makePattern(4096, 0x81);
  putAsync("reclaimed", r1Data);
  auto [r1Meta, r1Etag] = readKeyRecord(table_, "reclaimed");
  fakeSeconds = 5000;
  auto r1Reader = openWithClock("reclaimed");
  auto r1RangesReader = openWithClock("reclaimed");
  putAsync("reclaimed", makePattern(4096, 0x82));
  removeBlobs(table_, r1Meta);
  fakeSeconds = 5060;
  std::vector<uint8_t> rOut(r1Data.size());
  auto staleRes = readNextSync(r1Reader, rOut);
  ASSERT_TRUE(staleRes.hasError());
  EXPECT_EQ(staleRes.error().code(), StorageClientCode::kStaleVersion);
  std::vector<uint8_t> rRangeBuf(1024);
  const blob_kv::BlobReadRange rRange{.offset = 512, .dst = rRangeBuf.data(), .size = rRangeBuf.size()};
  auto staleRangeRes = readRangesSync(r1RangesReader, {&rRange, 1});
  ASSERT_TRUE(staleRangeRes.hasError());
  EXPECT_EQ(staleRangeRes.error().code(), StorageClientCode::kStaleVersion);

  // 2-range readRanges with range 0 on an intact chunk and range 1 on an overwritten/removed chunk -> kStaleVersion.
  const auto multiRData = makePattern(bkvConfig_.chunkDataCapacity() + 4096, 0x83);
  putAsync("reclaimed-multi", multiRData);
  auto [multiRMeta, multiREtag] = readKeyRecord(table_, "reclaimed-multi");
  ASSERT_EQ(multiRMeta.locations.size(), 2u);
  auto multiRReader = openWithClock("reclaimed-multi");
  putAsync("reclaimed-multi", makePattern(4096, 0x84));
  blob_kv::KeyRecord multiRChunk1 = multiRMeta;
  multiRChunk1.locations = {multiRMeta.locations[1]};
  removeBlobs(table_, multiRChunk1);
  std::vector<uint8_t> multiR0(1024), multiR1(1024);
  const blob_kv::BlobReadRange multiRRanges[] = {
      {.offset = 0, .dst = multiR0.data(), .size = multiR0.size()},
      {.offset = bkvConfig_.chunkDataCapacity(), .dst = multiR1.data(), .size = multiR1.size()},
  };
  auto multiRRes = readRangesSync(multiRReader, multiRRanges);
  ASSERT_TRUE(multiRRes.hasError());
  EXPECT_EQ(multiRRes.error().code(), StorageClientCode::kStaleVersion);

  auto [r2Meta, r2Etag] = readKeyRecord(table_, "reclaimed");
  auto r2Reader = openWithClock("reclaimed");
  auto r2RangesReader = openWithClock("reclaimed");
  removeBlobs(table_, r2Meta);
  auto corruptRes = readNextSync(r2Reader, rOut);
  ASSERT_TRUE(corruptRes.hasError());
  EXPECT_EQ(corruptRes.error().code(), StatusCode::kDataCorruption);
  auto corruptRangeRes = readRangesSync(r2RangesReader, {&rRange, 1});
  ASSERT_TRUE(corruptRangeRes.hasError());
  EXPECT_EQ(corruptRangeRes.error().code(), StatusCode::kDataCorruption);
}

}  // namespace
}  // namespace hf3fs::testing
