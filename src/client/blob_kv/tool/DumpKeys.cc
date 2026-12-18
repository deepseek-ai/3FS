#include "client/blob_kv/tool/DumpKeys.h"

#include <algorithm>
#include <arrow/builder.h>
#include <arrow/io/file.h>
#include <arrow/record_batch.h>
#include <arrow/table_builder.h>
#include <cstring>
#include <folly/experimental/coro/Collect.h>
#include <fstream>
#include <parquet/arrow/writer.h>
#include <unistd.h>

#include "client/blob_kv/BlobKVClient.h"

namespace hf3fs::blob_kv::tool {
namespace {

constexpr uint64_t kPageRpcTimeoutUs = 30'000'000;
// Each open chain file buffers one compressed row group; bound it for wide concurrency.
constexpr int64_t kRowGroupRows = 1 << 17;
// Names, in a table's output directory, the options that shaped every file's rows and columns.
constexpr std::string_view kOptionsFile = "_dump_options";
// Bump when the columns change, so a newer tool does not resume an older layout.
constexpr uint32_t kDumpFormat = 2;

auto arrowError(const arrow::Status &status, std::string_view step) {
  return makeError(StatusCode::kIOError, fmt::format("Parquet {}: {}", step, status.ToString()));
}

// Resumed chains are skipped unread, so every shard and rerun writing a directory must use the same options. The first
// to arrive records them, published by link() so no shard reads a partial file; the others compare.
Result<Void> claimDirectory(const std::filesystem::path &dir, Uuid table, const DumpKeysOptions &options) {
  const std::string expected = fmt::format("format={} table={} live_only={} internal_columns={}\n",
                                           kDumpFormat,
                                           table,
                                           options.liveOnly,
                                           options.internalColumns);
  const auto path = dir / kOptionsFile;
  const auto partial = dir / fmt::format("{}.{}.tmp", kOptionsFile, Uuid::random());
  if (!(std::ofstream(partial) << expected)) {
    return makeError(StatusCode::kIOError, fmt::format("Write {}", partial.string()));
  }
  std::error_code linkError;
  std::filesystem::create_hard_link(partial, path, linkError);
  std::error_code ignored;
  std::filesystem::remove(partial, ignored);
  if (!linkError) {
    // The first shard: chain files already here come from a dump that recorded no options.
    std::error_code listError;
    for (std::filesystem::directory_iterator it(dir, listError), end; !listError && it != end;
         it.increment(listError)) {
      if (it->path().extension() == ".parquet") {
        std::filesystem::remove(path, ignored);  // Or the next run would take that dump for this one.
        return makeError(
            StatusCode::kInvalidArg,
            fmt::format("{} holds a dump without {}; use a new output directory", dir.string(), kOptionsFile));
      }
    }
    if (!listError) return Void{};
    return makeError(StatusCode::kIOError, fmt::format("List {}: {}", dir.string(), listError.message()));
  }
  if (linkError != std::errc::file_exists) {
    return makeError(StatusCode::kIOError, fmt::format("Create {}: {}", path.string(), linkError.message()));
  }
  std::ifstream input(path);
  const std::string written{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
  if (written != expected) {
    return makeError(StatusCode::kInvalidArg,
                     fmt::format("{} holds a dump with {}, not {}; use a new output directory",
                                 dir.string(),
                                 written.empty() ? "unreadable options" : written,
                                 expected));
  }
  return Void{};
}

// KeyRecords above the inline threshold are listed without their values.
bool isInlineRecord(const storage::ChunkMeta &meta) {
  return !meta.inlineData.empty() && meta.inlineData.size() == meta.length;
}

// Column order of metaSchema(); the public columns come first, so they alone are a prefix of the full schema.
enum Column : int {
  kKey,
  // From the decoded KeyRecord; null when decode_error is set.
  kTombstone,
  kValueSize,
  kCrc32,
  kCreateTs,
  kTags,
  kDecodeError,
  // Internal: from the listed SSD record.
  kChainId,
  kRecordBytes,
  kInlineRecord,
  kStorageMtime,
  kEtag,
  kUpdateVer,
  kCommitVer,
  kChunkState,
  // Internal: from the decoded KeyRecord; null when decode_error is set.
  kInlineValue,
  kChunkChainTableId,
  kChunkChainTableVersion,
  kLocations,
};
constexpr int kPublicColumnCount = kDecodeError + 1;

const std::shared_ptr<arrow::Schema> &metaSchema(bool internalColumns) {
  static const auto timestamp = arrow::timestamp(arrow::TimeUnit::MICRO, "UTC");
  static const auto location = arrow::struct_({arrow::field("chunk_uuid", arrow::binary(), false),
                                               arrow::field("offset", arrow::uint64(), false),
                                               arrow::field("size", arrow::uint64(), false)});
  static const auto internal = arrow::schema({
      arrow::field("key", arrow::binary(), false),
      arrow::field("tombstone", arrow::boolean()),
      arrow::field("value_size", arrow::uint64()),
      arrow::field("crc32", arrow::uint32()),
      arrow::field("create_ts", timestamp),
      arrow::field("tags", arrow::map(arrow::binary(), arrow::binary())),
      arrow::field("decode_error", arrow::utf8()),
      arrow::field("chain_id", arrow::uint32(), false),
      arrow::field("record_bytes", arrow::uint32(), false),
      arrow::field("inline_record", arrow::boolean(), false),
      arrow::field("storage_mtime", timestamp, false),
      arrow::field("etag", arrow::binary(), false),
      arrow::field("update_ver", arrow::uint32(), false),
      arrow::field("commit_ver", arrow::uint32(), false),
      arrow::field("chunk_state", arrow::uint8(), false),
      arrow::field("inline_value", arrow::boolean()),
      arrow::field("chunk_chain_table_id", arrow::uint32()),
      arrow::field("chunk_chain_table_version", arrow::uint32()),
      arrow::field("locations", arrow::list(arrow::field("item", location, false))),
  });
  static const auto pub =
      arrow::schema(std::vector<std::shared_ptr<arrow::Field>>(internal->fields().begin(),
                                                               internal->fields().begin() + kPublicColumnCount));
  return internalColumns ? internal : pub;
}

template <typename T>
T &field(arrow::RecordBatchBuilder &builder, Column column) {
  return *builder.GetFieldAs<T>(column);
}

arrow::Status appendBinary(arrow::BinaryBuilder &builder, std::string_view bytes) {
  return builder.Append(bytes.data(), bytes.size());
}

arrow::Status appendRecord(arrow::RecordBatchBuilder &builder,
                           const ValidatedKeyRecord &decoded,
                           bool internalColumns) {
  const auto &record = decoded.record;
  ARROW_RETURN_NOT_OK(field<arrow::BooleanBuilder>(builder, kTombstone).Append(record.tombstone));
  ARROW_RETURN_NOT_OK(field<arrow::UInt64Builder>(builder, kValueSize).Append(decoded.logicalSize));
  ARROW_RETURN_NOT_OK(field<arrow::UInt32Builder>(builder, kCrc32).Append(record.crc32));
  ARROW_RETURN_NOT_OK(
      field<arrow::TimestampBuilder>(builder, kCreateTs).Append(static_cast<int64_t>(record.createTimestampUs)));
  auto &tags = field<arrow::MapBuilder>(builder, kTags);
  ARROW_RETURN_NOT_OK(tags.Append());
  for (const auto &[name, value] : record.tags) {
    ARROW_RETURN_NOT_OK(appendBinary(static_cast<arrow::BinaryBuilder &>(*tags.key_builder()), name));
    ARROW_RETURN_NOT_OK(appendBinary(static_cast<arrow::BinaryBuilder &>(*tags.item_builder()), value));
  }
  ARROW_RETURN_NOT_OK(field<arrow::StringBuilder>(builder, kDecodeError).AppendNull());
  if (!internalColumns) return arrow::Status::OK();
  ARROW_RETURN_NOT_OK(field<arrow::BooleanBuilder>(builder, kInlineValue).Append(record.isInlineValue()));
  ARROW_RETURN_NOT_OK(
      field<arrow::UInt32Builder>(builder, kChunkChainTableId).Append(static_cast<uint32_t>(record.chunkChainTableId)));
  ARROW_RETURN_NOT_OK(field<arrow::UInt32Builder>(builder, kChunkChainTableVersion)
                          .Append(static_cast<uint32_t>(record.chunkChainTableVersion)));
  auto &locations = field<arrow::ListBuilder>(builder, kLocations);
  auto &location = static_cast<arrow::StructBuilder &>(*locations.value_builder());
  ARROW_RETURN_NOT_OK(locations.Append());
  for (const auto &part : record.locations) {
    ARROW_RETURN_NOT_OK(location.Append());
    ARROW_RETURN_NOT_OK(appendBinary(static_cast<arrow::BinaryBuilder &>(*location.field_builder(0)), part.chunkUuid));
    ARROW_RETURN_NOT_OK(static_cast<arrow::UInt64Builder &>(*location.field_builder(1)).Append(uint64_t(part.offset)));
    ARROW_RETURN_NOT_OK(static_cast<arrow::UInt64Builder &>(*location.field_builder(2)).Append(uint64_t(part.size)));
  }
  return arrow::Status::OK();
}

arrow::Status appendUndecoded(arrow::RecordBatchBuilder &builder, const Status &error, bool internalColumns) {
  for (int column = kTombstone; column < kDecodeError; ++column) {
    ARROW_RETURN_NOT_OK(builder.GetField(column)->AppendNull());
  }
  ARROW_RETURN_NOT_OK(field<arrow::StringBuilder>(builder, kDecodeError).Append(error.describe()));
  if (!internalColumns) return arrow::Status::OK();
  for (int column = kInlineValue; column <= kLocations; ++column) {
    ARROW_RETURN_NOT_OK(builder.GetField(column)->AppendNull());
  }
  return arrow::Status::OK();
}

arrow::Status appendRow(arrow::RecordBatchBuilder &builder,
                        flat::ChainId chain,
                        const storage::ChunkMeta &meta,
                        std::string_view key,
                        const Result<ValidatedKeyRecord> &decoded,
                        bool internalColumns) {
  ARROW_RETURN_NOT_OK(appendBinary(field<arrow::BinaryBuilder>(builder, kKey), key));
  // Keep undecodable records visible instead of failing the whole chain.
  ARROW_RETURN_NOT_OK(decoded ? appendRecord(builder, *decoded, internalColumns)
                              : appendUndecoded(builder, decoded.error(), internalColumns));
  if (!internalColumns) return arrow::Status::OK();
  ARROW_RETURN_NOT_OK(field<arrow::UInt32Builder>(builder, kChainId).Append(chain.toUnderType()));
  ARROW_RETURN_NOT_OK(field<arrow::UInt32Builder>(builder, kRecordBytes).Append(meta.length));
  ARROW_RETURN_NOT_OK(field<arrow::BooleanBuilder>(builder, kInlineRecord).Append(isInlineRecord(meta)));
  ARROW_RETURN_NOT_OK(field<arrow::TimestampBuilder>(builder, kStorageMtime).Append(meta.timestamp.toMicroseconds()));
  ARROW_RETURN_NOT_OK(appendBinary(field<arrow::BinaryBuilder>(builder, kEtag), meta.etag.inner));
  ARROW_RETURN_NOT_OK(field<arrow::UInt32Builder>(builder, kUpdateVer).Append(meta.updateVer.toUnderType()));
  ARROW_RETURN_NOT_OK(field<arrow::UInt32Builder>(builder, kCommitVer).Append(meta.commitVer.toUnderType()));
  ARROW_RETURN_NOT_OK(field<arrow::UInt8Builder>(builder, kChunkState).Append(static_cast<uint8_t>(meta.chunkState)));
  return arrow::Status::OK();
}

// Runs blocking Parquet work on the write executor, then resumes on the caller's executor.
template <typename F>
CoTask<std::invoke_result_t<F &>> runOn(folly::Executor::KeepAlive<> executor, F f) {
  auto task = [](F &f) -> CoTask<std::invoke_result_t<F &>> { co_return f(); }(f);
  co_return co_await std::move(task).scheduleOn(std::move(executor));
}

class MetaFile {
 public:
  static Result<MetaFile> open(const std::filesystem::path &path, bool internalColumns) {
    auto stream = arrow::io::FileOutputStream::Open(path.string());
    if (!stream.ok()) return arrowError(stream.status(), "open " + path.string());
    parquet::WriterProperties::Builder properties;
    // Keys are unique, so a dictionary would only cost memory.
    properties.compression(parquet::Compression::ZSTD)->disable_dictionary()->max_row_group_length(kRowGroupRows);
    const auto &schema = metaSchema(internalColumns);
    auto writer = parquet::arrow::FileWriter::Open(*schema, arrow::default_memory_pool(), *stream, properties.build());
    if (!writer.ok()) return arrowError(writer.status(), "create writer " + path.string());
    auto builder = arrow::RecordBatchBuilder::Make(schema, arrow::default_memory_pool());
    if (!builder.ok()) return arrowError(builder.status(), "create batch builder");
    return MetaFile(std::move(*stream), std::move(*writer), std::move(*builder), internalColumns);
  }

  // `external` holds, in page order, the reads of page records that are not inline; a key
  // not found there was removed after listing and is skipped.
  Result<uint64_t> append(flat::ChainId chain,
                          std::span<const storage::ChunkMeta> page,
                          std::span<const KeyStore::ReadResult> external,
                          const TableConfig &config,
                          bool liveOnly) {
    uint64_t rows = 0;
    auto next = external.begin();
    for (const auto &meta : page) {
      std::string_view record = meta.inlineData;
      if (!isInlineRecord(meta)) {
        const auto &read = *next++;
        if (!read.found) continue;
        record = {reinterpret_cast<const char *>(read.data.data()), read.data.size()};
      }
      auto key = parseListedMetaChunkKey(meta.chunkId);
      RETURN_ON_ERROR(key);
      auto decoded = decodeKeyRecord(record, config);
      if (liveOnly && decoded && decoded->record.tombstone) continue;
      auto status = appendRow(*builder_, chain, meta, *key, decoded, internalColumns_);
      if (!status.ok()) return arrowError(status, "append row");
      ++rows;
    }
    auto batch = builder_->Flush();
    if (!batch.ok()) return arrowError(batch.status(), "finish batch");
    if (auto status = writer_->WriteRecordBatch(**batch); !status.ok()) return arrowError(status, "write batch");
    return rows;
  }

  Result<Void> close() {
    if (auto status = writer_->Close(); !status.ok()) return arrowError(status, "close writer");
    // Rerun skips renamed files, so their data must survive a crash.
    if (::fsync(stream_->file_descriptor()) != 0) {
      return makeError(StatusCode::kIOError, fmt::format("fsync meta dump: {}", std::strerror(errno)));
    }
    if (auto status = stream_->Close(); !status.ok()) return arrowError(status, "close file");
    return Void{};
  }

 private:
  MetaFile(std::shared_ptr<arrow::io::FileOutputStream> stream,
           std::unique_ptr<parquet::arrow::FileWriter> writer,
           std::unique_ptr<arrow::RecordBatchBuilder> builder,
           bool internalColumns)
      : stream_(std::move(stream)),
        writer_(std::move(writer)),
        builder_(std::move(builder)),
        internalColumns_(internalColumns) {}

  std::shared_ptr<arrow::io::FileOutputStream> stream_;
  std::unique_ptr<parquet::arrow::FileWriter> writer_;
  std::unique_ptr<arrow::RecordBatchBuilder> builder_;
  bool internalColumns_;
};

Result<Deadline> pageDeadline(Deadline deadline) {
  if (deadline.expired()) return makeError(deadlineExceeded("key dump page"));
  const auto remaining = deadline.remaining();
  return Deadline::fromTimeout(remaining ? std::min(kPageRpcTimeoutUs, static_cast<uint64_t>(remaining->asUs().count()))
                                         : kPageRpcTimeoutUs);
}

CoTryTask<uint64_t> appendChain(KeyStore &keyStore,
                                Uuid table,
                                flat::ChainId chain,
                                MetaFile &file,
                                const TableConfig &config,
                                const DumpKeysOptions &options,
                                Deadline deadline,
                                folly::Executor::KeepAlive<> writeExecutor) {
  const auto [begin, tableEnd] = metaChunkRangeForTable(table);
  const auto user = Client::makeUserInfo();
  std::optional<ChunkId> end;
  uint64_t keys = 0;
  while (true) {
    auto rpcDeadline = pageDeadline(deadline);
    CO_RETURN_ON_ERROR(rpcDeadline);
    KeyStore::ListOp op{.chainId = chain,
                        .chunkIdBegin = begin,
                        .chunkIdEnd = end.value_or(tableEnd),
                        .maxResults = options.pageSize};
    CO_RETURN_ON_ERROR(co_await keyStore.listChunks({&op, 1}, user, *rpcDeadline));
    if (!op.status) co_return makeError(std::move(op.status));
    std::vector<ChunkId> external;
    for (const auto &meta : op.results) {
      if (!isInlineRecord(meta)) external.push_back(meta.chunkId);
    }
    std::vector<KeyStore::ReadResult> reads;
    if (!external.empty()) {
      auto read = co_await keyStore.batchRead(table, external, user, *rpcDeadline);
      CO_RETURN_ON_ERROR(read);
      reads = std::move(*read);
    }
    for (auto &read : reads) {
      // Not found means removed after listing; the dump is an observation, not a snapshot.
      if (!read.found && read.status.code() != StorageClientCode::kChunkNotFound) {
        co_return makeError(std::move(read.status));
      }
    }
    auto rows =
        co_await runOn(writeExecutor, [&] { return file.append(chain, op.results, reads, config, options.liveOnly); });
    CO_RETURN_ON_ERROR(rows);
    keys += *rows;
    if (!op.moreChunksInRange) break;
    end = op.results.back().chunkId;
  }
  co_return keys;
}

CoTryTask<uint64_t> writeChain(KeyStore &keyStore,
                               Uuid table,
                               flat::ChainId chain,
                               const std::filesystem::path &path,
                               const TableConfig &config,
                               const DumpKeysOptions &options,
                               Deadline deadline,
                               folly::Executor::KeepAlive<> writeExecutor) {
  std::optional<MetaFile> file;
  CO_RETURN_ON_ERROR(co_await runOn(writeExecutor, [&]() -> Result<Void> {
    auto opened = MetaFile::open(path, options.internalColumns);
    RETURN_ON_ERROR(opened);
    file.emplace(std::move(*opened));
    return Void{};
  }));
  auto keys = co_await appendChain(keyStore, table, chain, *file, config, options, deadline, writeExecutor);
  // Destroying an open writer flushes it, so failed files are also dropped on the writer thread.
  auto closed = co_await runOn(writeExecutor, [&]() -> Result<Void> {
    auto result = keys ? file->close() : Result<Void>(Void{});
    file.reset();
    return result;
  });
  CO_RETURN_ON_ERROR(keys);
  CO_RETURN_ON_ERROR(closed);
  co_return keys;
}

}  // namespace

Result<Void> DumpKeysOptions::validate() const {
  if (outputDir.empty() || !pageSize || pageSize > kMaxTableScanPageSize || !chainConcurrency ||
      chainConcurrency > kMaxDumpChainConcurrency || !timeoutUs || !shardCount || shardIndex >= shardCount) {
    return makeError(StatusCode::kInvalidArg,
                     fmt::format("Key dump requires an output directory, page size 1..{}, chain concurrency 1..{}, "
                                 "a nonzero timeout and shard index below shard count",
                                 kMaxTableScanPageSize,
                                 kMaxDumpChainConcurrency));
  }
  return Void{};
}

CoTryTask<DumpKeysResult> dumpTableKeys(KeyStore &keyStore,
                                        Uuid table,
                                        TableConfig config,
                                        DumpKeysOptions options,
                                        folly::Executor::KeepAlive<> writeExecutor) {
  CO_RETURN_ON_ERROR(validateTableId(table));
  CO_RETURN_ON_ERROR(config.validate());
  CO_RETURN_ON_ERROR(options.validate());
  std::error_code ec;
  std::filesystem::create_directories(options.outputDir, ec);
  if (ec)
    co_return makeError(StatusCode::kIOError, fmt::format("Create {}: {}", options.outputDir.string(), ec.message()));

  // Every shard must derive the same order from the fixed key route.
  auto chains = keyStore.chains();
  std::sort(chains.begin(), chains.end());
  std::vector<flat::ChainId> owned;
  for (size_t i = options.shardIndex; i < chains.size(); i += options.shardCount) owned.push_back(chains[i]);

  const auto chainPath = [&](flat::ChainId chain) {
    return options.outputDir / fmt::format("chain-{}.parquet", chain.toUnderType());
  };
  // Chains completed by an earlier run with the same options are skipped.
  DumpKeysResult result;
  std::vector<flat::ChainId> pending;
  CO_RETURN_ON_ERROR(co_await runOn(writeExecutor, [&]() -> Result<Void> {
    RETURN_ON_ERROR(claimDirectory(options.outputDir, table, options));
    for (auto chain : owned) {
      const auto path = chainPath(chain);
      std::error_code existsError;
      const bool exists = std::filesystem::exists(path, existsError);
      if (existsError) {
        return makeError(StatusCode::kIOError, fmt::format("Stat {}: {}", path.string(), existsError.message()));
      }
      if (!exists) {
        pending.push_back(chain);
        continue;
      }
      ++result.chainsSkipped;
    }
    return Void{};
  }));

  const auto deadline = Deadline::fromTimeout(options.timeoutUs);
  const auto dumpChain = [&](flat::ChainId chain) -> CoTryTask<uint64_t> {
    const auto path = chainPath(chain);
    auto partial = path;
    partial += ".tmp";
    auto keys = co_await writeChain(keyStore, table, chain, partial, config, options, deadline, writeExecutor);
    std::error_code renameError;
    if (keys) std::filesystem::rename(partial, path, renameError);
    if (!keys || renameError) {
      std::error_code ignored;
      std::filesystem::remove(partial, ignored);
      if (keys) {
        co_return makeError(StatusCode::kIOError,
                            fmt::format("Rename {}: {}", partial.string(), renameError.message()));
      }
      co_return makeError(std::move(keys.error()));
    }
    fmt::print("dump_keys table={} chain={} keys={}\n", table, chain.toUnderType(), *keys);
    fflush(stdout);
    co_return *keys;
  };

  std::vector<CoTryTask<uint64_t>> tasks;
  tasks.reserve(pending.size());
  for (auto chain : pending) tasks.push_back(dumpChain(chain));
  auto parts = co_await folly::coro::collectAllWindowed(std::move(tasks), options.chainConcurrency);

  // Keep finishing other chains after a failure; completed files make a rerun resume.
  std::optional<Status> firstError;
  size_t failed = 0;
  for (size_t i = 0; i < parts.size(); ++i) {
    if (!parts[i]) {
      XLOGF(ERR, "Key dump failed: table={} chain={} error={}", table, pending[i].toUnderType(), parts[i].error());
      if (!firstError) firstError = parts[i].error();
      ++failed;
      continue;
    }
    ++result.chainsWritten;
    result.keys += *parts[i];
  }
  if (failed) {
    co_return makeError(
        StatusCode::kIOError,
        fmt::format("{} of {} chains failed; rerun to resume. First error: {}", failed, pending.size(), *firstError));
  }
  co_return result;
}

}  // namespace hf3fs::blob_kv::tool
