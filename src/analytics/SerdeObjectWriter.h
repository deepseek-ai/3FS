#pragma once
#include <arrow/io/buffered.h>
#include <arrow/io/file.h>
#include <chrono>
#include <optional>
#include <parquet/stream_writer.h>
#include <type_traits>
#include <utility>
#include <variant>

#include "SerdeObjectVisitor.h"
#include "SerdeSchemaBuilder.h"
#include "common/serde/Serde.h"
#include "common/utils/Nameof.hpp"
#include "common/utils/StrongType.h"
#include "common/utils/UtcTime.h"

namespace hf3fs::analytics {

struct SerdeWriterOptions {
  bool append = false;
  // end the current row group when its estimated in-memory size exceeds this;
  // 0 keeps the parquet StreamWriter default (512MB)
  int64_t maxRowGroupBytes = 0;
  parquet::Compression::type compression = parquet::Compression::ZSTD;
  // codec default when unset (zstd: level 1 in arrow)
  std::optional<int> compressionLevel{};
  // parquet defaults when 0 (1MB pages, 1024-value batches)
  int64_t dataPageSize = 0;
  int64_t writeBatchSize = 0;
  // user-space write buffer to coalesce page/footer writes into big sequential
  // writes, which matters on HDDs; 0 writes to the file unbuffered
  int64_t writeBufferSize = 0;
  // dictionary encoding for BYTE_ARRAY columns: disable when values are mostly
  // unique (e.g. chunk ids), the hash lookups just burn cpu and fall back to plain
  bool byteArrayDictionary = true;
  // Optional per-column predicate on a string column's flattened full name. A string column
  // it accepts is written as parquet BINARY (BYTE_ARRAY without the UTF-8 logical type), so
  // it can hold non-UTF-8 bytes; rejected / unset columns stay STRING. Default: all STRING.
  // "all binary" = [](std::string_view) { return true; }, a subset = includeColumns({...}).
  std::optional<ColumnFilter> stringAsBinary;
  std::vector<parquet::SortingColumn> sortingColumns;
  // keeps only the leaf columns accepted by the filter (all of them when empty);
  // readers of the file must be given the same filter to stay column-aligned
  ColumnFilter columnFilter;
};

struct SerdeWriterStats {
  uint64_t rowsWritten = 0;
  // physical bytes / wall time spent in the underlying file stream
  // (write/flush/close), complete after close(); the difference between
  // appendNanos and ioNanos is encoding + compression cpu time
  uint64_t ioBytes = 0;
  uint64_t ioNanos = 0;
  // wall time spent appending rows (encoding + compression + file io)
  uint64_t appendNanos = 0;
};

namespace detail {

// accumulates the physical io of the wrapped stream, so writers can split parquet
// writing into encode/compress cpu time vs file io time; co-owns the stats block
// so it stays valid no matter how long the parquet writer chain keeps this stream
class TimedOutputStream : public arrow::io::OutputStream {
 public:
  TimedOutputStream(std::shared_ptr<arrow::io::OutputStream> wrapped, std::shared_ptr<SerdeWriterStats> stats)
      : wrapped_(std::move(wrapped)),
        stats_(std::move(stats)) {}

  arrow::Status Close() override {
    return timed([&] { return wrapped_->Close(); });
  }
  arrow::Status Abort() override { return wrapped_->Abort(); }
  arrow::Result<int64_t> Tell() const override { return wrapped_->Tell(); }
  bool closed() const override { return wrapped_->closed(); }
  arrow::Status Write(const void *data, int64_t nbytes) override {
    stats_->ioBytes += nbytes;
    return timed([&] { return wrapped_->Write(data, nbytes); });
  }
  arrow::Status Write(const std::shared_ptr<arrow::Buffer> &data) override {
    stats_->ioBytes += data->size();
    return timed([&] { return wrapped_->Write(data); });
  }
  arrow::Status Flush() override {
    return timed([&] { return wrapped_->Flush(); });
  }

