#include <arrow/io/file.h>
#include <folly/logging/xlog.h>
#include <parquet/schema.h>
#include <random>

#include "analytics/SerdeObjectReader.h"
#include "analytics/SerdeObjectWriter.h"
#include "fbs/meta/Schema.h"
#include "fbs/storage/Common.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::analytics {

TEST(TestSerdeObjectWriter, ChunkMeta) {
  auto writer = SerdeObjectWriter<storage::ChunkMeta>::open("TestSerdeObjectWriter.ChunkMeta.parquet");
  ASSERT_NE(writer, nullptr);
  storage::ChunkMeta chunkmeta;
  *writer << chunkmeta << parquet::EndRowGroup;
}

TEST(TestSerdeObjectWriter, Inode) {
  auto writer = SerdeObjectWriter<meta::Inode>::open("TestSerdeObjectWriter.Inode.parquet");
  ASSERT_NE(writer, nullptr);
  meta::Inode inode;
  *writer << inode << parquet::EndRowGroup;
}

TEST(TestSerdeObjectWriter, DirEntry) {
  auto writer = SerdeObjectWriter<meta::DirEntry>::open("TestSerdeObjectWriter.DirEntry.parquet");
  ASSERT_NE(writer, nullptr);
  meta::DirEntry entry;
  *writer << entry << parquet::EndRowGroup;
}

TEST(TestSerdeObjectWriter, UpdateReq) {
  auto writer = SerdeObjectWriter<storage::UpdateReq>::open("TestSerdeObjectWriter.UpdateReq.parquet");
  ASSERT_NE(writer, nullptr);
  storage::UpdateReq updateReq;
  *writer << updateReq << parquet::EndRowGroup;
}

TEST(TestSerdeObjectWriter, MoveSemantics) {
  storage::ChunkMeta chunkmeta;

  auto handleA = SerdeObjectWriter<storage::ChunkMeta>::open("TestSerdeObjectWriter.MoveA.parquet");
  ASSERT_NE(handleA, nullptr);
  auto writer = std::move(*handleA);  // the husk left in handleA must be inert

  for (int i = 0; i < 100 && writer; i++) writer << chunkmeta;
  writer.endRowGroup();
  ASSERT_TRUE(writer.ok());
  ASSERT_EQ(writer.stats().rowsWritten, 100);

  auto handleB = SerdeObjectWriter<storage::ChunkMeta>::open("TestSerdeObjectWriter.MoveB.parquet");
  ASSERT_NE(handleB, nullptr);
  *handleB << chunkmeta;

  // move assignment closes file A underneath writer, then adopts file B
  writer = std::move(*handleB);
  writer << chunkmeta;
  ASSERT_TRUE(writer.close());
  ASSERT_EQ(writer.stats().rowsWritten, 2);
  // io accounting flows through the TimedOutputStream created before the moves
  ASSERT_GT(writer.stats().ioBytes, 0);
  // scope exit destroys the moved-from husks: must not double-close or crash
}

TEST(TestSerdeObjectWriter, DumpProfileOptions) {
  SerdeWriterOptions options;
  options.writeBufferSize = 4 << 20;
  options.compressionLevel = 3;
  options.dataPageSize = 1 << 20;
  options.writeBatchSize = 64 << 10;
  options.byteArrayDictionary = false;
  options.maxRowGroupBytes = 32 << 20;

  auto writer = SerdeObjectWriter<storage::ChunkMeta>::open("TestSerdeObjectWriter.DumpProfile.parquet", options);
  ASSERT_NE(writer, nullptr);
  storage::ChunkMeta chunkmeta;
  for (int i = 0; i < 1000 && *writer; i++) {
    *writer << chunkmeta;
  }
  ASSERT_TRUE(writer->close());
  ASSERT_EQ(writer->stats().rowsWritten, 1000);
  ASSERT_GT(writer->stats().ioBytes, 0);
}

// dropped single-leaf readable columns (etag) are skipped before formatting: the kept
// columns around them must stay aligned
TEST(TestSerdeObjectWriter, DroppedReadableColumn) {
  const Path path{"TestSerdeObjectWriter.DroppedReadableColumn.parquet"};
  const auto filter = excludeColumns({"etag", "checksum_value"});
  std::vector<storage::ChunkMeta> metas;
  for (uint32_t i = 0; i < 100; i++) {
    storage::ChunkMeta meta{.chunkId = storage::ChunkId(i, i + 1), .length = i * 7};
    meta.etag = storage::ETag(std::string(16, char(i)));
    meta.accessCount = i;
    metas.push_back(meta);
  }
  {
    SerdeWriterOptions options;
    options.columnFilter = filter;
    auto writer = SerdeObjectWriter<storage::ChunkMeta>::open(path, options);
    ASSERT_NE(writer, nullptr);
    for (const auto &meta : metas) *writer << meta;
    ASSERT_TRUE(writer->close());
  }
  auto reader = SerdeObjectReader<storage::ChunkMeta>::open(path, filter);
  ASSERT_NE(reader, nullptr);
  ASSERT_EQ(reader->numRows(), metas.size());
  for (const auto &meta : metas) {
    storage::ChunkMeta fromFile;
    *reader >> fromFile;
    ASSERT_TRUE(reader->ok());
    ASSERT_EQ(fromFile.chunkId, meta.chunkId);
    ASSERT_EQ(fromFile.length, meta.length);
    ASSERT_EQ(fromFile.accessCount, meta.accessCount);
    ASSERT_TRUE(fromFile.etag.empty());
  }
}

// the hand-rolled hex encoders keep the exact output of the fmt versions they replaced
TEST(TestSerdeObjectWriter, HexEncodings) {
  std::mt19937_64 rng(1);
  for (uint64_t value : {uint64_t{0}, uint64_t{1}, uint64_t{0x346}, ~uint64_t{0}, rng(), rng()}) {
    ASSERT_EQ(meta::InodeId{value}.toHexString(), fmt::format("0x{:016x}", value));
  }
  for (size_t len : {0, 1, 16, 33}) {
    std::string bytes(len, '\0');
    for (auto &c : bytes) c = char(rng());
    storage::ETag etag(bytes);
    auto hex = serde::SerdeMethod<storage::ETag>::serdeToReadable(etag);
    ASSERT_EQ(hex, fmt::format("{:02X}", fmt::join(reinterpret_cast<const std::basic_string<uint8_t> &>(bytes), "")));
    ASSERT_EQ(*serde::SerdeMethod<storage::ETag>::serdeFromReadable(hex), etag);
  }
}

}  // namespace hf3fs::analytics
