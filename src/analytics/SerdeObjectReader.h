#pragma once
#include <arrow/io/file.h>
#include <chrono>
#include <optional>
#include <parquet/stream_reader.h>
#include <type_traits>
#include <utility>
#include <variant>

#include "SerdeObjectVisitor.h"
#include "SerdeSchemaBuilder.h"
#include "common/serde/Serde.h"
#include "common/utils/Nameof.hpp"
#include "common/utils/StrongType.h"
#include "common/utils/TypeTraits.h"

namespace hf3fs::analytics {

namespace detail {

// counterpart of BinaryAwareStreamWriter: parquet::StreamReader only reads strings from UTF-8
// columns (its operator>> overloads hardcode CheckColumn(BYTE_ARRAY, ConvertedType::UTF8)), so
// this subclass adds reads of BINARY (BYTE_ARRAY without a logical type) string columns through
// the protected CheckColumn / Read entry points.
class BinaryAwareStreamReader : public parquet::StreamReader {
 public:
  BinaryAwareStreamReader(parquet::StreamReader &&reader)
      : StreamReader(std::move(reader)) {}

  void ReadBinary(std::string &v) {
    CheckColumn(parquet::Type::BYTE_ARRAY, parquet::ConvertedType::NONE);
    parquet::ByteArray ba;
    Read(&ba);
    v.assign(reinterpret_cast<const char *>(ba.ptr), ba.len);
  }

  void ReadBinary(std::optional<std::string> &v) {
    CheckColumn(parquet::Type::BYTE_ARRAY, parquet::ConvertedType::NONE);
    parquet::ByteArray ba;
    if (ReadOptional(&ba)) {
      v.emplace(reinterpret_cast<const char *>(ba.ptr), ba.len);
    } else {
      v.reset();
    }
  }
};

}  // namespace detail

template <serde::SerdeType SerdeType>
class SerdeObjectReader : public BaseObjectVisitor<SerdeObjectReader<SerdeType>> {
 public:
  SerdeObjectReader(parquet::StreamReader &&reader)
      : reader_(std::move(reader)) {}

  // when the file was written with a column filter, the same filter must be passed
  // here so the reader skips the very same fields and stays column-aligned
  static std::shared_ptr<SerdeObjectReader> open(const Path path, ColumnFilter columnFilter = {}) {
    // open file
    auto openStream = arrow::io::ReadableFile::Open(path.string());

    if (!openStream.ok()) {
      XLOGF(ERR, "Failed to open file input stream: {}, error: {}", path.string(), openStream.status().message());
      return nullptr;
    }

    std::shared_ptr<arrow::io::ReadableFile> infile;
    PARQUET_ASSIGN_OR_THROW(infile, openStream);

    try {
      auto fileReader = parquet::ParquetFileReader::Open(infile);
      // string columns are self-describing: BINARY ones (written via stringAsBinary) are read
      // as raw bytes, STRING ones through the regular UTF-8 path, so files written with and
      // without stringAsBinary are both readable without passing any option here
      std::vector<bool> binaryColumns;
      const auto *schema = fileReader->metadata()->schema();
      for (int i = 0; i < schema->num_columns(); i++) {
        const auto *column = schema->Column(i);
        binaryColumns.push_back(column->physical_type() == parquet::Type::BYTE_ARRAY &&
                                column->converted_type() == parquet::ConvertedType::NONE);
      }
      parquet::StreamReader streamReader{std::move(fileReader)};
      auto reader = std::make_shared<SerdeObjectReader>(std::move(streamReader));
      reader->binaryColumns_ = std::move(binaryColumns);
      SerdeSchemaBuilder<SerdeType> schemaBuilder(columnFilter);
      if (schemaBuilder.getSchema() == nullptr) {
        XLOGF(ERR,
              "Failed to build schema of type {} for reading: {}",
              nameof::nameof_short_type<SerdeType>(),
              path.string());
        return nullptr;
      }
      reader->keepMask_ = schemaBuilder.leafMask();
      return reader;
    } catch (const std::exception &ex) {
      XLOGF(ERR, "Failed to create stream reader: {}, error: {}", path.string(), ex.what());
      return nullptr;
    }
  }

