#include <boost/filesystem.hpp>
#include <folly/logging/xlog.h>
#include <parquet/file_reader.h>
#include <set>
#include <stdexcept>

#include "analytics/SerdeObjectReader.h"
#include "analytics/StructuredTraceLog.h"
#include "common/monitor/ScopedMetricsWriter.h"
#include "fbs/meta/Schema.h"
#include "fbs/storage/Common.h"
#include "gc_worker/protocol/EventLog.h"
#include "meta/event/Event.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::analytics {

TEST(TestStructuredTraceLog, Open) {
  StructuredTraceLog<storage::StorageEventTrace>::Config config;
  config.set_enabled(true);
  StructuredTraceLog<storage::StorageEventTrace> traceLog(config);
  ASSERT_TRUE(traceLog.open());
}

TEST(TestStructuredTraceLog, Close) {
  StructuredTraceLog<storage::StorageEventTrace>::Config config;
  config.set_enabled(true);
  StructuredTraceLog<storage::StorageEventTrace> traceLog(config);
  ASSERT_TRUE(traceLog.open());
  traceLog.close();
}

TEST(TestStructuredTraceLog, MetaEventTrace) {
  StructuredTraceLog<meta::server::MetaEventTrace>::Config config;
  config.set_enabled(true);
  config.set_dump_interval(100_ms);
  StructuredTraceLog<meta::server::MetaEventTrace> traceLog(config);
  ASSERT_TRUE(traceLog.open());

  for (size_t loop = 0; loop < 100'000; loop++) {
    traceLog.append(meta::server::MetaEventTrace{
        .inodeId = meta::InodeId{loop},
        .entryName = std::to_string(loop),
        .client = ClientId::zero(),
    });
  }

  traceLog.close();
}

auto createStorageEventTrace(size_t id) {
  return storage::StorageEventTrace{.updateReq =
                                        storage::UpdateReq{
                                            .tag =
                                                storage::MessageTag{
                                                    ClientId::zero(),
                                                    storage::RequestId{id},
                                                    storage::UpdateChannel{
                                                        .id = storage::ChannelId{uint16_t(id)},
                                                        .seqnum = storage::ChannelSeqNum{id},
                                                    },
                                                },
                                        },
                                    .updateRes = storage::IOResult{
                                        uint32_t{100},
                                        storage::ChunkVer{1},
                                        storage::ChunkVer{1},
                                        storage::ChecksumInfo{},
                                        storage::ChainVer{1},
                                        storage::ETag("\x97\x1E\x86\xA8\x14\x92"
                                                      "c"
                                                      "\xEC"),
                                    }};
}

TEST(TestStructuredTraceLog, StorageEventTrace) {
  StructuredTraceLog<storage::StorageEventTrace>::Config config;
  config.set_enabled(true);
  config.set_dump_interval(100_ms);
  StructuredTraceLog<storage::StorageEventTrace> traceLog(config);
  ASSERT_TRUE(traceLog.open());

  for (size_t loop = 0; loop < 100'000; loop++) {
    traceLog.append(createStorageEventTrace(loop));
  }

  traceLog.close();
}

TEST(TestStructuredTraceLog, MultiThreadsAppend) {
  auto concurrency = std::min(std::thread::hardware_concurrency(), 64U);
  StructuredTraceLog<storage::StorageEventTrace>::Config config;
  config.set_enabled(true);
  config.set_max_num_writers(concurrency / 2);
  config.set_dump_interval(1_s);
  StructuredTraceLog<storage::StorageEventTrace> traceLog(config);
  ASSERT_TRUE(traceLog.open());

  std::vector<std::future<void>> tasks;

  for (size_t i = 0; i < concurrency; i++) {
    tasks.push_back(std::async(std::launch::async, [&traceLog]() {
      for (size_t loop = 0; loop < 100'000; loop++) {
        traceLog.append(createStorageEventTrace(loop));
      }
    }));
  }

  for (auto &t : tasks) t.wait();
  traceLog.close();
}

// mirrors StructuredTraceLog's private StructuredTrace wrapper so the trace files
// written by the log can be read back and verified
struct TraceMetaRow {
  SERDE_STRUCT_FIELD(timestamp, std::time_t{});
  SERDE_STRUCT_FIELD(hostname, String{});
};

template <typename T>
struct TraceRow {
  SERDE_STRUCT_FIELD(trace_meta, TraceMetaRow{});
  SERDE_STRUCT_FIELD(_, T{});
};

