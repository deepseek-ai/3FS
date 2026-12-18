#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fmt/core.h>
#include <folly/FileUtil.h>
#include <folly/ScopeGuard.h>
#include <folly/experimental/TestUtil.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <fstream>
#include <gtest/gtest.h>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "client/blob_kv/BlobReader.h"
#include "client/blob_kv/BlobWriter.h"
#include "client/blob_kv/PendingMaintenance.h"
#include "client/blob_kv/TableCatalog.h"
#include "client/blob_kv/lib/BlobKvLib.h"
#include "common/net/ib/IBDevice.h"
#include "common/utils/Crc32c.h"
#include "common/utils/Uuid.h"
#include "tests/blob_kv_e2e/BlobKvE2EFixture.h"

namespace hf3fs::testing {
namespace {

using namespace std::chrono_literals;

class BlobKvBlobWriterE2ETest : public BlobKvE2EFixture {
 protected:
  struct ConfigFiles {
    folly::test::TemporaryFile clusterFile;
    folly::test::TemporaryFile serviceFile;
  };

  ConfigFiles makeSdkConfig(bool includeIbDevices = false) {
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
        "cluster_config = \"{}\"\nclient_name = \"blobkv-writer-e2e\"\ncheck_config_interval = \"20ms\"\n"
        "[blob_kv]\nchunk_buf_total = \"64MB\"\nmax_batch_put_bytes = 1073741824\nmax_batch_get_bytes = 1073741824\n",
        cfg.clusterFile.path().filename().string()));
    if (includeIbDevices) {
      serviceToml.insert_or_assign("ib_devices", net::IBManager::instance().config().toToml());
    }
    EXPECT_EQ(folly::writeFileAtomicNoThrow(cfg.serviceFile.path().string(), config::tomlToString(serviceToml), {}), 0);
    return cfg;
  }

  template <typename Fn>
  void withTable(std::string_view prefix, Fn &&fn, bool enableInlineValues = false) {
    auto cfg = makeSdkConfig();
    blob_kv::lib::BlobKvLibClient client(cfg.serviceFile.path().string());
    const std::string tableName = fmt::format("{}-{}", prefix, Uuid::random().toHexString());
    blob_kv::lib::CreateTableOptions createOpts;
    createOpts.enableInlineValues = enableInlineValues;
    auto created = client.createTable(tableName, createOpts, std::nullopt);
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
    fn(client, table, tableUuid, tableName, cfg);
  }

  static std::vector<uint8_t> makePattern(size_t size, uint8_t seed) {
    std::vector<uint8_t> buf(size);
    for (size_t i = 0; i < size; ++i) {
      buf[i] = static_cast<uint8_t>((i * 37U + seed) & 0xFFU);
    }
    return buf;
  }

  static std::vector<uint8_t> readAllWithReader(blob_kv::lib::Table &table,
                                                std::string_view key,
                                                uint64_t stepBytes = 4ULL << 20) {
    auto opened = table.openBlob(key, std::nullopt);
    EXPECT_TRUE(opened.status.ok() && opened.reader.has_value()) << opened.status.message;
    auto &reader = *opened.reader;
    std::vector<uint8_t> out;
    out.reserve(reader.size());
    std::vector<uint8_t> chunk(static_cast<size_t>(stepBytes));
    while (true) {
      auto res = reader.readNext(chunk.data(), chunk.size(), std::nullopt);
      EXPECT_TRUE(res.status.ok()) << res.status.message;
      if (res.bytesRead == 0) {
        break;
      }
      out.insert(out.end(), chunk.begin(), chunk.begin() + res.bytesRead);
    }
    EXPECT_EQ(reader.remaining(), 0u);
    return out;
  }

  blob_kv::KeyRecord readKeyRecord(const Uuid &tableUuid, std::string_view key) {
    const auto metaId = blob_kv::makeMetaChunkId(tableUuid, key);
    auto reads =
        folly::coro::blockingWait(keys().batchRead(tableUuid, {&metaId, 1}, {}, blob_kv::Deadline::infinite()));
    EXPECT_TRUE(reads.hasValue() && reads->size() == 1 && (*reads)[0].found);
    const auto &data = (*reads)[0].data;
    auto rec =
        blob_kv::decodeMetaChunkRecord(std::string_view(reinterpret_cast<const char *>(data.data()), data.size()));
    EXPECT_TRUE(rec.hasValue()) << rec.error().describe();
    return std::move(*rec);
  }
};

