#pragma once

#include <folly/logging/xlog.h>
#include <numeric>
#include <optional>
#include <parquet/exception.h>
#include <parquet/schema.h>

#include "SerdeStructVisitor.h"
#include "common/serde/Serde.h"
#include "common/utils/Result.h"
#include "common/utils/TypeTraits.h"

namespace hf3fs::analytics {

template <serde::SerdeType SerdeType>
class SerdeSchemaBuilder : public BaseStructVisitor<SerdeSchemaBuilder<SerdeType>> {
 public:
  /// @param filter           Optional column keep/drop predicate (see ColumnFilter).
  /// @param stringAsBinary   Optional per-column predicate on a string column's flattened full
  ///                         name; a column it accepts is written as parquet BINARY (BYTE_ARRAY
  ///                         without the UTF-8 logical type). nullopt keeps every string column
  ///                         STRING (the default).
  SerdeSchemaBuilder(ColumnFilter filter = {}, std::optional<ColumnFilter> stringAsBinary = std::nullopt)
      : filter_(std::move(filter)),
        stringAsBinary_(std::move(stringAsBinary)) {}

  std::shared_ptr<parquet::schema::GroupNode> getSchema() {
    try {
      fields_.clear();
      leafMask_.clear();
      leafNames_.clear();
      stringBinaryMask_.clear();
      structInfos_.clear();
      names_.reset();
      structKeptCount_ = 0;
      optionalDepth_ = 0;
      forcedKeepDepth_ = 0;
      this->visit<SerdeType>("");
      return std::static_pointer_cast<parquet::schema::GroupNode>(
          parquet::schema::GroupNode::Make("schema", parquet::Repetition::REQUIRED, fields_));
    } catch (const parquet::ParquetException &ex) {
      XLOGF(CRITICAL, "Failed to build schema of type {}, error: {}", nameof::nameof_full_type<SerdeType>(), ex.what());
      return nullptr;
    }
  }

  // leaf position → keep? mask; empty when no filter (keep all).
  const std::vector<bool> &leafMask() const { return leafMask_; }
  const std::vector<StructInfo> &structInfos() const { return structInfos_; }
  // flattened full names of all leaf columns (before filtering), in traversal order
  const std::vector<std::string> &leafFullNames() const { return leafNames_; }
  // one entry per leaf column, in the same order as leafMask(); true when the leaf is a string
  // column opted into BINARY (no UTF-8 logical type) via stringAsBinary. Mirrors the physical
  // schema the writer produces, so the writer can pick its per-column write path by position.
  const std::vector<bool> &stringBinaryMask() const { return stringBinaryMask_; }

 public:
  // default
  template <typename T>
  void visit(std::string_view k) = delete;

  template <>
  void visit<bool>(std::string_view k) {
    auto fullName = getFieldFullName(k);
    XLOGF(DBG3, "bool visit({}), fullname: \'{}\'", k, fullName);
    if (!keepColumn(fullName)) return;
    fields_.push_back(parquet::schema::PrimitiveNode::Make(fullName,
                                                           repetition(),
                                                           parquet::LogicalType::None(),
                                                           parquet::Type::BOOLEAN));
  }

  template <>
  void visit<int8_t>(std::string_view k) {
    auto fullName = getFieldFullName(k);
    XLOGF(DBG3, "int8_t visit({}), fullname: \'{}\'", k, fullName);
    if (!keepColumn(fullName)) return;
    fields_.push_back(parquet::schema::PrimitiveNode::Make(fullName,
                                                           repetition(),
                                                           parquet::LogicalType::Int(8, true),
                                                           parquet::Type::INT32));
  }

  template <>
  void visit<uint8_t>(std::string_view k) {
    auto fullName = getFieldFullName(k);
    XLOGF(DBG3, "uint8_t visit({}), fullname: \'{}\'", k, fullName);
    if (!keepColumn(fullName)) return;
    fields_.push_back(parquet::schema::PrimitiveNode::Make(fullName,
                                                           repetition(),
                                                           parquet::LogicalType::Int(8, false),
                                                           parquet::Type::INT32));
  }

  template <>
  void visit<int16_t>(std::string_view k) {
    auto fullName = getFieldFullName(k);
    XLOGF(DBG3, "int16_t visit({}), fullname: \'{}\'", k, fullName);
    if (!keepColumn(fullName)) return;
    fields_.push_back(parquet::schema::PrimitiveNode::Make(fullName,
                                                           repetition(),
                                                           parquet::LogicalType::Int(16, true),
                                                           parquet::Type::INT32));
  }

  template <>
  void visit<uint16_t>(std::string_view k) {
    auto fullName = getFieldFullName(k);
    XLOGF(DBG3, "uint16_t visit({}), fullname: \'{}\'", k, fullName);
    if (!keepColumn(fullName)) return;
    fields_.push_back(parquet::schema::PrimitiveNode::Make(fullName,
                                                           repetition(),
                                                           parquet::LogicalType::Int(16, false),
                                                           parquet::Type::INT32));
  }

