#include <arrow/io/file.h>
#include <folly/logging/xlog.h>
#include <optional>
#include <parquet/schema.h>

#include "analytics/SerdeObjectReader.h"
#include "analytics/SerdeObjectWriter.h"
#include "fbs/core/user/User.h"
#include "fbs/meta/Schema.h"
#include "fbs/storage/Common.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::analytics {

template <serde::SerdeType T>
void readAndCompareSerdeObjectDump(const T &expected) {
  {
    auto writer = SerdeObjectWriter<T>::open(fmt::format("{}.parquet", nameof::nameof_short_type<T>()));
    ASSERT_NE(writer, nullptr);
    *writer << expected << parquet::EndRowGroup;
  }

  auto reader = SerdeObjectReader<T>::open(fmt::format("{}.parquet", nameof::nameof_short_type<T>()));
  ASSERT_NE(reader, nullptr);
  T fromFile;
  *reader >> fromFile;

  ASSERT_TRUE(serde::equals(expected, fromFile))
      << "Expected: " << serde::toJsonString(expected, true, true) << std::endl
      << "FromFile: " << serde::toJsonString(fromFile, true, true);
}

TEST(TestSerdeObjectReader, ChunkMeta) {
  storage::ChunkMeta chunkmeta{
      .chunkId = storage::ChunkId(1, 1),
      .updateVer = storage::ChunkVer(1),
      .commitVer = storage::ChunkVer(2),
      .checksum =
          storage::ChecksumInfo{
              .type = storage::ChecksumType::CRC32C,
              .value = 123,
          },
  };

  readAndCompareSerdeObjectDump(chunkmeta);
}

TEST(TestSerdeObjectReader, Inode) {
  meta::Inode inode{
      meta::InodeId{0xFF},
      meta::InodeData{
          .type =
              meta::File{
                  meta::Layout{
                      .tableId = meta::ChainTableId{1},
                      .tableVersion = meta::ChainTableVersion{1},
                      .chains = meta::Layout::ChainRange(101 /*baseIndex*/,
                                                         meta::Layout::ChainRange::Shuffle::STD_SHUFFLE_MT19937,
                                                         0xFFEE /*seed*/),
                  },
              },
          .nlink = 10,
          .atime = UtcTime::clock::now(),
          .ctime = UtcTime::clock::now(),
          .mtime = UtcTime::clock::now(),
      },
  };

  inode.atime = inode.atime.castGranularity(1_ms);
  inode.ctime = inode.atime.castGranularity(1_ms);
  inode.mtime = inode.atime.castGranularity(1_ms);
  readAndCompareSerdeObjectDump(inode);
}

TEST(TestSerdeObjectReader, DirEntry) {
  meta::DirEntry entry{meta::InodeId{0x10},
                       "direntry",
                       meta::DirEntryData{meta::InodeId{0xFF},
                                          meta::InodeType::File,
                                          meta::Acl(flat::Uid(1), flat::Gid(1), flat::Permission(0644))}};

  readAndCompareSerdeObjectDump(entry);
  entry.dirAcl = std::nullopt;
  readAndCompareSerdeObjectDump(entry);
}

TEST(TestSerdeObjectReader, InodeWithOptionalFields) {
  auto makeLayout = [](uint32_t baseIndex) {
    return meta::Layout{
        .tableId = meta::ChainTableId{1},
        .tableVersion = meta::ChainTableVersion{1},
        .chains = meta::Layout::ChainRange(baseIndex,
                                           meta::Layout::ChainRange::Shuffle::STD_SHUFFLE_MT19937,
                                           0xFFEE /*seed*/),
    };
  };

  meta::File file{makeLayout(101)};
  file.physicalSize = 4096;                // optional scalar present
  file.secondaryLayout = makeLayout(201);  // optional struct (with nested variant) present
  meta::Inode inode{meta::InodeId{0x100}, meta::InodeData{.type = file, .nlink = 2}};
  readAndCompareSerdeObjectDump(inode);

  inode.asFile().physicalSize = std::nullopt;
  inode.asFile().secondaryLayout = std::nullopt;
  readAndCompareSerdeObjectDump(inode);
}

TEST(TestSerdeObjectReader, InodeDirectory) {
  meta::Directory dir;
  dir.parent = meta::InodeId{0xAA};
  dir.layout = meta::Layout{
      .tableId = meta::ChainTableId{2},
      .tableVersion = meta::ChainTableVersion{3},
      .chains = meta::Layout::ChainRange(1, meta::Layout::ChainRange::Shuffle::STD_SHUFFLE_MT19937, 0xEE),
  };
  dir.name = "testdir";
  dir.chainAllocCounter = 7;
  dir.lock = meta::Directory::Lock{ClientId::random()};

  meta::Inode inode{meta::InodeId{0x200}, meta::InodeData{.type = dir}};
  readAndCompareSerdeObjectDump(inode);

  inode.asDirectory().lock = std::nullopt;
  readAndCompareSerdeObjectDump(inode);
}