TEST_F(BlobKvBlobWriterE2ETest, EmptySingleAndInlineValues) {
  withTable(
      "writer-basic",
      [&](blob_kv::lib::BlobKvLibClient &,
          blob_kv::lib::Table &table,
          const Uuid &tableUuid,
          std::string_view,
          const ConfigFiles &) {
        // 1. Empty value.
        {
          blob_kv::lib::BlobWriteOptions opts{.tags = {{"kind", "empty"}}, .overwrite = true};
          auto opened = table.openWrite("empty-key", /*totalSize=*/0, opts, std::nullopt);
          ASSERT_TRUE(opened.status.ok() && opened.writer.has_value()) << opened.status.message;
          EXPECT_EQ(opened.writer->writtenBytes(), 0u);
          EXPECT_EQ(opened.writer->size(), 0u);
          auto committed = opened.writer->commit(std::nullopt);
          ASSERT_TRUE(committed.ok()) << committed.message;
          EXPECT_TRUE(opened.writer->isFinished());

          auto readBack = readAllWithReader(table, "empty-key");
          EXPECT_TRUE(readBack.empty());
          auto rec = readKeyRecord(tableUuid, "empty-key");
          EXPECT_TRUE(rec.locations.empty());
          EXPECT_EQ(rec.inlineSize, 0u);
          EXPECT_EQ(rec.crc32, 0u);
        }

        // 2. Inline SSD value (<= 4 KiB on inline-enabled table).
        {
          const auto payload = makePattern(1024, 0x11);
          blob_kv::lib::BlobWriteOptions opts{.tags = {{"kind", "inline"}}, .overwrite = true};
          auto opened = table.openWrite("inline-key", payload.size(), opts, std::nullopt);
          ASSERT_TRUE(opened.status.ok() && opened.writer.has_value()) << opened.status.message;
          ASSERT_TRUE(opened.writer->write(payload.data(), 400, std::nullopt).ok());
          ASSERT_TRUE(opened.writer->write(payload.data() + 400, payload.size() - 400, std::nullopt).ok());
          ASSERT_TRUE(opened.writer->commit(std::nullopt).ok());

          auto readBack = readAllWithReader(table, "inline-key");
          EXPECT_EQ(readBack, payload);
          auto rec = readKeyRecord(tableUuid, "inline-key");
          EXPECT_TRUE(rec.isInlineValue());
          EXPECT_TRUE(rec.locations.empty());
          EXPECT_EQ(rec.inlineSize, payload.size());
        }

        // 3. Single-chunk HDD value (> 4 KiB, <= chunkDataCapacity).
        {
          const auto payload = makePattern(64 * 1024 + 123, 0x22);
          blob_kv::lib::BlobWriteOptions opts{.tags = {{"kind", "single-hdd"}}, .overwrite = true};
          auto opened = table.openWrite("single-hdd-key", payload.size(), opts, std::nullopt);
          ASSERT_TRUE(opened.status.ok() && opened.writer.has_value()) << opened.status.message;
          ASSERT_TRUE(opened.writer->write(payload.data(), payload.size(), std::nullopt).ok());
          ASSERT_TRUE(opened.writer->commit(std::nullopt).ok());

          auto readBack = readAllWithReader(table, "single-hdd-key");
          EXPECT_EQ(readBack, payload);
          auto rec = readKeyRecord(tableUuid, "single-hdd-key");
          EXPECT_EQ(rec.locations.size(), 1u);
          EXPECT_EQ(rec.crc32, crc32c::checksum(payload.data(), payload.size()));
          EXPECT_EQ(rec.tags.at("kind"), "single-hdd");
        }
      },
      /*enableInlineValues=*/true);
}

