#include "client/blob_kv/lib/BlobKvLib.h"

#include <utility>

#include "client/blob_kv/BlobReader.h"
#include "client/blob_kv/BlobWriter.h"
#include "client/blob_kv/Metrics.h"
#include "client/blob_kv/internal/Runtime.h"
#include "client/blob_kv/internal/TableAccess.h"

namespace hf3fs::blob_kv::lib {
namespace {

blob_kv::PutReq fromLib(const PutRequest &req) {
  return {.key = req.key, .data = req.data, .size = req.size, .tags = req.tags};
}

blob_kv::GetReq fromLib(const GetRequest &req) { return {.key = req.key}; }

blob_kv::DeleteReq fromLib(const DeleteRequest &req) { return {.key = req.key}; }

template <typename T>
auto fromLib(const T *reqs, size_t count) {
  using Inner = decltype(fromLib(std::declval<const T &>()));
  std::vector<Inner> innerReqs;
  innerReqs.reserve(count);
  for (size_t i = 0; i < count; ++i) {
    innerReqs.push_back(fromLib(reqs[i]));
  }
  return innerReqs;
}

template <typename LibResult>
std::vector<LibResult> makeInvalidArgResults(size_t count, std::string_view msg) {
  LibResult invalid;
  invalid.status = {.code = hf3fs::StatusCode::kInvalidArg, .message = std::string(msg)};
  return std::vector<LibResult>(count, std::move(invalid));
}

Status toLib(const hf3fs::Status &status) { return {.code = status.code(), .message = status.describe()}; }

Status toLib(const Result<Void> &result) { return result.hasError() ? toLib(result.error()) : Status{}; }

TableInfo toLib(TableRecord &&record) {
  return {.id = record.id.toHexString(), .name = std::move(record.name), .createdAtUs = record.createdAtUs};
}

PutResult toLib(Result<blob_kv::PutRsp> &&result) {
  if (result.hasError()) return {.status = toLib(result.error())};
  return {};
}

GetResult toLib(Result<std::optional<blob_kv::GetRsp>> &&result) {
  if (result.hasError()) return {.status = toLib(result.error())};
  if (!result->has_value()) return {};

  auto &value = result->value();
  return {.found = true,
          .data = std::move(value.data),
          .crc32 = value.meta.crc32,
          .tags = std::move(value.meta.tags),
          .size = value.logicalSize};
}

DeleteResult toLib(Result<blob_kv::DeleteRsp> &&result) {
  if (result.hasError()) return {.status = toLib(result.error())};
  return {.found = result->found};
}

template <typename T>
auto toLib(std::vector<T> &&innerResults) {
  using LibResult = decltype(toLib(std::declval<T &&>()));
  std::vector<LibResult> results;
  results.reserve(innerResults.size());
  for (auto &result : innerResults) results.push_back(toLib(std::move(result)));
  return results;
}

}  // namespace

struct HF3FS_BLOB_KV_NO_EXPORT BlobKvLibClient::Impl {
  explicit Impl(const std::string &configPath)
      : runtime(configPath) {}

  internal::Runtime runtime;
};

struct HF3FS_BLOB_KV_NO_EXPORT Table::Impl {
  Impl(std::shared_ptr<BlobKvLibClient::Impl> owner, TableRecord record, TableConfig &&config)
      : owner(std::move(owner)),
        config(std::move(config)),
        id(record.id),
        readOnlyReason(computeReadOnlyReason(record)),
        info(toLib(std::move(record))) {}

  static std::optional<std::string> computeReadOnlyReason(const TableRecord &record) {
    if (record.lifecycle.state == TableState::kArchived) {
      return fmt::format("Table {} is archived", record.name);
    }
    if (auto writable = record.features.checkWritable(record.name); writable.hasError()) {
      return std::string(writable.error().message());
    }
    return std::nullopt;
  }

  // Writes to an archived table or a table requiring unsupported ro_compat features fail;
  // lifecycle state and features are checked when the table is opened.
  // TODO: Refresh TableRecord periodically on long-lived Table handles (failing closed if Catalog cannot be refreshed
  // within kMinDeleteRetention) so archive/delete/feature transitions fence existing writers without reopening.
  bool checkWritable() const noexcept { return !readOnlyReason.has_value(); }