  template <>
  void visit<int32_t>(std::string_view k) {
    auto fullName = getFieldFullName(k);
    XLOGF(DBG3, "int32_t visit({}), fullname: \'{}\'", k, fullName);
    if (!keepColumn(fullName)) return;
    fields_.push_back(parquet::schema::PrimitiveNode::Make(fullName,
                                                           repetition(),
                                                           parquet::LogicalType::Int(32, true),
                                                           parquet::Type::INT32));
  }

  template <>
  void visit<uint32_t>(std::string_view k) {
    auto fullName = getFieldFullName(k);
    XLOGF(DBG3, "uint32_t visit({}), fullname: \'{}\'", k, fullName);
    if (!keepColumn(fullName)) return;
    fields_.push_back(parquet::schema::PrimitiveNode::Make(fullName,
                                                           repetition(),
                                                           parquet::LogicalType::Int(32, false),
                                                           parquet::Type::INT32));
  }

  template <>
  void visit<int64_t>(std::string_view k) {
    auto fullName = getFieldFullName(k);
    XLOGF(DBG3, "int64_t visit({}), fullname: \'{}\'", k, fullName);
    if (!keepColumn(fullName)) return;
    fields_.push_back(parquet::schema::PrimitiveNode::Make(fullName,
                                                           repetition(),
                                                           parquet::LogicalType::Int(64, true),
                                                           parquet::Type::INT64));
  }

  template <>
  void visit<uint64_t>(std::string_view k) {
    auto fullName = getFieldFullName(k);
    XLOGF(DBG3, "uint64_t visit({}), fullname: \'{}\'", k, fullName);
    if (!keepColumn(fullName)) return;
    fields_.push_back(parquet::schema::PrimitiveNode::Make(fullName,
                                                           repetition(),
                                                           parquet::LogicalType::Int(64, false),
                                                           parquet::Type::INT64));
  }

  template <typename T>
    requires std::is_enum_v<T>
  void visit(std::string_view k) {
    auto fullName = getFieldFullName(k);
    XLOGF(DBG3, "enum visit({}), fullname: \'{}\'", k, fullName);
    if (!keepColumn(fullName)) return;
    fields_.push_back(parquet::schema::PrimitiveNode::Make(fullName,
                                                           repetition(),
                                                           parquet::LogicalType::Int(32, true),
                                                           parquet::Type::INT32));
  }

  template <serde::ConvertibleToString T>
  void visit(std::string_view k) {
    auto fullName = getFieldFullName(k);
    XLOGF(DBG3, "string visit({}), fullname: \'{}\'", k, fullName);
    if (!keepColumn(fullName)) return;
    // a string column may hold non-UTF-8 bytes: write it as BINARY (no logical type) when the
    // caller opted this column in via stringAsBinary, otherwise keep the STRING annotation
    bool binary = stringAsBinary_ && (*stringAsBinary_)(fullName);
    if (binary) stringBinaryMask_.back() = true;
    auto logicalType = binary ? parquet::LogicalType::None() : parquet::LogicalType::String();
    fields_.push_back(parquet::schema::PrimitiveNode::Make(fullName,
                                                           repetition(),
                                                           std::move(logicalType),
                                                           parquet::Type::BYTE_ARRAY));
  }

  template <StrongTyped T>
  void visit(std::string_view k) {
    XLOGF(DBG3, "strongtyped visit({}), fullname: '{}'", k, getFieldFullName(k));
    BaseStructVisitor<SerdeSchemaBuilder>::template visit<T>(k);
  }

  template <is_specialization<std::shared_ptr> T>
  void visit(std::string_view k) {
    XLOGF(DBG3, "shared_ptr visit({})", k);
    // SKIP.
  }

  template <is_specialization<CopyablePtr> T>
  void visit(std::string_view k) {
    XLOGF(DBG3, "shared_ptr visit({})", k);
    // SKIP.
  }

  template <serde::WithTimestampSerde T>
  void visit(std::string_view k) {
    auto fullName = getFieldFullName(k);
    XLOGF(DBG3, "timestamp visit({}), fullname: '{}'", k, fullName);
    if (!keepColumn(fullName)) return;
    fields_.push_back(parquet::schema::PrimitiveNode::Make(
        fullName,
        repetition(),
        parquet::LogicalType::Timestamp(true, parquet::LogicalType::TimeUnit::MICROS),
        parquet::Type::INT64));
  }

  template <serde::WithReadableSerdeMethod T>
  void visit(std::string_view k) {
    XLOGF(DBG3, "WithReadableSerdeMethod visit({})", k);
    visit<serde::SerdeToReadableReturnType<T>>(k);
  }

  template <serde::WithSerdeMethod T>
  void visit(std::string_view k) {
    XLOGF(DBG3, "WithSerdeMethod visit({})", k);
    visit<serde::SerdeToReturnType<T>>(k);
  }

  template <serde::WithReadableSerdeMemberMethod T>
  void visit(std::string_view k) {
    XLOGF(DBG3, "WithReadableSerdeMemberMethod visit({})", k);
    visit<serde::SerdeToReadableMemberMethodReturnType<T>>(k);
  }