 private:
  template <typename F>
  arrow::Status timed(F &&f) {
    auto begin = std::chrono::steady_clock::now();
    auto status = f();
    stats_->ioNanos +=
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - begin).count();
    return status;
  }

  std::shared_ptr<arrow::io::OutputStream> wrapped_;
  std::shared_ptr<SerdeWriterStats> stats_;
};

// parquet::StreamWriter only writes variable-length strings as UTF-8: its operator<< for
// const char* / std::string / string_view all funnel into WriteVariableLength, which hardcodes
// CheckColumn(Type::BYTE_ARRAY, ConvertedType::UTF8). That leaves no way to fill a string column
// declared BINARY (converted type NONE) through the public API, so this subclass adds one by
// going through the protected CheckColumn / Write<...> entry points instead. WriteBinary() must
// only be used on columns the schema actually declares BINARY; on any other column the
// CheckColumn guard throws the same "converted type mismatch" error.
class BinaryAwareStreamWriter : public parquet::StreamWriter {
 public:
  using StreamWriter::StreamWriter;
  StreamWriter &WriteBinary(const std::string_view v) {
    CheckColumn(parquet::Type::BYTE_ARRAY, parquet::ConvertedType::NONE);
    return Write<parquet::ByteArrayWriter>(parquet::ByteArray{v});
  }
};

// a readable type that the schema builder expands into exactly one leaf column: the writer
// can drop it before calling serdeToReadable when that column is filtered out
template <typename T>
inline constexpr bool kSingleLeafReadable =
    std::is_arithmetic_v<std::remove_cvref_t<T>> || std::is_enum_v<std::remove_cvref_t<T>> ||
    std::is_same_v<std::remove_cvref_t<T>, std::string> || std::is_same_v<std::remove_cvref_t<T>, std::string_view>;

}  // namespace detail

template <serde::SerdeType SerdeType>
class SerdeObjectWriter : public BaseObjectVisitor<SerdeObjectWriter<SerdeType>> {
 public:
  static std::shared_ptr<SerdeObjectWriter> open(const Path path, const SerdeWriterOptions &options = {}) {
    std::shared_ptr<SerdeObjectWriter> writer(new SerdeObjectWriter(path));

    auto openStream = arrow::io::FileOutputStream::Open(path.string(), options.append);
    if (!openStream.ok()) {
      XLOGF(ERR, "Failed to open file output stream: {}, error: {}", path.string(), openStream.status().message());
      return nullptr;
    }

    // time the raw file stream, below the write buffer: only real io is accounted for
    auto timedStream = std::make_shared<detail::TimedOutputStream>(*openStream, writer->stats_);
    writer->outputStream_ = timedStream;

    if (options.writeBufferSize > 0) {
      auto bufferedStream =
          arrow::io::BufferedOutputStream::Create(options.writeBufferSize, arrow::default_memory_pool(), timedStream);
      if (!bufferedStream.ok()) {
        XLOGF(ERR,
              "Failed to create buffered output stream: {}, error: {}",
              path.string(),
              bufferedStream.status().message());
        return nullptr;
      }
      writer->outputStream_ = *bufferedStream;
    }

    // generate schema + leaf keep/drop mask + struct column counts for the writer
    SerdeSchemaBuilder<SerdeType> schemaBuilder(options.columnFilter, options.stringAsBinary);
    auto schemaNode = schemaBuilder.getSchema();
    writer->keepMask_ = schemaBuilder.leafMask();
    writer->stringBinaryMask_ = schemaBuilder.stringBinaryMask();
    writer->structInfos_ = schemaBuilder.structInfos();

    if (schemaNode == nullptr) {
      return nullptr;
    }

    parquet::WriterProperties::Builder writerBuilder;
    writerBuilder.set_sorting_columns(options.sortingColumns);
    writerBuilder.data_page_version(parquet::ParquetDataPageVersion::V2);
    writerBuilder.compression(options.compression);
    if (options.compressionLevel) writerBuilder.compression_level(*options.compressionLevel);
    if (options.dataPageSize > 0) writerBuilder.data_pagesize(options.dataPageSize);
    if (options.writeBatchSize > 0) writerBuilder.write_batch_size(options.writeBatchSize);
    if (!options.byteArrayDictionary) {
      for (int fieldIndex = 0; fieldIndex < schemaNode->field_count(); fieldIndex++) {
        auto fieldNode = schemaNode->field(fieldIndex);
        if (fieldNode->is_primitive() &&
            std::static_pointer_cast<parquet::schema::PrimitiveNode>(fieldNode)->physical_type() ==
                parquet::Type::BYTE_ARRAY) {
          writerBuilder.disable_dictionary(fieldNode->name());
        }
      }
    }

    try {
      auto fileWriter = parquet::ParquetFileWriter::Open(writer->outputStream_, schemaNode, writerBuilder.build());
      if (fileWriter == nullptr) {
        XLOGF(ERR, "Failed to open file writer: {}", path.string());
        return nullptr;
      }

      // keep a non-owning handle so close() can surface footer write errors, which
      // the swallow-all ParquetFileWriter destructor would silently drop
      writer->fileWriter_.reset(fileWriter.get());
      writer->writer_ = detail::BinaryAwareStreamWriter(std::move(fileWriter));
      if (options.maxRowGroupBytes > 0) writer->writer_.SetMaxRowGroupSize(options.maxRowGroupBytes);
      return writer;

    } catch (const std::exception &ex) {
      XLOGF(ERR, "Failed to create stream writer: {}, error: {}", path.string(), ex.what());
      return nullptr;
    }
  }

