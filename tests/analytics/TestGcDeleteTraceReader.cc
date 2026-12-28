#include <boost/filesystem.hpp>

#include "analytics/StructuredTraceLog.h"
#include "gc_worker/protocol/GcDeleteTraceReader.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::gc_worker::server {
namespace {

static_assert(analytics::WithTraceBinaryColumns<GcWorkerEventTrace>);

TEST(GcDeleteTraceReader, RetriesOpenWriterAndIgnoresEmptyOrUnversionedRows) {
  folly::test::TemporaryDirectory tmp;
  const Path dir{tmp.path().string()};
  using TraceLog = analytics::StructuredTraceLog<GcWorkerEventTrace>;
  TraceLog::Config config;
  config.set_enabled(true);
  config.set_trace_file_dir(dir);
  TraceLog trace(config);
  ASSERT_TRUE(trace.open());

  GcWorkerEventTrace event{.nodeId = flat::NodeId(4),
                           .chainId = flat::ChainId(5),
                           .blobId = storage::ChunkId(std::string("a\0b\xffZ", 5)),
                           .numDeleted = 1,
                           .etag = std::string("\0\xff", 2)};
  trace.append(event);
  auto old = event;
  old.etag.clear();
  trace.append(old);
  auto aggregate = event;
  aggregate.numDeleted = 2;
  trace.append(aggregate);
  auto replacement = event;
  replacement.etag = "next";
  trace.append(replacement);

  Path file;
  for (const auto &entry : boost::filesystem::recursive_directory_iterator(dir)) {
    if (entry.path().extension() == ".parquet") file = entry.path();
  }
  ASSERT_FALSE(file.empty());
  std::vector<GcWorkerEventTrace> seen;
  auto receive = [&](const auto &row) { seen.push_back(row); };
  ASSERT_ERROR(consumeGcDeleteTrace(file, receive), StatusCode::kIOError);
  EXPECT_TRUE(seen.empty());
  trace.close();

  ASSERT_RESULT_EQ(2u, consumeGcDeleteTrace(file, receive));
  ASSERT_EQ(seen.size(), 2u);
  EXPECT_TRUE(serde::equals(seen[0], event));
  EXPECT_TRUE(serde::equals(seen[1], replacement));

  boost::filesystem::resize_file(file, boost::filesystem::file_size(file) - 1);
  ASSERT_ERROR(consumeGcDeleteTrace(file, receive), StatusCode::kIOError);
  EXPECT_EQ(seen.size(), 2u);
}

// Same on-disk columns, with raw fields to inject values the real writer
// would never generate. The field filter can reproduce the pre-ETag schema.
struct RawHeader {
  SERDE_STRUCT_FIELD(timestamp, int64_t{1});
  SERDE_STRUCT_FIELD(hostname, std::string{"test"});
};

struct RawDelete {
  SERDE_STRUCT_FIELD(trace_meta, RawHeader{});
  SERDE_STRUCT_FIELD(nodeId, uint32_t{4});
  SERDE_STRUCT_FIELD(eventType, int32_t{0});
  SERDE_STRUCT_FIELD(chainId, uint32_t{5});
  SERDE_STRUCT_FIELD(blobId, std::string{"41"});
  SERDE_STRUCT_FIELD(numDeleted, uint32_t{1});
  SERDE_STRUCT_FIELD(etag, std::string{"01"});
};

TEST(GcDeleteTraceReader, SkipsLegacyAndRejectsOtherColumnLayouts) {
  folly::test::TemporaryDirectory tmp;
  const Path dir{tmp.path().string()};
  auto writeFiltered = [&](const Path &file, const std::string &name) {
    analytics::SerdeWriterOptions options;
    options.columnFilter = analytics::excludeColumns({name});
    auto writer = analytics::SerdeObjectWriter<RawDelete>::open(file, options);
    ASSERT_TRUE(writer);
    *writer << RawDelete{};
    ASSERT_TRUE(writer->close());
  };
  auto unexpected = [](const auto &) { ADD_FAILURE() << "unexpected GC delete"; };
  writeFiltered(dir / "legacy.parquet", "etag");
  ASSERT_RESULT_EQ(0u, consumeGcDeleteTrace(dir / "legacy.parquet", unexpected));
  writeFiltered(dir / "other.parquet", "nodeId");
  ASSERT_ERROR(consumeGcDeleteTrace(dir / "other.parquet", unexpected), StatusCode::kInvalidFormat);
}

TEST(GcDeleteTraceReader, RejectsMalformedTailBeforeDeliveringEarlierRows) {
  folly::test::TemporaryDirectory tmp;
  const Path file = Path{tmp.path().string()} / "bad.parquet";
  analytics::SerdeWriterOptions options;
  options.stringAsBinary = analytics::includeColumns({"etag"});
  auto writer = analytics::SerdeObjectWriter<RawDelete>::open(file, options);
  ASSERT_TRUE(writer);
  *writer << RawDelete{};
  *writer << RawDelete{.blobId = "1x"};
  ASSERT_TRUE(writer->close());
  auto unexpected = [](const auto &) { ADD_FAILURE() << "partially applied bad file"; };
  ASSERT_ERROR(consumeGcDeleteTrace(file, unexpected), StatusCode::kDataCorruption);
}

}  // namespace
}  // namespace hf3fs::gc_worker::server