  SerdeObjectReader &operator>>(SerdeType &v) {
    eof_ = eof();
    if (!bool(*this)) return *this;

    leafIndex_ = 0;
    try {
      visit("", v);
      reader_ >> parquet::EndRow;
    } catch (const std::exception &ex) {
      XLOGF(CRITICAL, "Failed to read from parquet file, error: {}", ex.what());
      isOk_ = false;
    }

    return *this;
  }

  operator bool() const { return ok() && !eof_; }

  bool ok() const { return isOk_; }

  bool eof() const { return reader_.eof(); }

  size_t numRows() const { return reader_.num_rows(); }

 public:
  // default
  template <typename T>
  void visit(std::string_view k, T &v) = delete;

  template <typename T>
    requires std::is_arithmetic_v<T>
  void visit(std::string_view k, T &v) {
    if (!keepColumn()) return;
    if (optionalReadDepth_ > 0) {
      std::optional<T> opt;
      reader_ >> opt;
      if (opt.has_value()) {
        v = *opt;
        sawValue_ = true;
      }
      XLOGF(DBG3, "arithmetic visit({}): {}", k, v);
      return;
    }
    reader_ >> v;
    XLOGF(DBG3, "arithmetic visit({}): {}", k, v);
  }

  template <typename T>
    requires std::is_enum_v<T>
  void visit(std::string_view k, T &v) {
    if (!keepColumn()) return;
    int32_t n;
    if (optionalReadDepth_ > 0) {
      std::optional<int32_t> opt;
      reader_ >> opt;
      if (!opt.has_value()) return;
      sawValue_ = true;
      n = *opt;
    } else {
      reader_ >> n;
    }
    XLOGF(DBG3, "enum visit({}): {}", k, n);
    auto result = magic_enum::enum_cast<T>(n);
    if (result) {
      v = *result;
    } else {
      XLOGF(CRITICAL, "Failed to parse enum {} from value: {}", nameof::nameof_short_type<T>(), n);
    }
  }

  template <serde::ConvertibleToString T>
  void visit(std::string_view k, T &v) {
    if (!keepColumn()) return;
    auto assign = [&v](std::string &&str) {
      if constexpr (std::is_assignable_v<T &, std::string &&>) {
        v = std::move(str);
      } else {
        // string-derived types (e.g. storage::InlineData) inherit std::string's
        // constructors but not its assignment operators: assign through the base
        static_cast<std::string &>(v) = std::move(str);
      }
    };
    const bool binary = currentColumnIsBinary();
    if (optionalReadDepth_ > 0) {
      std::optional<std::string> opt;
      if (binary) {
        reader_.ReadBinary(opt);
      } else {
        reader_ >> opt;
      }
      if (opt.has_value()) {
        assign(std::move(*opt));
        sawValue_ = true;
      }
      return;
    }
    if (binary) {
      std::string str;
      reader_.ReadBinary(str);
      assign(std::move(str));
    } else {
      reader_ >> v;
    }
    XLOGF(DBG3, "string visit({}): {}", k, v);
  }

  template <is_specialization<std::shared_ptr> T>
  void visit(std::string_view k, T &) {
    XLOGF(DBG3, "shared_ptr visit({})", k);
    // SKIP.
  }

  template <is_specialization<CopyablePtr> T>
  void visit(std::string_view k, T &) {
    XLOGF(DBG3, "CopyablePtr visit({})", k);
    // SKIP.
  }

  template <StrongTyped T>
  void visit(std::string_view k, T &v) {
    XLOGF(DBG3, "strongtyped visit({})", k);
    BaseObjectVisitor<SerdeObjectReader>::visit(k, v);
  }