  ~SerdeObjectWriter() { close(); }

  SerdeObjectWriter(const SerdeObjectWriter &) = delete;
  SerdeObjectWriter &operator=(const SerdeObjectWriter &) = delete;

  // moving is safe with the defaulted operations: the stats block lives on the heap
  // and is co-owned by the output stream, fileWriter_ resets on move (see its
  // declaration), and the moved-from writer keeps no resources, so writing to it is
  // rejected by the fileWriter_ guard and its close() is a no-op
  SerdeObjectWriter(SerdeObjectWriter &&) = default;
  SerdeObjectWriter &operator=(SerdeObjectWriter &&) = default;

  SerdeObjectWriter &operator<<(const SerdeType &v) {
    // fileWriter_ is null once closed and in a moved-from writer
    if (!bool(*this) || closed_ || fileWriter_ == nullptr) return *this;

    auto begin = std::chrono::steady_clock::now();
    leafIndex_ = 0;
    leafPos_ = 0;
    structIdx_ = 0;
    try {
      visit("", v);
      writer_ << parquet::EndRow;
      stats_->rowsWritten++;
    } catch (const std::exception &ex) {
      // catch everything, including exceptions from serde methods: the writer runs
      // inside servers (StructuredTraceLog) and must never take the process down
      XLOGF(CRITICAL, "Failed to write to parquet file, error: {}", ex.what());
      isOk_ = false;
    }
    stats_->appendNanos +=
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - begin).count();