TEST(TestSerdeObjectReader, InodeSymlink) {
  meta::Inode inode{meta::InodeId{0x300}, meta::InodeData{.type = meta::Symlink{Path{"/a/b/c"}}}};
  readAndCompareSerdeObjectDump(inode);
}

TEST(TestSerdeObjectReader, IOResultError) {
  // the default lengthInfo holds an error: its value column must round-trip as null
  storage::IOResult ioResult;
  readAndCompareSerdeObjectDump(ioResult);
}

TEST(TestSerdeObjectReader, ColumnFilter) {
  storage::ChunkMeta chunkmeta{
      .chunkId = storage::ChunkId(3, 5),
      .updateVer = storage::ChunkVer(11),
      .commitVer = storage::ChunkVer(12),
      .checksum =
          storage::ChecksumInfo{
              .type = storage::ChecksumType::CRC32C,
              .value = 456,
          },
      .length = 512,
  };

  auto filter = includeColumns({"chunkId", "length"});
  const Path filePath{"TestSerdeObjectReader.ChunkMetaFiltered.parquet"};
  {
    SerdeWriterOptions options;
    options.columnFilter = filter;
    auto writer = SerdeObjectWriter<storage::ChunkMeta>::open(filePath, options);
    ASSERT_NE(writer, nullptr);
    *writer << chunkmeta << chunkmeta;
    ASSERT_TRUE(writer->close());
    ASSERT_EQ(writer->stats().rowsWritten, 2);
    ASSERT_GT(writer->stats().ioBytes, 0);
  }

  auto reader = SerdeObjectReader<storage::ChunkMeta>::open(filePath, filter);
  ASSERT_NE(reader, nullptr);
  ASSERT_EQ(reader->numRows(), 2);
  storage::ChunkMeta fromFile;
  *reader >> fromFile;
  ASSERT_TRUE(reader->ok());
  ASSERT_EQ(fromFile.chunkId.data(), chunkmeta.chunkId.data());
  ASSERT_EQ(fromFile.length, chunkmeta.length);
  // the filtered-out columns keep their default values
  ASSERT_EQ(uint32_t(fromFile.updateVer), 0);
  ASSERT_EQ(uint32_t(fromFile.checksum.value), 0);
}

struct FilterSkipTestRow {
  SERDE_STRUCT_FIELD(a, uint32_t{});
  SERDE_STRUCT_FIELD(opt, std::optional<uint32_t>{});
  SERDE_STRUCT_FIELD(b, uint32_t{});
};

TEST(TestSerdeObjectReader, ColumnFilterSkipsFilteredOptional) {
  // a filtered-out optional that is nullopt must not physically skip the
  // column of a later kept field
  auto filter = includeColumns({"a", "b"});
  const Path filePath{"TestSerdeObjectReader.FilterSkip.parquet"};
  {
    SerdeWriterOptions options;
    options.columnFilter = filter;
    auto writer = SerdeObjectWriter<FilterSkipTestRow>::open(filePath, options);
    ASSERT_NE(writer, nullptr);
    FilterSkipTestRow row{.a = 1, .opt = std::nullopt, .b = 2};
    *writer << row;
    row = {.a = 3, .opt = 7, .b = 4};
    *writer << row;
    ASSERT_TRUE(writer->close());
    ASSERT_EQ(writer->stats().rowsWritten, 2);
  }

  auto reader = SerdeObjectReader<FilterSkipTestRow>::open(filePath, filter);
  ASSERT_NE(reader, nullptr);
  FilterSkipTestRow fromFile;
  *reader >> fromFile;
  ASSERT_TRUE(reader->ok());
  ASSERT_EQ(fromFile.a, 1);
  ASSERT_EQ(fromFile.b, 2);
  ASSERT_FALSE(fromFile.opt.has_value());
  *reader >> fromFile;
  ASSERT_TRUE(reader->ok());
  ASSERT_EQ(fromFile.a, 3);
  ASSERT_EQ(fromFile.b, 4);
  ASSERT_FALSE(fromFile.opt.has_value());  // filtered out, not round-tripped
}

