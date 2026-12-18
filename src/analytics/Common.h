#pragma once

#include <functional>
#include <numeric>
#include <string>
#include <type_traits>
#include <unordered_set>
#include <vector>

#include "common/serde/Serde.h"
#include "common/utils/StrongType.h"

namespace hf3fs::serde {

template <typename T>
using SerdeToReadableMemberMethodReturnType = std::invoke_result_t<decltype(&T::serdeToReadable), T>;

template <typename T>
using SerdeToMemberMethodReturnType = std::invoke_result_t<decltype(&T::serdeTo), T>;

template <typename T>
using SerdeToReadableReturnType = std::invoke_result_t<decltype(serde::SerdeMethod<T>::serdeToReadable), const T &>;

template <typename T>
using SerdeToReturnType = std::invoke_result_t<decltype(serde::SerdeMethod<T>::serdeTo), const T &>;

template <typename T>
concept ConvertibleToString = std::is_convertible_v<T, std::string>;

// opt a type into parquet TIMESTAMP (INT64 + isAdjustedToUTC + MICROS) by
// specialising this trait; the specialisation lives in this header so nothing
// outside src/analytics/ needs to change
template <typename T>
struct IsTimestampSerdeType : std::false_type {};
template <typename T>
concept WithTimestampSerde = IsTimestampSerdeType<T>::value;

template <typename T>
concept WithReadableSerdeMemberMethod = !StrongTyped<T> && !ConvertibleToString<T> && !WithTimestampSerde<T> &&
                                        requires(const T &t, SerdeToReadableMemberMethodReturnType<T> s) {
                                          {
                                            t.serdeToReadable()
                                          } -> std::convertible_to<SerdeToReadableMemberMethodReturnType<T>>;
                                          { T::serdeFromReadable(s) } -> std::convertible_to<Result<T>>;
                                        };

template <typename T>
concept WithReadableSerdeMethod =
    !StrongTyped<T> && !ConvertibleToString<T> && !WithTimestampSerde<T> && !WithReadableSerdeMemberMethod<T> &&
    requires(const T &t, SerdeToReadableReturnType<T> s) {
      { serde::SerdeMethod<T>::serdeToReadable(t) } -> std::convertible_to<SerdeToReadableReturnType<T>>;
      { serde::SerdeMethod<T>::serdeFromReadable(s) } -> std::convertible_to<Result<T>>;
    };

template <typename T>
concept WithSerdeMemberMethod =
    !StrongTyped<T> && !ConvertibleToString<T> && !WithTimestampSerde<T> && !WithReadableSerdeMemberMethod<T> &&
    !WithReadableSerdeMethod<T> && requires(const T &t, SerdeToMemberMethodReturnType<T> s) {
      { t.serdeTo() } -> std::convertible_to<SerdeToMemberMethodReturnType<T>>;
      { T::serdeFrom(s) } -> std::convertible_to<Result<T>>;
    };

template <typename T>
concept WithSerdeMethod =
    !StrongTyped<T> && !ConvertibleToString<T> && !WithTimestampSerde<T> && !WithReadableSerdeMemberMethod<T> &&
    !WithReadableSerdeMethod<T> && !WithSerdeMemberMethod<T> && requires(const T &t, SerdeToReturnType<T> s) {
      { serde::SerdeMethod<T>::serdeTo(t) } -> std::convertible_to<SerdeToReturnType<T>>;
      { serde::SerdeMethod<T>::serdeFrom(s) } -> std::convertible_to<Result<T>>;
    };

template <typename T>
concept SerdeTypeWithoutSpecializedSerdeMethod =
    serde::SerdeType<T> && !WithReadableSerdeMemberMethod<T> && !WithReadableSerdeMethod<T> &&
    !WithSerdeMemberMethod<T> && !WithSerdeMethod<T>;

}  // namespace hf3fs::serde

namespace hf3fs::analytics {

const std::string kVariantValueIndexColumnSuffix = "ValIdx";
const std::string kResultErrorTypeColumnSuffix = "Error";

// decides whether a leaf column (identified by its flattened full name) is kept;
// shared by the schema builder, the writer and the reader so the three traversals
// stay column-aligned; an empty filter keeps every column
using ColumnFilter = std::function<bool(std::string_view columnFullName)>;

inline ColumnFilter includeColumns(std::vector<std::string> names) {
  return [names = std::unordered_set<std::string>(names.begin(), names.end())](std::string_view name) {
    return names.count(std::string{name}) > 0;
  };
}

inline ColumnFilter excludeColumns(std::vector<std::string> names) {
  return [names = std::unordered_set<std::string>(names.begin(), names.end())](std::string_view name) {
    return names.count(std::string{name}) == 0;
  };
}

// tracks the flattened full name of the column being visited: the field names of the
// enclosing serde structs joined with '_', after dropping non-alphanumeric chars
// (including '_' itself: StructuredTraceLog wraps the payload in a field named "_",
// which must filter to nothing to keep the established column names of trace files)
class ColumnNameTracker {
 public:
  void reset() { parts_.clear(); }

  void push(std::string_view k) { parts_.push_back(filterOutInvalidChars(k)); }

  void pop() { parts_.pop_back(); }

  std::string fullName(std::string_view k) {
    push(k);
    auto name =
        std::accumulate(parts_.begin(), parts_.end(), std::string{}, [](const std::string &a, const std::string &b) {
          return a + (a.empty() ? std::string{} : std::string("_")) + b;
        });
    pop();
    return name;
  }

  static std::string filterOutInvalidChars(std::string_view k) {
    return std::accumulate(k.begin(), k.end(), std::string{}, [](const std::string &a, const char b) {
      if (('a' <= b && b <= 'z') || ('A' <= b && b <= 'Z') || ('0' <= b && b <= '9')) return a + b;
      return a;
    });
  }

 private:
  std::vector<std::string> parts_;
};

struct StructInfo {
  size_t keptColumns = 0;  // for SkipColumns(N)
  size_t maskEntries = 0;  // for leafIndex_ advance past filtered cols
  size_t nextIdx = 0;      // jump here in structInfos_ after consuming this struct
};

}  // namespace hf3fs::analytics

namespace hf3fs {
class UtcTime;
}  // namespace hf3fs
template <>
struct hf3fs::serde::IsTimestampSerdeType<hf3fs::UtcTime> : std::true_type {};