TEST_F(BlobKvBlobWriterE2ETest, MultipartStreamingAndCrossFlush) {
  withTable("writer-multipart",
            [&](blob_kv::lib::BlobKvLibClient &,
                blob_kv::lib::Table &table,
                const Uuid &tableUuid,
                std::string_view,
                const ConfigFiles &) {
              // ~38 MiB spans 3 chunks at 16 MiB chunk_size (~15.875 MiB capacity).
              const size_t totalSize = (38ULL << 20) + 12345;
              const auto payload = makePattern(totalSize, 0x33);
              const uint32_t expectedCrc = crc32c::checksum(payload.data(), payload.size());

              // 1. 38 MiB (< 4-chunk flush threshold), streamed in uneven slices.
              {
                blob_kv::lib::BlobWriteOptions opts{
                    .tags = {{"mode", "multipart"}},
                    .overwrite = true,
                };
                auto opened = table.openWrite("mp-38m", totalSize, opts, std::nullopt);
                ASSERT_TRUE(opened.status.ok() && opened.writer.has_value()) << opened.status.message;
                const std::vector<size_t> steps = {1ULL << 20, 17ULL << 20, 5ULL << 20, totalSize};
                size_t pos = 0;
                for (size_t step : steps) {
                  const size_t len = std::min(step, totalSize - pos);
                  if (len == 0) {
                    break;
                  }
                  auto wres = opened.writer->write(payload.data() + pos, len, std::nullopt);
                  ASSERT_TRUE(wres.ok()) << wres.message;
                  pos += len;
                  EXPECT_EQ(opened.writer->writtenBytes(), pos);
                }
                ASSERT_EQ(pos, totalSize);
                ASSERT_TRUE(opened.writer->commit(std::nullopt).ok());

                auto readBack = readAllWithReader(table, "mp-38m");
                EXPECT_EQ(readBack, payload);
                auto rec = readKeyRecord(tableUuid, "mp-38m");
                EXPECT_EQ(rec.locations.size(), 3u);
                EXPECT_EQ(rec.crc32, expectedCrc);
              }

              // 2. 70 MiB exceeding the 4-chunk (~64 MiB) flush threshold so intermediate HDD flushes +
              // upfront Allocation are exercised end-to-end.
              {
                const size_t largeSize = (70ULL << 20) + 54321;
                const auto largePayload = makePattern(largeSize, 0x39);
                const uint32_t largeExpectedCrc = crc32c::checksum(largePayload.data(), largePayload.size());
                blob_kv::lib::BlobWriteOptions opts{
                    .tags = {{"mode", "cross-flush"}},
                    .overwrite = true,
                };
                auto opened = table.openWrite("mp-70m", largeSize, opts, std::nullopt);
                ASSERT_TRUE(opened.status.ok() && opened.writer.has_value()) << opened.status.message;
                const size_t sliceLen = 19ULL << 20;
                for (size_t pos = 0; pos < largeSize; pos += sliceLen) {
                  const size_t len = std::min(sliceLen, largeSize - pos);
                  auto wres = opened.writer->write(largePayload.data() + pos, len, std::nullopt);
                  ASSERT_TRUE(wres.ok()) << wres.message;
                }
                ASSERT_TRUE(opened.writer->commit(std::nullopt).ok());

                auto readBack = readAllWithReader(table, "mp-70m");
                EXPECT_EQ(readBack, largePayload);
                auto rec = readKeyRecord(tableUuid, "mp-70m");
                EXPECT_EQ(rec.locations.size(), 5u);
                EXPECT_EQ(rec.crc32, largeExpectedCrc);
              }
            });
}