TEST(TestSerdeObjectReader, ColumnFilterForceKeepsVariantIndex) {
  // the variant ValIdx columns bypass the filter: without them the file
  // cannot be decoded
  auto filter = includeColumns({"id"});
  const Path filePath{"TestSerdeObjectReader.InodeVariantIdx.parquet"};
  meta::Inode dir{meta::InodeId{0x77}, meta::InodeData{.type = meta::Directory{}}};
  meta::Inode sym{meta::InodeId{0x78}, meta::InodeData{.type = meta::Symlink{Path{"/x"}}}};
  {
    SerdeWriterOptions options;
    options.columnFilter = filter;
    auto writer = SerdeObjectWriter<meta::Inode>::open(filePath, options);
    ASSERT_NE(writer, nullptr);
    *writer << dir << sym;
    ASSERT_TRUE(writer->close());
  }

  auto reader = SerdeObjectReader<meta::Inode>::open(filePath, filter);
  ASSERT_NE(reader, nullptr);
  meta::Inode fromFile;
  *reader >> fromFile;
  ASSERT_TRUE(reader->ok());
  ASSERT_EQ(fromFile.id.u64(), dir.id.u64());
  ASSERT_TRUE(fromFile.isDirectory());
  *reader >> fromFile;
  ASSERT_TRUE(reader->ok());
  ASSERT_EQ(fromFile.id.u64(), sym.id.u64());
  ASSERT_TRUE(fromFile.isSymlink());
}

struct BinaryStringTestRow {
  SERDE_STRUCT_FIELD(name, std::string{});
  SERDE_STRUCT_FIELD(optName, std::optional<std::string>{});
  SERDE_STRUCT_FIELD(text, std::string{});
};

TEST(TestSerdeObjectReader, BinaryStringColumns) {
  const Path filePath{"TestSerdeObjectReader.BinaryString.parquet"};
  const std::string nasty("a\0\xff\xc0\x80z", 6);
  std::vector<BinaryStringTestRow> rows{
      {.name = nasty, .optName = nasty, .text = "utf8"},
      {.name = "", .optName = std::nullopt, .text = "中文"},
  };
  {
    SerdeWriterOptions options;
    options.stringAsBinary = includeColumns({"name", "optName"});
    auto writer = SerdeObjectWriter<BinaryStringTestRow>::open(filePath, options);
    ASSERT_NE(writer, nullptr);
    for (const auto &row : rows) *writer << row;
    ASSERT_TRUE(writer->close());
  }

  // the reader picks the BINARY path from the file schema, no option needed
  auto reader = SerdeObjectReader<BinaryStringTestRow>::open(filePath);
  ASSERT_NE(reader, nullptr);
  for (const auto &expected : rows) {
    BinaryStringTestRow row;
    *reader >> row;
    ASSERT_TRUE(reader->ok());
    ASSERT_EQ(row.name, expected.name);
    ASSERT_EQ(row.optName, expected.optName);
    ASSERT_EQ(row.text, expected.text);
  }
}

TEST(TestSerdeObjectReader, UnmatchedColumnNames) {
  auto unmatched = unmatchedColumnNames<storage::ChunkMeta>({"chunkId", "length", "noSuchColumn"});
  ASSERT_EQ(unmatched.size(), 1);
  ASSERT_EQ(unmatched[0], "noSuchColumn");
}

TEST(TestSerdeObjectReader, IOResult) {
  storage::IOResult ioResult{
      1024U,
      storage::ChunkVer{1},
      storage::ChunkVer{2},
      storage::ChecksumInfo{storage::ChecksumType::CRC32C, 0xFFEEAABB},
      storage::ChainVer{123},
      storage::ETag("\x97\x1E\x86\xA8\x14\x92"
                    "c"
                    "\xEC"),
  };

  readAndCompareSerdeObjectDump(ioResult);
}

TEST(TestSerdeObjectReader, UpdateReq) {
  //   auto inline_data = std::vector<uint8_t>(10, 0xFF);
  storage::UpdateReq updateReq{
      .payload =
          {
              .offset = 123,
              .length = 456,
              .chunkSize = 789,
              .key =
                  storage::GlobalKey{
                      .vChainId =
                          storage::VersionedChainId{
                              .chainId = storage::ChainId{10001},
                              .chainVer = storage::ChainVer{2000},
                          },
                  },
              //   .rdmabuf = net::RDMARemoteBuf{},
              .updateVer = storage::ChunkVer{999},
              .updateType = storage::UpdateType::WRITE,
              .checksum =
                  storage::ChecksumInfo{
                      .type = storage::ChecksumType::CRC32C,
                      .value = 0xFFEEAABB,
                  },
              //   .inlinebuf = storage::UInt8Vector(inline_data.data(), inline_data.size()),
          },
      .tag =
          storage::MessageTag{
              ClientId::random(),
              storage::RequestId{101},
              storage::UpdateChannel{
                  .id = storage::ChannelId{1},
                  .seqnum = storage::ChannelSeqNum{1},
              },
          },
  };

  readAndCompareSerdeObjectDump(updateReq);
}

}  // namespace hf3fs::analytics