  template <serde::WithReadableSerdeMethod T>
  void visit(std::string_view k, T &val) {
    XLOGF(DBG3, "WithReadableSerdeMethod visit({})", k);
    typename serde::SerdeToReadableReturnType<T> serialized{};
    if (!visitSubtree([&] { visit(k, serialized); }) && optionalReadDepth_ > 0) return;
    auto result = serde::SerdeMethod<T>::serdeFromReadable(serialized);
    if (result) {
      val = *result;
    } else {
      XLOGF(CRITICAL, "Failed to parse {} from value: {}", nameof::nameof_short_type<T>(), serialized);
    }
  }

  template <serde::WithSerdeMethod T>
  void visit(std::string_view k, T &val) {
    XLOGF(DBG3, "WithSerdeMethod visit({})", k);
    typename serde::SerdeToReturnType<T> serialized{};
    if (!visitSubtree([&] { visit(k, serialized); }) && optionalReadDepth_ > 0) return;
    auto result = serde::SerdeMethod<T>::serdeFrom(serialized);
    if (result) {
      val = *result;
    } else {
      XLOGF(CRITICAL, "Failed to parse {} from value: {}", nameof::nameof_short_type<T>(), serialized);
    }
  }

  template <serde::WithTimestampSerde T>
  void visit(std::string_view k, T &val) {
    if (!keepColumn()) return;
    std::chrono::microseconds us(0);
    if (optionalReadDepth_ > 0) {
      std::optional<std::chrono::microseconds> opt;
      reader_ >> opt;
      if (!opt.has_value()) return;
      sawValue_ = true;
      us = *opt;
    } else {
      reader_ >> us;
    }
    val = T::fromMicroseconds(us.count());
    XLOGF(DBG3, "timestamp visit({}): {}", k, us.count());
  }

  template <serde::WithReadableSerdeMemberMethod T>
  void visit(std::string_view k, T &val) {
    XLOGF(DBG3, "WithReadableSerdeMemberMethod visit({})", k);
    serde::SerdeToReadableMemberMethodReturnType<T> serialized{};
    if (!visitSubtree([&] { visit(k, serialized); }) && optionalReadDepth_ > 0) return;
    auto result = T::serdeFromReadable(serialized);
    if (result) {
      val = *result;
    } else {
      XLOGF(CRITICAL, "Failed to parse {} from value: {}", nameof::nameof_short_type<T>(), serialized);
    }
  }

  template <serde::WithSerdeMemberMethod T>
  void visit(std::string_view k, T &val) {
    XLOGF(DBG3, "WithSerdeMemberMethod visit({})", k);
    serde::SerdeToReadableMemberMethodReturnType<T> serialized{};
    if (!visitSubtree([&] { visit(k, serialized); }) && optionalReadDepth_ > 0) return;
    auto result = T::serdeFromReadable(serialized);
    if (result) {
      val = *result;
    } else {
      XLOGF(CRITICAL, "Failed to parse {} from value: {}", nameof::nameof_short_type<T>(), serialized);
    }
  }

  template <serde::SerdeTypeWithoutSpecializedSerdeMethod T>
  void visit(std::string_view k, T &val) {
    XLOGF(DBG3, "serdetype visit({})", k);
    BaseObjectVisitor<SerdeObjectReader>::visit(k, val);
  }

  template <typename T>
    requires is_specialization_of_v<T, folly::Expected>
  void visit(std::string_view k, T &val) {
    XLOGF(DBG3, "result visit({})", k);
    // column names are positional in the reader: the full names only label DBG3
    // logs, so skip building them (per row!) unless tracing is on
    std::string errorColumnName;
    if (XLOG_IS_ON(DBG3)) errorColumnName = std::string{k} + kResultErrorTypeColumnSuffix;

    Status status(StatusCode::kOK);
    typename T::value_type value;
    visit<typename T::error_type>(errorColumnName, status);

    if (status.isOK()) {
      visit<typename T::value_type>(k, value);
      val = std::move(value);
    } else {
      // the value columns hold nulls when the result is an error
      optionalReadDepth_++;
      visitSubtree([&] { visit<typename T::value_type>(k, value); });
      optionalReadDepth_--;
      val = makeError(status);
    }
  }