TEST_F(BlobKvBlobWriterE2ETest, OverwriteFalsePreflightAndCommitRace) {
  withTable("writer-overwrite",
            [&](blob_kv::lib::BlobKvLibClient &,
                blob_kv::lib::Table &table,
                const Uuid &tableUuid,
                std::string_view,
                const ConfigFiles &) {
              const auto v1 = makePattern(8192, 0x44);
              const auto v2 = makePattern(20ULL << 20, 0x55);

              // Open two writers with overwrite=false before the key exists.
              blob_kv::lib::BlobWriteOptions opts{.overwrite = false};
              auto w1 = table.openWrite("race-key", v1.size(), opts, std::nullopt);
              auto w2 = table.openWrite("race-key", v2.size(), opts, std::nullopt);
              ASSERT_TRUE(w1.status.ok() && w1.writer.has_value());
              ASSERT_TRUE(w2.status.ok() && w2.writer.has_value());

              ASSERT_TRUE(w1.writer->write(v1.data(), v1.size(), std::nullopt).ok());
              ASSERT_TRUE(w1.writer->commit(std::nullopt).ok());

              // Preflight rejects a new openWrite(overwrite=false) immediately.
              auto w3 = table.openWrite("race-key", v2.size(), opts, std::nullopt);
              EXPECT_EQ(w3.status.code, StorageClientCode::kChunkAlreadyExists);
              EXPECT_FALSE(w3.writer.has_value());

              // w2 raced and already streamed HDD chunks; commit must fail with kChunkAlreadyExists
              // and close its Allocation as wholly unpublished.
              ASSERT_TRUE(w2.writer->write(v2.data(), v2.size(), std::nullopt).ok());
              auto c2 = w2.writer->commit(std::nullopt);
              EXPECT_EQ(c2.code, StorageClientCode::kChunkAlreadyExists);

              // Original v1 remains intact.
              EXPECT_EQ(readAllWithReader(table, "race-key"), v1);

              // Verify an unpublished Allocation was recorded for w2's 2 chunks.
              auto scanned =
                  folly::coro::blockingWait(blob_kv::maintenance::scanAllPending(keys(),
                                                                                 tableUuid,
                                                                                 /*pageSize=*/256,
                                                                                 {},
                                                                                 blob_kv::Deadline::infinite()));
              ASSERT_TRUE(scanned.hasValue()) << scanned.error().describe();
              bool foundUnpublished = false;
              for (const auto &item : scanned->items) {
                if (item.record.kind == blob_kv::PendingKind::kAllocation && item.record.outcome.has_value() &&
                    item.record.outcome->publishedKeys == 0 && item.record.chunkUuids.size() == 2) {
                  foundUnpublished = true;
                }
              }
              EXPECT_TRUE(foundUnpublished);
            });
}

TEST_F(BlobKvBlobWriterE2ETest, AbortRecordsUnpublishedAllocationAndHidesKey) {
  withTable("writer-abort",
            [&](blob_kv::lib::BlobKvLibClient &,
                blob_kv::lib::Table &table,
                const Uuid &tableUuid,
                std::string_view,
                const ConfigFiles &) {
              const auto payload = makePattern(66ULL << 20, 0x66);
              blob_kv::lib::BlobWriteOptions opts{.overwrite = true};
              auto opened = table.openWrite("aborted-key", payload.size(), opts, std::nullopt);
              ASSERT_TRUE(opened.status.ok() && opened.writer.has_value());

              // Writing 66 MiB (> 4 * chunkDataCapacity) flushes 4 chunks concurrently to HDD and stages the rest.
              ASSERT_TRUE(opened.writer->write(payload.data(), payload.size(), std::nullopt).ok());
              ASSERT_TRUE(opened.writer->abort(std::nullopt).ok());
              EXPECT_TRUE(opened.writer->isFinished());
              // Idempotent second abort.
              ASSERT_TRUE(opened.writer->abort(std::nullopt).ok());
              // Further write/commit rejected.
              EXPECT_EQ(opened.writer->write(payload.data(), 16, std::nullopt).code, StatusCode::kInvalidArg);
              EXPECT_EQ(opened.writer->commit(std::nullopt).code, StatusCode::kInvalidArg);

              // Key is not visible.
              auto readerRes = table.openBlob("aborted-key", std::nullopt);
              ASSERT_TRUE(readerRes.status.ok());
              EXPECT_FALSE(readerRes.reader.has_value());

              // Verify a closed wholly-unpublished Allocation was written for the flushed chunk.
              auto scanned =
                  folly::coro::blockingWait(blob_kv::maintenance::scanAllPending(keys(),
                                                                                 tableUuid,
                                                                                 /*pageSize=*/256,
                                                                                 {},
                                                                                 blob_kv::Deadline::infinite()));
              ASSERT_TRUE(scanned.hasValue()) << scanned.error().describe();
              bool foundAbortedAlloc = false;
              for (const auto &item : scanned->items) {
                if (item.record.kind == blob_kv::PendingKind::kAllocation && item.record.outcome.has_value() &&
                    item.record.outcome->publishedKeys == 0 && !item.record.chunkUuids.empty()) {
                  foundAbortedAlloc = true;
                }
              }
              EXPECT_TRUE(foundAbortedAlloc);
            });
}

