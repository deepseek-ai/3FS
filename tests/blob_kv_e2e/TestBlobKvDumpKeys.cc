#include <arrow/array.h>
#include <arrow/io/file.h>
#include <arrow/table.h>
#include <filesystem>
#include <fmt/core.h>
#include <folly/ScopeGuard.h>
#include <folly/executors/GlobalExecutor.h>
#include <map>
#include <parquet/arrow/reader.h>

#include "client/blob_kv/tool/DumpKeys.h"
#include "tests/blob_kv_e2e/BlobKvE2EFixture.h"

namespace hf3fs::testing {
namespace {

using BlobKvE2ETest = BlobKvE2EFixture;

struct DumpedRow {
  bool inlineRecord = false;
  std::optional<bool> tombstone;
  uint64_t valueSize = 0;
  size_t locations = 0;
  std::map<std::string, std::string> tags;
  std::optional<std::string> decodeError;
};

// Keyed by key; a duplicated key is reported as a failure. Internal fields are read only with internalColumns.
std::map<std::string, DumpedRow> readDumpedRows(const std::filesystem::path &dir, bool internalColumns, size_t &files) {
  std::map<std::string, DumpedRow> rows;
  files = 0;
  for (const auto &entry : std::filesystem::directory_iterator(dir)) {
    if (entry.path().filename() == "_dump_options") continue;
    ++files;
    EXPECT_EQ(entry.path().extension(), ".parquet") << entry.path();
    auto input = arrow::io::ReadableFile::Open(entry.path().string());
    EXPECT_TRUE(input.ok()) << input.status().ToString();
    if (!input.ok()) continue;
    std::unique_ptr<parquet::arrow::FileReader> reader;
    auto opened = parquet::arrow::OpenFile(*input, arrow::default_memory_pool(), &reader);
    EXPECT_TRUE(opened.ok()) << opened.ToString();
    if (!opened.ok()) continue;
    std::shared_ptr<arrow::Table> table;
    auto read = reader->ReadTable(&table);
    EXPECT_TRUE(read.ok()) << read.ToString();
    if (!read.ok()) continue;
    EXPECT_EQ(table->num_columns(), internalColumns ? 19 : 7);
    EXPECT_EQ(table->GetColumnByName("chain_id") != nullptr, internalColumns);
    EXPECT_EQ(table->GetColumnByName("inline_value") != nullptr, internalColumns);
    auto batch = table->CombineChunksToBatch();
    EXPECT_TRUE(batch.ok()) << batch.status().ToString();
    if (!batch.ok()) continue;
    const auto column = [&](const char *name) -> const arrow::Array & { return *(*batch)->GetColumnByName(name); };
    const auto &key = static_cast<const arrow::BinaryArray &>(column("key"));
    const auto &tombstone = static_cast<const arrow::BooleanArray &>(column("tombstone"));
    const auto &valueSize = static_cast<const arrow::UInt64Array &>(column("value_size"));
    const auto &tags = static_cast<const arrow::MapArray &>(column("tags"));
    const auto &tagKeys = static_cast<const arrow::BinaryArray &>(*tags.keys());
    const auto &tagItems = static_cast<const arrow::BinaryArray &>(*tags.items());
    const auto &decodeError = static_cast<const arrow::StringArray &>(column("decode_error"));
    for (int64_t i = 0; i < key.length(); ++i) {
      DumpedRow row;
      if (internalColumns) {
        const auto &chainId = static_cast<const arrow::UInt32Array &>(column("chain_id"));
        EXPECT_EQ(entry.path().filename(), fmt::format("chain-{}.parquet", chainId.Value(i)));
        row.inlineRecord = static_cast<const arrow::BooleanArray &>(column("inline_record")).Value(i);
      }
      if (!tombstone.IsNull(i)) {
        row.tombstone = tombstone.Value(i);
        row.valueSize = valueSize.Value(i);
        if (internalColumns) row.locations = static_cast<const arrow::ListArray &>(column("locations")).value_length(i);
        for (auto j = tags.value_offset(i); j < tags.value_offset(i + 1); ++j) {
          row.tags.emplace(tagKeys.GetView(j), tagItems.GetView(j));
        }
      }
      if (!decodeError.IsNull(i)) row.decodeError = std::string(decodeError.GetView(i));
      EXPECT_TRUE(rows.emplace(key.GetView(i), std::move(row)).second) << key.GetView(i);
    }
  }
  return rows;
}

TEST_F(BlobKvE2ETest, DumpKeysWritesShardedChainFilesAndResumes) {
  const auto otherTable = Uuid::random();
  const std::string names[] = {"corrupt", "", std::string("bin\0\xff", 5), "deleted", "tagged"};
  const std::vector<uint8_t> data(1, 7);
  for (const auto &key : names) {
    if (key != "tagged") ASSERT_OK(put(key, data));
  }
  // Large tags push the KeyRecord above the inline threshold, so the dump must read it.
  const std::map<std::string, std::string> largeTags{{"big", std::string(2 * blob_kv::kInlineValueMaxSize, 't')}};
  blob_kv::PutReq tagged{.key = "tagged", .data = data.data(), .size = data.size(), .tags = largeTags};
  auto taggedWritten = putAll({&tagged, 1});
  ASSERT_OK(taggedWritten.front());
  blob_kv::PutReq otherPut{.key = "other-key", .data = data.data(), .size = data.size()};
  auto otherWritten = folly::coro::blockingWait(bkvClient_->batchPut(otherTable, {&otherPut, 1}, true, std::nullopt));
  ASSERT_OK(otherWritten.front());
  ASSERT_OK(del("deleted"));

  const auto dir = std::filesystem::temp_directory_path() / fmt::format("blobkv-dump-keys-{}", Uuid::random());
  SCOPE_EXIT { std::filesystem::remove_all(dir); };
  auto &store = keys();
  const size_t chains = store.chains().size();
  ASSERT_GE(chains, 2u);
  blob_kv::tool::DumpKeysOptions options{.outputDir = dir,
                                         .pageSize = 1,
                                         .chainConcurrency = 2,
                                         .internalColumns = true};
  auto dump = [&](uint32_t shardIndex, uint32_t shardCount) {
    options.shardIndex = shardIndex;
    options.shardCount = shardCount;
    return folly::coro::blockingWait(
        blob_kv::tool::dumpTableKeys(store, table_, bkvConfig_, options, folly::getGlobalCPUExecutor()));
  };

  // A failed chain leaves neither its final file nor its partial file behind.
  {
    store.TEST_setAfterListChunks([&](auto ops) {
      for (auto &op : ops) {
        op.results.resize(1);
        op.results.front().chunkId = blob_kv::makeMetaChunkId(otherTable, "other-key");
      }
    });
    auto failed = dump(0, 1);
    store.TEST_setAfterListChunks({});
    ASSERT_ERROR(failed, StatusCode::kIOError);
    // Only the recorded options remain.
    EXPECT_EQ(std::distance(std::filesystem::directory_iterator(dir), std::filesystem::directory_iterator()), 1);
  }

  // An undecodable record keeps its listing fields instead of failing the chain.
  const auto corruptId = blob_kv::makeMetaChunkId(table_, "corrupt");
  store.TEST_setAfterListChunks([&](auto ops) {
    for (auto &op : ops) {
      for (auto &meta : op.results) {
        if (meta.chunkId != corruptId) continue;
        meta.inlineData = storage::InlineData{"x"};
        meta.length = 1;
      }
    }
  });
  auto first = dump(0, 2);
  auto second = dump(1, 2);
  store.TEST_setAfterListChunks({});
  ASSERT_OK(first);
  ASSERT_OK(second);
  EXPECT_EQ(first->chainsWritten, (chains + 1) / 2);
  EXPECT_EQ(second->chainsWritten, chains / 2);
  EXPECT_EQ(first->chainsSkipped + second->chainsSkipped, 0u);
  // Tombstones are listed MetaChunks too.
  EXPECT_EQ(first->keys + second->keys, std::size(names));

  size_t files = 0;
  auto rows = readDumpedRows(dir, true, files);
  EXPECT_EQ(files, chains);
  ASSERT_EQ(rows.size(), std::size(names));
  for (const auto &key : names) ASSERT_TRUE(rows.contains(key)) << key;
  for (const auto &key : {std::string(""), std::string("bin\0\xff", 5)}) {
    EXPECT_EQ(rows[key].tombstone, false);
    EXPECT_EQ(rows[key].valueSize, 1u);
    EXPECT_EQ(rows[key].locations, 1u);
    EXPECT_TRUE(rows[key].inlineRecord);
  }
  EXPECT_EQ(rows["deleted"].tombstone, true);
  EXPECT_EQ(rows["deleted"].locations, 0u);
  EXPECT_FALSE(rows["tagged"].inlineRecord);
  EXPECT_EQ(rows["tagged"].tags, largeTags);
  EXPECT_EQ(rows["corrupt"].tombstone, std::nullopt);
  EXPECT_TRUE(rows["corrupt"].decodeError.has_value());
  EXPECT_FALSE(rows["tagged"].decodeError.has_value());

  auto rerun = dump(0, 1);
  ASSERT_OK(rerun);
  EXPECT_EQ(rerun->chainsWritten, 0u);
  EXPECT_EQ(rerun->chainsSkipped, chains);
  EXPECT_EQ(rerun->keys, 0u);
  // A rerun or another shard with other options would mix row selections or columns in one directory.
  options.liveOnly = true;
  ASSERT_ERROR(dump(0, 1), StatusCode::kInvalidArg);
  options.liveOnly = false;
  options.internalColumns = false;
  ASSERT_ERROR(dump(1, 2), StatusCode::kInvalidArg);

  // Live-only drops the tombstone; the record that failed to decode above now decodes and stays.
  // The default output carries only the public columns.
  options.outputDir = dir / "live";
  options.liveOnly = true;
  auto live = dump(0, 1);
  ASSERT_OK(live);
  EXPECT_EQ(live->keys, std::size(names) - 1);
  auto liveRows = readDumpedRows(options.outputDir, false, files);
  EXPECT_EQ(liveRows.size(), std::size(names) - 1);
  EXPECT_FALSE(liveRows.contains("deleted"));
  EXPECT_EQ(liveRows["tagged"].tags, largeTags);
  EXPECT_EQ(liveRows[std::string("bin\0\xff", 5)].valueSize, 1u);
  ASSERT_OK(cleanupTable(otherTable));
}

}  // namespace
}  // namespace hf3fs::testing