  template <serde::WithSerdeMemberMethod T>
  void visit(std::string_view k) {
    XLOGF(DBG3, "WithSerdeMemberMethod visit({})", k);
    visit<serde::SerdeToMemberMethodReturnType<T>>(k);
  }

  template <serde::SerdeTypeWithoutSpecializedSerdeMethod T>
  void visit(std::string_view k) {
    XLOGF(DBG3, "serdetype visit({}), fullname: '{}'", k, getFieldFullName(k));
    size_t startMask = leafMask_.size();
    size_t startKept = structKeptCount_;
    auto entryIdx = structInfos_.size();
    structInfos_.push_back({});  // placeholder, filled at exit
    if (!k.empty()) names_.push(k);
    BaseStructVisitor<SerdeSchemaBuilder>::template visit<T>(k);
    if (!k.empty()) names_.pop();
    structInfos_[entryIdx] = {structKeptCount_ - startKept, leafMask_.size() - startMask, structInfos_.size()};
  }

  template <typename T>
    requires is_specialization_of_v<T, folly::Expected>
  void visit(std::string_view k) {
    XLOGF(DBG3, "result visit({}), fullname: '{}'", k, getFieldFullName(k));
    std::string errorColumnName = std::string{k} + kResultErrorTypeColumnSuffix;
    // without the error columns the ok/error rows cannot be told apart when reading,
    // so they bypass the column filter (same for the variant ValIdx column below)
    forcedKeepDepth_++;
    visit<typename T::error_type>(errorColumnName);
    forcedKeepDepth_--;
    // the value columns are null when the result holds an error
    optionalDepth_++;
    visit<typename T::value_type>(k);
    optionalDepth_--;
  }

  template <typename T>
    requires is_variant_v<T>
  void visit(std::string_view k) {
    XLOGF(DBG3, "variant visit({}), fullname: '{}'", k, getFieldFullName(k));
    std::string valIdxColumnName = std::string{k} + kVariantValueIndexColumnSuffix;
    forcedKeepDepth_++;
    visit<uint32_t>(valIdxColumnName);
    forcedKeepDepth_--;
    // only the active alternative gets values, the other alternatives are null
    optionalDepth_++;
    BaseStructVisitor<SerdeSchemaBuilder>::template visit<T>(k);
    optionalDepth_--;
  }

  template <typename T>
    requires is_vector_v<T> || is_set_v<T>
  void visit(std::string_view k) {
    auto fullName = getFieldFullName(k);
    XLOGF(DBG3, "container visit({}), fullname: \'{}\'", k, fullName);
    if (!keepColumn(fullName)) return;
    fields_.push_back(parquet::schema::PrimitiveNode::Make(fullName,
                                                           repetition(),
                                                           parquet::LogicalType::String(),
                                                           parquet::Type::BYTE_ARRAY));
  }

  template <typename T>
    requires is_optional_v<T>
  void visit(std::string_view k) {
    XLOGF(DBG3, "optional visit({}), fullname: '{}'", k, getFieldFullName(k));
    // expand the value type into its own (nullable) columns instead of a json string
    optionalDepth_++;
    visit<typename T::value_type>(k);
    optionalDepth_--;
  }

 private:
  parquet::Repetition::type repetition() const {
    return optionalDepth_ > 0 ? parquet::Repetition::OPTIONAL : parquet::Repetition::REQUIRED;
  }

  std::string getFieldFullName(std::string_view k) { return names_.fullName(k); }

  // records every leaf decision (keep/drop) by position; mask is shared with
  // Writer/Reader so they can replay the same decisions without name tracking
  bool keepColumn(const std::string &fullName) {
    leafNames_.push_back(fullName);
    bool keep = forcedKeepDepth_ > 0 || !filter_ || filter_(fullName);
    leafMask_.push_back(keep);
    // per-leaf default: not a BINARY string; the string visit() flips the entry it just pushed
    stringBinaryMask_.push_back(false);
    if (keep) structKeptCount_++;
    return keep;
  }

 private:
  parquet::schema::NodeVector fields_;
  ColumnNameTracker names_;
  ColumnFilter filter_;
  std::optional<ColumnFilter> stringAsBinary_;
  std::vector<bool> leafMask_;
  std::vector<std::string> leafNames_;
  std::vector<bool> stringBinaryMask_;
  std::vector<StructInfo> structInfos_;
  size_t structKeptCount_ = 0;
  size_t optionalDepth_ = 0;
  size_t forcedKeepDepth_ = 0;
};

// the entries of `names` that name no leaf column of SerdeType; lets callers catch
// include/exclude lists gone stale after struct field renames
template <serde::SerdeType SerdeType>
inline std::vector<std::string> unmatchedColumnNames(const std::vector<std::string> &names) {
  SerdeSchemaBuilder<SerdeType> builder;
  if (builder.getSchema() == nullptr) return names;
  const auto &leaves = builder.leafFullNames();
  std::unordered_set<std::string_view> leafSet(leaves.begin(), leaves.end());
  std::vector<std::string> unmatched;
  for (const auto &name : names) {
    if (!leafSet.contains(name)) unmatched.push_back(name);
  }
  return unmatched;
}

}  // namespace hf3fs::analytics