template <typename T>
std::vector<T> readAllTracePayloads(const Path &dir) {
  std::vector<Path> files;
  for (const auto &entry : boost::filesystem::recursive_directory_iterator(dir)) {
    if (entry.path().extension() == ".parquet") files.push_back(entry.path());
  }
  std::sort(files.begin(), files.end());
  EXPECT_FALSE(files.empty());

  std::vector<T> payloads;
  for (const auto &file : files) {
    auto reader = SerdeObjectReader<TraceRow<T>>::open(file);
    if (reader == nullptr) {
      ADD_FAILURE() << "cannot open trace file: " << file;
      continue;
    }
    TraceRow<T> row;
    while (*reader >> row) {
      EXPECT_GT(row.trace_meta.timestamp, 0);
      EXPECT_FALSE(row.trace_meta.hostname.empty());
      payloads.push_back(row._);
    }
    EXPECT_TRUE(reader->ok()) << "failed reading trace file: " << file;
  }
  return payloads;
}

// the default comparator is semantic equality; MetaEventTrace passes a binary one
// because meta::OpenFlags has no usable operator== for serde::equals
inline constexpr auto kSerdeEquals = [](const auto &a, const auto &b) { return serde::equals(a, b); };

template <typename T, typename EqualFn = decltype(kSerdeEquals)>
void appendAndVerifyTraces(const Path &dir, const std::vector<T> &traces, EqualFn equal = kSerdeEquals) {
  boost::filesystem::remove_all(dir);

  typename StructuredTraceLog<T>::Config config;
  config.set_enabled(true);
  config.set_trace_file_dir(dir);
  StructuredTraceLog<T> traceLog(config);
  ASSERT_TRUE(traceLog.open());
  for (const auto &trace : traces) traceLog.append(trace);
  traceLog.close();

  auto payloads = readAllTracePayloads<T>(dir);
  // close() appends one empty trailing trace per writer; its content is not compared
  // because default construction is not deterministic for all payloads (e.g. the
  // default ClientId in StorageEventTrace holds a random uuid)
  ASSERT_EQ(payloads.size(), traces.size() + 1);
  for (size_t i = 0; i < traces.size(); i++) {
    ASSERT_TRUE(equal(traces[i], payloads[i])) << "row " << i;
  }
}