    return *this;
  }

  void endRowGroup() {
    if (closed_ || fileWriter_ == nullptr) return;
    try {
      writer_.EndRowGroup();
    } catch (const std::exception &ex) {
      XLOGF(CRITICAL, "Failed to end row group, error: {}", ex.what());
      isOk_ = false;
    }
  }

  // flushes remaining data and the footer; returns false if any write failed
  bool close() {
    if (closed_) return isOk_;
    closed_ = true;

    if (fileWriter_ != nullptr) {
      try {
        writer_.EndRowGroup();
        fileWriter_->Close();
      } catch (const std::exception &ex) {
        XLOGF(ERR, "Failed to close parquet file: {}, error: {}", path_, ex.what());
        isOk_ = false;
      }
      writer_ = detail::BinaryAwareStreamWriter{};
      fileWriter_ = nullptr;
    }

    if (outputStream_ != nullptr) {
      auto status = outputStream_->Close();
      if (!status.ok()) {
        XLOGF(ERR, "Failed to close output stream: {}, error: {}", path_, status.message());
        isOk_ = false;
      }
    }

    return isOk_;
  }

  UtcTime createTime() { return createTime_; }

  const SerdeWriterStats &stats() const { return *stats_; }

  operator bool() const { return ok(); }

  bool ok() const { return isOk_; }

 public:
  // default
  template <typename T>
  void visit(std::string_view k, const T &v) = delete;

  template <typename T>
    requires std::is_arithmetic_v<T>
  void visit(std::string_view k, const T &v) {
    XLOGF(DBG3, "arithmetic visit({})", k);
    if (!keepColumn()) return;
    writer_ << v;
  }

  template <typename T>
    requires std::is_enum_v<T>
  void visit(std::string_view k, const T &v) {
    XLOGF(DBG3, "enum visit({})", k);
    if (!keepColumn()) return;
    writer_ << (int32_t)v;
  }

  template <serde::ConvertibleToString T>
  void visit(std::string_view k, const T &v) {
    XLOGF(DBG3, "string visit({})", k);
    if (!keepColumn()) return;
    if (!stringBinaryMask_.empty() && stringBinaryMask_[leafPos_ - 1]) {
      // BINARY column (opted in via stringAsBinary): write the raw bytes without the
      // StreamWriter UTF-8 check. ConvertibleToString only guarantees a std::string
      // conversion, so materialize one before handing it to WriteBinary.
      std::string s(v);
      writer_.WriteBinary(s);
    } else {
      writer_ << v;
    }
  }

  template <is_specialization<std::shared_ptr> T>
  void visit(std::string_view k, const T &) {
    XLOGF(DBG3, "shared_ptr visit({})", k);
    // SKIP.
  }

  template <is_specialization<CopyablePtr> T>
  void visit(std::string_view k, const T &) {
    XLOGF(DBG3, "shared_ptr visit({})", k);
    // SKIP.
  }

  template <StrongTyped T>
  void visit(std::string_view k, const T &v) {
    XLOGF(DBG3, "strongtyped visit({})", k);
    visit<typename T::UnderlyingType>(k, v.toUnderType());
  }

  template <serde::WithReadableSerdeMethod T>
  void visit(std::string_view k, const T &val) {
    if constexpr (detail::kSingleLeafReadable<serde::SerdeToReadableReturnType<T>>) {
      if (dropLeaf()) return;
    }
    auto serialized = serde::SerdeMethod<T>::serdeToReadable(val);
    XLOGF(DBG3,
          "WithReadableSerdeMethod visit({}), serialized: {} {}",
          k,
          nameof::nameof_type<decltype(serialized)>(),
          serialized);
    visit<serde::SerdeToReadableReturnType<T>>(k, serialized);
  }

  template <serde::WithSerdeMethod T>
  void visit(std::string_view k, const T &val) {
    if constexpr (detail::kSingleLeafReadable<serde::SerdeToReturnType<T>>) {
      if (dropLeaf()) return;
    }
    auto serialized = serde::SerdeMethod<T>::serdeTo(val);
    XLOGF(DBG3,
          "WithSerdeMethod visit({}), serialized: {} {}",
          k,
          nameof::nameof_type<decltype(serialized)>(),
          serialized);
    visit(k, serialized);
  }

  template <serde::WithTimestampSerde T>
  void visit(std::string_view k, const T &v) {
    XLOGF(DBG3, "timestamp visit({})", k);
    if (!keepColumn()) return;
    writer_ << std::chrono::microseconds{v.toMicroseconds()};
  }

  template <serde::WithReadableSerdeMemberMethod T>
  void visit(std::string_view k, const T &v) {
    if constexpr (detail::kSingleLeafReadable<serde::SerdeToReadableMemberMethodReturnType<T>>) {
      if (dropLeaf()) return;
    }
    auto serialized = v.serdeToReadable();
    XLOGF(DBG3,
          "WithReadableSerdeMemberMethod visit({}), serialized: {} {}",
          k,
          nameof::nameof_type<decltype(serialized)>(),
          serialized);
    visit(k, serialized);
  }

  template <serde::WithSerdeMemberMethod T>
  void visit(std::string_view k, const T &v) {
    if constexpr (detail::kSingleLeafReadable<serde::SerdeToMemberMethodReturnType<T>>) {
      if (dropLeaf()) return;
    }
    auto serialized = v.serdeTo();
    XLOGF(DBG3,
          "WithSerdeMemberMethod visit({}), serialized: {} {}",
          k,
          nameof::nameof_type<decltype(serialized)>(),
          serialized);
    visit(k, serialized);
  }

  void skipStruct() {
    if (structIdx_ >= structInfos_.size()) {
      throw parquet::ParquetException("column traversal desync: no struct info at index " + std::to_string(structIdx_));
    }
    auto &info = structInfos_[structIdx_];
    writer_.SkipColumns(info.keptColumns);
    leafIndex_ += info.maskEntries;
    leafPos_ += info.maskEntries;
    structIdx_ = info.nextIdx;
  }
  // a filtered-out leaf has no physical column, only a mask entry to consume
  void skipColumn() {
    if (keepColumn()) writer_.SkipColumns(1);
  }
  // mirrors the schema builder's expansion of each type into leaf columns
  template <typename T>
  void skipSubtree() {
    if constexpr (serde::SerdeTypeWithoutSpecializedSerdeMethod<T>) {
      skipStruct();
    } else if constexpr (is_optional_v<T>) {
      skipSubtree<typename T::value_type>();
    } else if constexpr (is_variant_v<T>) {
      skipColumn();  // the ValIdx column
      visitVariant<T>([&](std::string_view, auto typeId) { skipSubtree<typename decltype(typeId)::type>(); });
    } else {
      skipColumn();
    }
  }

  template <serde::SerdeTypeWithoutSpecializedSerdeMethod T>
  void visit(std::string_view k, const T &val) {
    XLOGF(DBG3, "serdetype visit({})", k);
    structIdx_++;
    BaseObjectVisitor<SerdeObjectWriter>::visit(k, const_cast<T &>(val));
  }

  template <typename T>
    requires is_specialization_of_v<T, folly::Expected>
  void visit(std::string_view k, const T &val) {
    XLOGF(DBG3, "result visit({})", k);
    // column names are positional in the writer: the full names only label DBG3
    // logs, so skip building them (per row!) unless tracing is on
    std::string errorColumnName;
    if (XLOG_IS_ON(DBG3)) errorColumnName = std::string{k} + kResultErrorTypeColumnSuffix;
    if (val.hasValue()) {
      Status ok(StatusCode::kOK);
      visit<typename T::error_type>(errorColumnName, ok);
      visit<typename T::value_type>(k, val.value());
    } else {
      visit<typename T::error_type>(errorColumnName, val.error());
      skipSubtree<typename T::value_type>();
    }
  }

  template <typename T>
    requires is_variant_v<T>
  void visit(std::string_view k, const T &val) {
    XLOGF(DBG3, "variant visit({})", k);
    std::string valIdxColumnName;
    if (XLOG_IS_ON(DBG3)) valIdxColumnName = std::string{k} + kVariantValueIndexColumnSuffix;
    visit<uint32_t>(valIdxColumnName, uint32_t(val.index()));
    // iterate the alternatives by type: only the active one touches the value, so
    // no per-row temporaries are constructed for the inactive ones
    size_t altIdx = 0;
    visitVariant<T>([&](std::string_view typeName, auto typeId) {
      using AltType = typename decltype(typeId)::type;
      if (altIdx == val.index()) {
        std::string altTypeName;
        if (XLOG_IS_ON(DBG3)) altTypeName = std::string{k} + std::string{typeName};
        this->visit(altTypeName, std::get<AltType>(val));
      } else {
        skipSubtree<AltType>();
      }
      altIdx++;
    });
  }

  template <typename T>
    requires is_vector_v<T> || is_set_v<T>
  void visit(std::string_view k, const T &val) {
    XLOGF(DBG3, "container visit({})", k);
    if (!keepColumn()) return;
    auto str = serde::toJsonString(val);
    writer_ << str;
  }

  template <typename T>
    requires is_optional_v<T>
  void visit(std::string_view k, const T &val) {
    XLOGF(DBG3, "optional visit({})", k);
    using ValueType = typename T::value_type;
    if (val.has_value()) {
      visit<ValueType>(k, *val);
    } else {
      skipSubtree<ValueType>();
    }
  }

 private:
  SerdeObjectWriter(Path path)
      : path_(std::move(path)),
        createTime_(UtcClock::now()),
        stats_(std::make_shared<SerdeWriterStats>()) {}

  // mask is built by SchemaBuilder (same traversal, same leaf order); each
  // leaf visit just checks its fixed position; empty mask means keep all
  bool keepColumn() {
    // leafPos_ tracks every leaf access (kept or skipped), in lockstep with the schema builder's
    // leaf count, regardless of whether the keep mask is in use. It lets string columns look up
    // their BINARY flag by position even when columnFilter is unset (stringAsBinary is
    // independent of columnFilter).
    leafPos_++;
    if (keepMask_.empty()) return true;
    if (leafIndex_ >= keepMask_.size()) {
      throw parquet::ParquetException("column traversal desync: leaf index " + std::to_string(leafIndex_) +
                                      " out of range " + std::to_string(keepMask_.size()));
    }
    return keepMask_[leafIndex_++];
  }

  // consumes the next leaf and returns true when the column filter drops it, so callers can
  // skip producing its value (e.g. formatting a readable string that is never written); a
  // kept leaf is left unconsumed for the regular visit
  bool dropLeaf() {
    if (keepMask_.empty()) return false;
    if (leafIndex_ < keepMask_.size() && keepMask_[leafIndex_]) return false;
    keepColumn();  // throws on a traversal desync, same as the regular visit would
    return true;
  }

 private:
  Path path_;
  UtcTime createTime_;
  // on the heap and co-owned by the TimedOutputStream inside the parquet writer
  // chain, which keeps this object freely movable
  std::shared_ptr<SerdeWriterStats> stats_;
  std::shared_ptr<arrow::io::OutputStream> outputStream_;
  // non-owning handle to the ParquetFileWriter owned by writer_ (kept so close()
  // can surface footer errors); a unique_ptr with a no-op deleter only for its
  // reset-on-move semantics, which keeps the defaulted move operations correct
  struct NoopDeleter {
    void operator()(parquet::ParquetFileWriter *) const {}
  };
  std::unique_ptr<parquet::ParquetFileWriter, NoopDeleter> fileWriter_;
  detail::BinaryAwareStreamWriter writer_;
  std::vector<bool> keepMask_;
  std::vector<bool> stringBinaryMask_;
  std::vector<StructInfo> structInfos_;
  size_t leafIndex_ = 0;
  size_t leafPos_ = 0;
  size_t structIdx_ = 0;
  bool isOk_{true};
  bool closed_{false};
};

template <typename T>
SerdeObjectWriter<T> &operator<<(SerdeObjectWriter<T> &writer, parquet::EndRowGroupType) {
  writer.endRowGroup();
  return writer;
}

}  // namespace hf3fs::analytics