  template <typename T>
    requires is_variant_v<T>
  void visit(std::string_view k, T &val) {
    XLOGF(DBG3, "variant visit({})", k);
    // get the index of value
    std::string valIdxColumnName;
    if (XLOG_IS_ON(DBG3)) valIdxColumnName = std::string{k} + kVariantValueIndexColumnSuffix;
    uint32_t valIdx = 0;
    visit<uint32_t>(valIdxColumnName, valIdx);

    // read the active alternative in place, drain the nulls of the inactive ones
    uint32_t altIdx = 0;
    visitVariant<T>([&](std::string_view typeName, auto typeId) {
      using AltType = typename decltype(typeId)::type;
      std::string altTypeName;
      if (XLOG_IS_ON(DBG3)) altTypeName = std::string{k} + std::string{typeName};
      if (altIdx == valIdx) {
        visit(altTypeName, val.template emplace<AltType>());
      } else {
        AltType sink{};
        optionalReadDepth_++;
        visitSubtree([&] { visit(altTypeName, sink); });
        optionalReadDepth_--;
      }
      altIdx++;
    });
  }

  template <typename T>
    requires is_vector_v<T> || is_set_v<T>
  void visit(std::string_view k, T &val) {
    if (!keepColumn()) return;
    std::string str;
    if (optionalReadDepth_ > 0) {
      std::optional<std::string> opt;
      reader_ >> opt;
      if (!opt.has_value()) return;
      sawValue_ = true;
      str = std::move(*opt);
    } else {
      reader_ >> str;
    }
    XLOGF(DBG3, "container visit({}): {}", k, str);
    auto result = serde::fromJsonString(val, str);
    if (!result) {
      XLOGF(CRITICAL, "Failed to parse {} from json string: {}", nameof::nameof_short_type<T>(), str);
    }
  }

  template <typename T>
    requires is_optional_v<T>
  void visit(std::string_view k, T &val) {
    XLOGF(DBG3, "optional visit({})", k);
    using ValueType = typename T::value_type;
    ValueType value{};
    optionalReadDepth_++;
    bool saw = visitSubtree([&] { visit<ValueType>(k, value); });
    optionalReadDepth_--;
    if (saw) {
      val = std::move(value);
    } else {
      val = std::nullopt;
    }
  }

 private:
  bool keepColumn() {
    if (keepMask_.empty()) return true;
    if (leafIndex_ >= keepMask_.size()) {
      throw parquet::ParquetException("column traversal desync: leaf index " + std::to_string(leafIndex_) +
                                      " out of range " + std::to_string(keepMask_.size()));
    }
    return keepMask_[leafIndex_++];
  }

  // whether the physical column about to be read is a BINARY string column
  bool currentColumnIsBinary() const {
    auto column = static_cast<size_t>(reader_.current_column());
    return column < binaryColumns_.size() && binaryColumns_[column];
  }

  // visits a subtree of columns while tracking whether any of its leaves held a
  // value; used to tell a present optional (some leaf non-null) from an absent one
  template <typename F>
  bool visitSubtree(F &&f) {
    auto outerSaw = std::exchange(sawValue_, false);
    f();
    auto saw = sawValue_;
    sawValue_ = outerSaw || saw;
    return saw;
  }

 private:
  detail::BinaryAwareStreamReader reader_;
  // per physical column of the file: true for BINARY string columns
  std::vector<bool> binaryColumns_;
  size_t optionalReadDepth_ = 0;
  bool sawValue_ = false;
  std::vector<bool> keepMask_;
  size_t leafIndex_ = 0;
  bool isOk_{true};
  bool eof_{false};
};

}  // namespace hf3fs::analytics