  [[gnu::cold]] Status failReadOnly(std::string_view api, size_t count) const {
    const auto apiTag = tableMetricTag(id, api);
    monitor::ScopedLatencyWriter latTotal(overall_latency, apiTag);
    num_ops.addSample(1, apiTag);
    batch_size.addSample(count, apiTag);
    num_blobs.addSample(count, apiTag);
    if (count != 0) {
      num_failed_blobs.addSample(
          count,
          apiTag.newTagSet(monitor::TagKey::kStatusCode, StatusCode::toString(StatusCode::kReadOnlyMode)));
    }
    return toLib(hf3fs::Status(StatusCode::kReadOnlyMode, *readOnlyReason));
  }

  template <typename LibResult>
  [[gnu::cold]] std::vector<LibResult> makeReadOnlyResults(std::string_view api, size_t count) const {
    LibResult rejected;
    rejected.status = failReadOnly(api, count);
    return std::vector<LibResult>(count, std::move(rejected));
  }

  std::shared_ptr<BlobKvLibClient::Impl> owner;
  const TableConfig config;
  const Uuid id;
  const std::optional<std::string> readOnlyReason;
  const TableInfo info;
};

BlobKvLibClient::BlobKvLibClient(const std::string &configPath)
    : impl_(std::make_shared<Impl>(configPath)) {}

BlobKvLibClient::~BlobKvLibClient() = default;

void BlobKvLibClient::close() { impl_->runtime.close(); }

TableResult BlobKvLibClient::createTable(std::string_view name, std::optional<uint64_t> timeoutUs) {
  return createTable(name, CreateTableOptions{}, timeoutUs);
}

TableResult BlobKvLibClient::createTable(std::string_view name,
                                         const CreateTableOptions &options,
                                         std::optional<uint64_t> timeoutUs) {
  auto &runtime = impl_->runtime;
  TableCatalog catalog(runtime.client().keyStore());
  auto record = runtime.makeTableRecord(Uuid::random(), name, UtcTime::now().toMicroseconds());
  if (options.enableInlineValues) {
    const auto tableId = record.id;
    const uint32_t budget = runtime.client().keyStore().tableConfig().key_max_meta_chunk_size();
    auto prepared = prepareTableMaxInlineMetaChunkSize(std::move(record),
                                                       tableId,
                                                       kInlineValueMaxSize,
                                                       budget,
                                                       /*allowExternalMetaChunk=*/false);
    if (!prepared) {
      return {.status = toLib(prepared.error())};
    }
    record = std::move(*prepared);
  }
  if (options.maxKeyLen.has_value()) {
    const auto tableId = record.id;
    auto prepared = prepareTableMaxKeyLenIncrease(std::move(record), tableId, *options.maxKeyLen);
    if (!prepared) {
      return {.status = toLib(prepared.error())};
    }
    record = std::move(*prepared);
  }
  auto config = runtime.tableConfig(record);
  if (!config) {
    return {.status = toLib(config.error())};
  }
  const auto deadline = Deadline::fromTimeout(runtime.config().resolveTimeout(timeoutUs));
  auto result = runtime.run(catalog.create(record, Client::makeUserInfo(), deadline));
  if (!result) {
    return {.status = toLib(result.error())};
  }
  return {.table = Table(std::make_shared<Table::Impl>(impl_, std::move(record), std::move(*config)))};
}

TableResult BlobKvLibClient::openTable(std::string_view name, std::optional<uint64_t> timeoutUs) {
  auto &runtime = impl_->runtime;
  TableCatalog catalog(runtime.client().keyStore());
  const auto deadline = Deadline::fromTimeout(runtime.config().resolveTimeout(timeoutUs));
  auto result = runtime.run(catalog.open(name, Client::makeUserInfo(), deadline));
  if (!result) return {.status = toLib(result.error())};
  if (result->lifecycle.state == TableState::kDeleted || result->lifecycle.state == TableState::kPurged) {
    // A delete under way; once done, the name is gone.
    return {.status =
                toLib(hf3fs::Status(StorageClientCode::kChunkNotFound, fmt::format("Table {} is deleted", name)))};
  }
  auto config = runtime.tableConfig(*result);
  if (!config) return {.status = toLib(config.error())};
  return {.table = Table(std::make_shared<Table::Impl>(impl_, std::move(*result), std::move(*config)))};
}

Table::Table(std::shared_ptr<Impl> impl)
    : impl_(std::move(impl)) {}

const TableInfo &Table::info() const { return impl_->info; }

std::vector<PutResult> Table::batchPut(const PutRequest *reqs,
                                       size_t count,
                                       bool overwrite,
                                       std::optional<uint64_t> timeoutUs) {
  if (count != 0 && reqs == nullptr) {
    return makeInvalidArgResults<PutResult>(count, "batchPut reqs is null with non-zero count");
  }
  if (!impl_->checkWritable()) [[unlikely]] {
    return impl_->makeReadOnlyResults<PutResult>(kPutApi, count);
  }
  auto &runtime = impl_->owner->runtime;
  auto innerReqs = fromLib(reqs, count);
  return toLib(runtime.run(runtime.client().batchPut(impl_->id, innerReqs, overwrite, timeoutUs, impl_->config)));
}

std::vector<GetResult> Table::batchGet(const GetRequest *reqs,
                                       size_t count,
                                       bool metaOnly,
                                       std::optional<uint64_t> timeoutUs) {
  if (count != 0 && reqs == nullptr) {
    return makeInvalidArgResults<GetResult>(count, "batchGet reqs is null with non-zero count");
  }
  auto &runtime = impl_->owner->runtime;
  auto innerReqs = fromLib(reqs, count);
  return toLib(runtime.run(runtime.client().batchGet(impl_->id, innerReqs, metaOnly, timeoutUs, impl_->config)));
}

struct HF3FS_BLOB_KV_NO_EXPORT PreparedBatchGet::Impl {
  std::shared_ptr<Table::Impl> table_;
  blob_kv::PreparedBatchGet inner_;
  std::optional<std::pair<size_t, Status>> invalidBatch_;
};

PreparedBatchGet Table::prepareBatchGet(const GetRequest *reqs, size_t count, std::optional<uint64_t> timeoutUs) {
  if (count != 0 && reqs == nullptr) {
    return PreparedBatchGet(std::make_unique<PreparedBatchGet::Impl>(PreparedBatchGet::Impl{
        .table_ = impl_,
        .inner_ = {},
        .invalidBatch_ =
            std::pair<size_t, Status>{
                count,
                toLib(hf3fs::Status(StatusCode::kInvalidArg, "prepareBatchGet reqs is null with non-zero count")),
            },
    }));
  }
  auto &runtime = impl_->owner->runtime;
  auto innerReqs = fromLib(reqs, count);
  auto inner =
      runtime.run(runtime.client().prepareBatchGet(impl_->id, innerReqs, /*metaOnly=*/false, timeoutUs, impl_->config));
  return PreparedBatchGet(std::make_unique<PreparedBatchGet::Impl>(PreparedBatchGet::Impl{
      .table_ = impl_,
      .inner_ = std::move(inner),
      .invalidBatch_ = std::nullopt,
  }));
}

std::vector<GetResult> Table::finishBatchGet(PreparedBatchGet prepared) {
  if (!prepared.impl_) {
    return {};
  }
  if (prepared.impl_->table_.get() != impl_.get()) {
    GetResult invalid;
    invalid.status = toLib(hf3fs::Status(StatusCode::kInvalidArg, "PreparedBatchGet does not belong to this Table"));
    const size_t count =
        prepared.impl_->invalidBatch_ ? prepared.impl_->invalidBatch_->first : prepared.impl_->inner_.size();
    return std::vector<GetResult>(count, std::move(invalid));
  }
  if (prepared.impl_->invalidBatch_) {
    GetResult invalid;
    invalid.status = prepared.impl_->invalidBatch_->second;
    return std::vector<GetResult>(prepared.impl_->invalidBatch_->first, std::move(invalid));
  }
  auto &runtime = impl_->owner->runtime;
  auto local = runtime.client().tryCompleteBatchGetLocally(&prepared.impl_->inner_);
  auto innerResults = local.has_value()
                          ? std::move(*local)
                          : runtime.run(runtime.client().finishBatchGet(std::move(prepared.impl_->inner_)));
  return toLib(std::move(innerResults));
}

PreparedBatchGet::PreparedBatchGet(std::unique_ptr<Impl> impl)
    : impl_(std::move(impl)) {}

PreparedBatchGet::~PreparedBatchGet() = default;
PreparedBatchGet::PreparedBatchGet(PreparedBatchGet &&) noexcept = default;
PreparedBatchGet &PreparedBatchGet::operator=(PreparedBatchGet &&) noexcept = default;

size_t PreparedBatchGet::size() const noexcept {
  if (!impl_) {
    return 0;
  }
  if (impl_->invalidBatch_) {
    return impl_->invalidBatch_->first;
  }
  return impl_->inner_.size();
}

uint64_t PreparedBatchGet::valueSize(size_t index) const noexcept {
  if (!impl_ || impl_->invalidBatch_) {
    return 0;
  }
  return impl_->inner_.valueSize(index);
}

void PreparedBatchGet::setOutputBuffer(size_t index, uint8_t *dst, size_t size) {
  if (!impl_ || impl_->invalidBatch_) {
    return;
  }
  if (dst == nullptr && size != 0) {
    impl_->inner_.setOutputBuffer(index, {});
    return;
  }
  impl_->inner_.setOutputBuffer(index, std::span<uint8_t>(dst, size));
}

std::vector<DeleteResult> Table::batchDelete(const DeleteRequest *reqs,
                                             size_t count,
                                             std::optional<uint64_t> timeoutUs) {
  if (count != 0 && reqs == nullptr) {
    return makeInvalidArgResults<DeleteResult>(count, "batchDelete reqs is null with non-zero count");
  }
  if (!impl_->checkWritable()) [[unlikely]] {
    return impl_->makeReadOnlyResults<DeleteResult>(kDeleteApi, count);
  }
  auto &runtime = impl_->owner->runtime;
  auto innerReqs = fromLib(reqs, count);
  return toLib(runtime.run(runtime.client().batchDelete(impl_->id, innerReqs, timeoutUs, impl_->config)));
}

struct HF3FS_BLOB_KV_NO_EXPORT BlobReader::Impl {
  std::shared_ptr<BlobKvLibClient::Impl> owner;
  blob_kv::BlobReader inner;
};

OpenBlobResult Table::openBlob(std::string_view key, std::optional<uint64_t> timeoutUs) {
  auto &runtime = impl_->owner->runtime;
  auto opened = runtime.run(runtime.client().openBlob(impl_->id, key, timeoutUs, impl_->config));
  if (opened.hasError()) {
    return {.status = toLib(opened.error()), .reader = std::nullopt};
  }
  if (!opened->has_value()) {
    return {.status = {}, .reader = std::nullopt};
  }
  return {.status = {},
          .reader = BlobReader(std::make_unique<BlobReader::Impl>(BlobReader::Impl{
              .owner = impl_->owner,
              .inner = std::move(**opened),
          }))};
}

BlobReader::BlobReader(std::unique_ptr<Impl> impl)
    : impl_(std::move(impl)) {}

BlobReader::~BlobReader() = default;
BlobReader::BlobReader(BlobReader &&) noexcept = default;
BlobReader &BlobReader::operator=(BlobReader &&) noexcept = default;

uint64_t BlobReader::size() const noexcept { return impl_->inner.size(); }
uint64_t BlobReader::remaining() const noexcept { return impl_->inner.remaining(); }
uint32_t BlobReader::crc32c() const noexcept { return impl_->inner.crc32c(); }
const std::map<std::string, std::string> &BlobReader::tags() const noexcept { return impl_->inner.tags(); }

BlobReadResult BlobReader::readNext(uint8_t *dst, size_t size, std::optional<uint64_t> timeoutUs) {
  if (dst == nullptr && size != 0) {
    return {.status = toLib(hf3fs::Status(StatusCode::kInvalidArg, "readNext dst is null with non-zero size")),
            .bytesRead = 0};
  }
  auto readRes = impl_->owner->runtime.run(impl_->inner.readNext(std::span<uint8_t>(dst, size), timeoutUs));
  if (readRes.hasError()) {
    return {.status = toLib(readRes.error()), .bytesRead = 0};
  }
  return {.status = {}, .bytesRead = *readRes};
}

Status BlobReader::readRanges(const BlobReadRange *ranges, size_t count, std::optional<uint64_t> timeoutUs) {
  if (count != 0 && ranges == nullptr) {
    return toLib(hf3fs::Status(StatusCode::kInvalidArg, "readRanges ranges is null with non-zero count"));
  }
  return toLib(
      impl_->owner->runtime.run(impl_->inner.readRanges(std::span<const BlobReadRange>(ranges, count), timeoutUs)));
}

struct HF3FS_BLOB_KV_NO_EXPORT BlobWriter::Impl {
  std::shared_ptr<BlobKvLibClient::Impl> owner;
  blob_kv::BlobWriter inner;
};

OpenWriteResult Table::openWrite(std::string_view key,
                                 uint64_t totalSize,
                                 const BlobWriteOptions &options,
                                 std::optional<uint64_t> timeoutUs) {
  if (!impl_->checkWritable()) [[unlikely]] {
    return {.status = impl_->failReadOnly("blob_write", /*count=*/1), .writer = std::nullopt};
  }
  auto &runtime = impl_->owner->runtime;
  blob_kv::BlobWriteOptions innerOptions{
      .tags = options.tags,
      .overwrite = options.overwrite,
  };
  auto opened =
      runtime.run(runtime.client().openWrite(impl_->id, key, totalSize, innerOptions, timeoutUs, impl_->config));
  if (opened.hasError()) {
    return {.status = toLib(opened.error()), .writer = std::nullopt};
  }
  return {.status = {},
          .writer = BlobWriter(std::make_unique<BlobWriter::Impl>(BlobWriter::Impl{
              .owner = impl_->owner,
              .inner = std::move(*opened),
          }))};
}

BlobWriter::BlobWriter(std::unique_ptr<Impl> impl)
    : impl_(std::move(impl)) {}

BlobWriter::~BlobWriter() = default;
BlobWriter::BlobWriter(BlobWriter &&) noexcept = default;
BlobWriter &BlobWriter::operator=(BlobWriter &&) noexcept = default;

uint64_t BlobWriter::size() const noexcept { return impl_->inner.size(); }
uint64_t BlobWriter::writtenBytes() const noexcept { return impl_->inner.writtenBytes(); }
bool BlobWriter::isFinished() const noexcept { return impl_->inner.isFinished(); }

Status BlobWriter::write(const uint8_t *data, size_t size, std::optional<uint64_t> timeoutUs) {
  if (data == nullptr && size != 0) {
    return toLib(hf3fs::Status(StatusCode::kInvalidArg, "write data is null with non-zero size"));
  }
  return toLib(impl_->owner->runtime.run(impl_->inner.write(std::span<const uint8_t>(data, size), timeoutUs)));
}

Status BlobWriter::commit(std::optional<uint64_t> timeoutUs) {
  return toLib(impl_->owner->runtime.run(impl_->inner.commit(timeoutUs)));
}

Status BlobWriter::abort(std::optional<uint64_t> timeoutUs) {
  return toLib(impl_->owner->runtime.run(impl_->inner.abort(timeoutUs)));
}

}  // namespace hf3fs::blob_kv::lib