TEST_F(BlobKvBlobWriterE2ETest, ValidationAndDurationFence) {
  auto cfg = makeSdkConfig();
  blob_kv::lib::BlobKvLibClient libClient(cfg.serviceFile.path().string());
  const std::string tableName = "writer-fence-" + Uuid::random().toHexString();
  auto created = libClient.createTable(tableName, std::nullopt);
  ASSERT_TRUE(created.status.ok() && created.table.has_value());
  const auto tableUuid = *Uuid::fromHexString(created.table->info().id);
  SCOPE_EXIT {
    libClient.close();
    EXPECT_TRUE(cleanupTable(tableUuid).hasValue());
    blob_kv::TableCatalog catalog(keys());
    EXPECT_TRUE(
        folly::coro::blockingWait(catalog.remove(tableName, tableUuid, {}, blob_kv::Deadline::infinite())).hasValue());
  };

  // Test totalSize validation through SDK Table.
  {
    blob_kv::lib::BlobWriteOptions opts{.overwrite = true};
    auto opened = created.table->openWrite("size-check", /*totalSize=*/100, opts, std::nullopt);
    ASSERT_TRUE(opened.status.ok() && opened.writer.has_value());
    const auto data50 = makePattern(50, 0x01);
    const auto data60 = makePattern(60, 0x02);
    ASSERT_TRUE(opened.writer->write(data50.data(), data50.size(), std::nullopt).ok());
    // Exceeding totalSize rejected.
    EXPECT_EQ(opened.writer->write(data60.data(), data60.size(), std::nullopt).code, StatusCode::kInvalidArg);
    // Committing before reaching totalSize rejected without closing writer.
    EXPECT_EQ(opened.writer->commit(std::nullopt).code, StatusCode::kInvalidArg);
    // Writing exact remaining 50 bytes and committing succeeds.
    ASSERT_TRUE(opened.writer->write(data50.data(), data50.size(), std::nullopt).ok());
    ASSERT_TRUE(opened.writer->commit(std::nullopt).ok());
  }

  // Test shared upload deadline (firstFlushAt_ + kBlobWriterMaxUploadWindow) using core async Client + TEST_setClock.
  {
    auto now = SteadyClock::now();
    const size_t totalSize = 66ULL << 20;
    const auto firstPart = makePattern(64ULL << 20, 0x77);
    const auto tailPart = makePattern(2ULL << 20, 0x78);
    blob_kv::BlobWriteOptions opts{.tags = {}, .overwrite = true};
    auto opened = folly::coro::blockingWait(
        bkvClient_->openWrite(tableUuid, "fence-key", totalSize, opts, std::nullopt, keys().tableConfig()));
    ASSERT_TRUE(opened.hasValue()) << opened.error().describe();
    opened->TEST_setClock([&]() { return now; });
    // Writing 64 MiB triggers the first HDD flush and starts the shared upload deadline.
    ASSERT_TRUE(folly::coro::blockingWait(opened->write(firstPart, std::nullopt)).hasValue());
    ASSERT_TRUE(folly::coro::blockingWait(opened->write(tailPart, std::nullopt)).hasValue());

    now += blob_kv::kBlobWriterMaxUploadWindow + std::chrono::seconds(1);
    auto commitRes = folly::coro::blockingWait(opened->commit(std::nullopt));
    ASSERT_TRUE(commitRes.hasError());
    EXPECT_EQ(commitRes.error().code(), StorageClientCode::kTimeout);
    ASSERT_TRUE(folly::coro::blockingWait(opened->abort(std::nullopt)).hasValue());
  }

  // Test openWrite on a table whose max_value_size == chunkDataCapacity().
  {
    blob_kv::TableConfig singleChunkCfg = keys().tableConfig();
    singleChunkCfg.set_max_value_size(singleChunkCfg.chunkDataCapacity());
    blob_kv::BlobWriteOptions opts{.tags = {}, .overwrite = true};
    const auto data = makePattern(4096, 0x88);
    auto opened = folly::coro::blockingWait(
        bkvClient_->openWrite(tableUuid, "cap-key", data.size(), opts, std::nullopt, singleChunkCfg));
    ASSERT_TRUE(opened.hasValue()) << opened.error().describe();
    ASSERT_TRUE(folly::coro::blockingWait(opened->write(data, std::nullopt)).hasValue());
    ASSERT_TRUE(folly::coro::blockingWait(opened->commit(std::nullopt)).hasValue());
  }
}

}  // namespace
}  // namespace hf3fs::testing