TEST(TestStructuredTraceLog, MetaEventTraceRoundTrip) {
  std::string nastyName = "bad";
  nastyName += '\0';
  nastyName += '\xff';
  nastyName += "name";

  std::vector<meta::server::MetaEventTrace> traces;
  traces.push_back({});  // all defaults
  traces.push_back(meta::server::MetaEventTrace{
      .eventType = meta::server::Event::Type::Rename,
      .inodeId = meta::InodeId{0xFFFF'FFFF'FFFF'FFFF},
      .parentId = meta::InodeId{1},
      .entryName = nastyName,  // embedded NUL + invalid utf8 must round-trip untouched
      .dstEntryName = "gbk\xd6\xd0\xce\xc4.log",
      .client = ClientId::random(),
      .inodeType = meta::InodeType::Symlink,
      .nlink = uint16_t{65535},
      .length = ~0ULL,
      .recursiveRemove = true,
      .removedChunks = size_t{1234567},
      .symLinkTarget = Path{"/a/\xff/c"},
      .origPath = Path{"rel/path with space/\xc0\x80"},
      .requestId = Uuid::random(),
      .extraInfo = std::string(64 << 10, 'x'),
  });

  // binary comparison: content rows contain no types with indeterminate bytes
  const Path dir{"TestTraceRoundTrip.meta"};
  appendAndVerifyTraces(dir, traces, [](const auto &a, const auto &b) {
    return serde::serialize(a) == serde::serialize(b);
  });

  // names and paths are BINARY columns (no UTF-8 annotation) so strict UTF-8 readers accept
  // the files; other string columns keep the STRING annotation. Every declared column must
  // exist, so a field rename cannot silently turn it back into STRING.
  const auto names = meta::server::MetaEventTrace::traceBinaryColumns();
  const std::set<std::string> binaryColumns(names.begin(), names.end());
  for (const auto &entry : boost::filesystem::recursive_directory_iterator(dir)) {
    if (entry.path().extension() != ".parquet") continue;
    auto fileReader = parquet::ParquetFileReader::OpenFile(entry.path().string());
    const auto *schema = fileReader->metadata()->schema();
    size_t seen = 0;
    for (int i = 0; i < schema->num_columns(); i++) {
      const auto *column = schema->Column(i);
      if (column->physical_type() != parquet::Type::BYTE_ARRAY) continue;
      const bool binary = binaryColumns.contains(column->name());
      seen += binary;
      ASSERT_EQ(column->converted_type(), binary ? parquet::ConvertedType::NONE : parquet::ConvertedType::UTF8)
          << column->name();
    }
    ASSERT_EQ(seen, binaryColumns.size());
  }
}

TEST(TestStructuredTraceLog, GcDeletePreservesBinaryVersion) {
  using gc_worker::server::GcWorkerEventTrace;
  std::vector<GcWorkerEventTrace> traces{GcWorkerEventTrace{.blobId = storage::ChunkId(std::string("b\0x", 3)),
                                                            .numDeleted = 1,
                                                            .etag = storage::ETag(std::string("a\0\xff", 3))}};
  appendAndVerifyTraces(Path{"TestTraceRoundTrip.gc"}, traces);
}

TEST(TestStructuredTraceLog, StorageEventTraceRoundTrip) {
  const storage::IOResult okResult{
      4096U,
      storage::ChunkVer{7},
      storage::ChunkVer{8},
      storage::ChecksumInfo{.type = storage::ChecksumType::CRC32C, .value = 0xDEADBEEF},
      storage::ChainVer{9},
  };
  const storage::IOResult errResult{makeError(StatusCode::kInvalidArg, "chunk gone")};

  std::vector<storage::StorageEventTrace> traces;
  traces.push_back({});  // all three results hold the default error: null value columns
  traces.push_back(
      storage::StorageEventTrace{
          .clusterId = "test-cluster",
          .nodeId = flat::NodeId{3},
          .targetId = storage::TargetId{5},
          .updateReq =
              storage::UpdateReq{
                  .payload =
                      storage::UpdateIO{
                          .offset = 4096,
                          .length = 512,
                          .chunkSize = 1u << 20,
                          .key =
                              storage::GlobalKey{
                                  .vChainId = storage::VersionedChainId{storage::ChainId{11}, storage::ChainVer{2}},
                                  .chunkId = storage::ChunkId(42, 7),
                              },
                          .updateVer = storage::ChunkVer{3},
                          .updateType = storage::UpdateType::WRITE,
                          .checksum = storage::ChecksumInfo{.type = storage::ChecksumType::CRC32C, .value = 123},
                      },
                  .tag = storage::MessageTag{ClientId::zero(), storage::RequestId{99}},
                  .retryCount = 2,
                  .userInfo = flat::UserInfo(flat::Uid{1000}, flat::Gid{1000}, {flat::Gid{4}, flat::Gid{5}}, "tok"),
                  .featureFlags = 7,
              },
          .updateRes = okResult,
          .forwardRes = errResult,  // ok and error results mixed in one row
          .commitIO =
              storage::CommitIO{
                  .key =
                      storage::GlobalKey{
                          .vChainId = storage::VersionedChainId{storage::ChainId{11}, storage::ChainVer{2}},
                          .chunkId = storage::ChunkId(42, 7),
                      },
                  .commitVer = storage::ChunkVer{8},
                  .isSyncing = true,
              },
          .commitRes = okResult,
      });

  appendAndVerifyTraces(Path{"TestTraceRoundTrip.storage"}, traces);
}

// a hypothetical future trace payload: optionals, variants (nested in Inode) and
// results must survive the full trace log lifecycle without crashing the process
struct FancyTracePayload {
  SERDE_STRUCT_FIELD(id, uint64_t{});
  SERDE_STRUCT_FIELD(inode, meta::Inode{});
  SERDE_STRUCT_FIELD(note, std::optional<std::string>{});
  SERDE_STRUCT_FIELD(count, std::optional<uint32_t>{});
  SERDE_STRUCT_FIELD(outcome, Result<uint32_t>{0});
};

// a payload whose serialization throws: appending it must not crash the server
struct ThrowingSerdeField {
  SERDE_STRUCT_FIELD(v, uint32_t{});

 public:
  std::string serdeToReadable() const { throw std::runtime_error("serde boom"); }
  static Result<ThrowingSerdeField> serdeFromReadable(const std::string &) { return ThrowingSerdeField{}; }
};

struct ThrowingTracePayload {
  SERDE_STRUCT_FIELD(f, ThrowingSerdeField{});
};

TEST(TestStructuredTraceLog, OptionalVariantPayloadRoundTrip) {
  auto makeLayout = [](uint32_t baseIndex) {
    return meta::Layout{
        .tableId = meta::ChainTableId{1},
        .tableVersion = meta::ChainTableVersion{1},
        .chains = meta::Layout::ChainRange(baseIndex,
                                           meta::Layout::ChainRange::Shuffle::STD_SHUFFLE_MT19937,
                                           0xFFEE /*seed*/),
    };
  };

  meta::File fullFile{makeLayout(101)};
  fullFile.physicalSize = 4096;                // optional scalar engaged
  fullFile.secondaryLayout = makeLayout(201);  // optional struct with nested variant engaged

  meta::File bareFile{makeLayout(102)};  // all optionals nullopt

  meta::Directory dir;
  dir.parent = meta::InodeId{0xAA};
  dir.layout = makeLayout(103);
  dir.name = "testdir";
  dir.lock = meta::Directory::Lock{ClientId::random()};  // optional struct engaged

  std::vector<FancyTracePayload> traces;
  traces.push_back(FancyTracePayload{
      .id = 1,
      .inode = meta::Inode{meta::InodeId{0x100}, meta::InodeData{.type = fullFile, .nlink = 2}},
      .note = "hello",
      .count = 42,
      .outcome = 777U,
  });
  traces.push_back(FancyTracePayload{
      .id = 2,
      .inode = meta::Inode{meta::InodeId{0x200}, meta::InodeData{.type = bareFile}},
      .note = std::nullopt,
      .count = std::nullopt,
      .outcome = makeError(StatusCode::kInvalidArg, "boom"),
  });
  traces.push_back(FancyTracePayload{
      .id = 3,
      .inode = meta::Inode{meta::InodeId{0x300}, meta::InodeData{.type = dir}},
      .note = "",
      .count = 0,
      .outcome = 0U,
  });
  traces.push_back(FancyTracePayload{
      .id = 4,
      .inode = meta::Inode{meta::InodeId{0x400}, meta::InodeData{.type = meta::Symlink{Path{"/x/y"}}}},
  });
  traces.push_back(FancyTracePayload{
      .id = 5,
      // default layout: the chains variant holds the (field-less) Empty alternative
      .inode = meta::Inode{meta::InodeId{0x500}, meta::InodeData{.type = meta::File{meta::Layout{}}}},
  });

  appendAndVerifyTraces(Path{"TestTraceRoundTrip.fancy"}, traces);
}

TEST(TestStructuredTraceLog, SerdeExceptionDoesNotCrash) {
  // writer level: the exception is swallowed and the writer turns not-ok
  {
    auto writer = SerdeObjectWriter<ThrowingTracePayload>::open("TestTraceThrowing.parquet");
    ASSERT_NE(writer, nullptr);
    *writer << ThrowingTracePayload{};
    ASSERT_FALSE(writer->ok());
  }

  // trace log level: append must not throw into the calling (server) thread,
  // the log disables itself instead
  const Path dir{"TestTraceRoundTrip.throwing"};
  boost::filesystem::remove_all(dir);
  StructuredTraceLog<ThrowingTracePayload>::Config config;
  config.set_enabled(true);
  config.set_trace_file_dir(dir);
  StructuredTraceLog<ThrowingTracePayload> traceLog(config);
  ASSERT_TRUE(traceLog.open());
  traceLog.append(ThrowingTracePayload{});
  traceLog.append(ThrowingTracePayload{});  // no-op: the log disabled itself
  traceLog.close();
}

TEST(TestStructuredTraceLog, MultiThreadsNewEntry) {
  auto concurrency = std::min(std::thread::hardware_concurrency(), 64U);
  StructuredTraceLog<storage::StorageEventTrace>::Config config;
  config.set_enabled(true);
  config.set_max_num_writers(concurrency);
  config.set_dump_interval(1_s);
  StructuredTraceLog<storage::StorageEventTrace> traceLog(config);
  ASSERT_TRUE(traceLog.open());

  std::vector<std::future<void>> tasks;
  monitor::LatencyRecorder latRecorder("TestStructuredTraceLog");

  for (size_t i = 0; i < concurrency; i++) {
    tasks.push_back(std::async(std::launch::async, [&traceLog, &latRecorder]() {
      for (size_t loop = 0; loop < 100; loop++) {
        auto entry = traceLog.newEntry(createStorageEventTrace(loop));
        entry.reset();
      }
      for (size_t loop = 0; loop < 100'000; loop++) {
        monitor::ScopedLatencyWriter latWriter(latRecorder);
        auto entry = traceLog.newEntry(createStorageEventTrace(loop));
        entry.reset();
      }
    }));
  }

  for (auto &t : tasks) t.wait();
  traceLog.close();

  std::vector<monitor::Sample> samples;
  latRecorder.collect(samples);
  for (const auto &s : samples) {
    XLOGF(WARN, "latency: {}", s.dist());
  }
}

}  // namespace hf3fs::analytics