namespace hf3fs::blob_kv::internal {

PreparedBatchGet TableAccess::prepareBatchGet(const lib::Table &table,
                                              std::span<const lib::GetRequest> reqs,
                                              bool metaOnly,
                                              std::optional<uint64_t> timeoutUs) {
  const auto &tableImpl = *table.impl_;
  auto &runtime = tableImpl.owner->runtime;
  auto innerReqs = lib::fromLib(reqs.data(), reqs.size());
  return runtime.run(runtime.client().prepareBatchGet(tableImpl.id, innerReqs, metaOnly, timeoutUs, tableImpl.config));
}

std::vector<TableAccess::GetResult> TableAccess::finishBatchGet(const lib::Table &table, PreparedBatchGet prepared) {
  auto &runtime = table.impl_->owner->runtime;
  auto local = runtime.client().tryCompleteBatchGetLocally(&prepared);
  auto innerResults =
      local.has_value() ? std::move(*local) : runtime.run(runtime.client().finishBatchGet(std::move(prepared)));
  std::vector<GetResult> results;
  results.reserve(innerResults.size());
  for (auto &innerResult : innerResults) {
    const bool readIntoOutputBuffer =
        innerResult.hasValue() && innerResult->has_value() && (**innerResult).readIntoOutputBuffer;
    results.push_back({.result = lib::toLib(std::move(innerResult)), .readIntoOutputBuffer = readIntoOutputBuffer});
  }
  return results;
}

}  // namespace hf3fs::blob_kv::internal
