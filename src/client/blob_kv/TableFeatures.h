#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <string_view>

#include "common/serde/Serde.h"
#include "common/utils/Result.h"

namespace hf3fs::blob_kv {

// Ext4-style feature bitmasks persisted on TableRecord:
//   - compat: unknown bits are ignored.
//   - roCompat: unknown bits allow open/read, but reject put/delete with kReadOnlyMode.
//   - incompat: unknown bits reject open, read, write, and maintenance.
// Records predating this field decode with all bitmasks 0. Binaries predating this field
// drop it when rewriting a TableRecord; every Catalog writer (SDK, maintenance service, and
// CLI) must be upgraded before a table relies on any feature bit.
struct TableFeatures {
  SERDE_STRUCT_FIELD(compat, uint64_t{0});
  SERDE_STRUCT_FIELD(roCompat, uint64_t{0});
  SERDE_STRUCT_FIELD(incompat, uint64_t{0});

 public:
  enum class Category : uint8_t {
    kCompat = 0,
    kRoCompat = 1,
    kIncompat = 2,
  };

  struct Feature {
    Category category;
    uint64_t bit;
    std::string_view name;
  };

  static constexpr std::string_view kNoneName = "none";
  static constexpr std::string_view kUnknownPrefix = "unknown:";
  static constexpr std::array<Category, 3> kCategories = {
      Category::kCompat,
      Category::kRoCompat,
      Category::kIncompat,
  };

  static constexpr std::string_view categoryName(Category category) noexcept {
    switch (category) {
      case Category::kCompat:
        return "compat";
      case Category::kRoCompat:
        return "ro_compat";
      case Category::kIncompat:
        return "incompat";
    }
    return "unknown";
  }

  // Writers close Allocation outcomes and populate RemoveRef refs (required for journaled stats).
  static constexpr Feature kJournaledWrites{Category::kRoCompat, uint64_t{1} << 0, "journaled_writes"};
  // MetaChunks may store small value payloads inline after the KeyRecord (`KeyRecord.inlineSize > 0`).
  static constexpr Feature kInlineValues{Category::kIncompat, uint64_t{1} << 0, "inline_values"};
  // Table permits user keys longer than default `kMaxKeyLen` (128 bytes), up to `TableRecord.maxKeyLen` (<= 1024).
  static constexpr Feature kLongKeys{Category::kIncompat, uint64_t{1} << 1, "long_keys"};

  // Single source of truth for every feature supported by this binary.
  static constexpr std::array<Feature, 3> kKnown = {
      kJournaledWrites,
      kInlineValues,
      kLongKeys,
  };

  bool operator==(const TableFeatures &) const = default;
  constexpr bool empty() const noexcept { return compat == 0 && roCompat == 0 && incompat == 0; }

  constexpr uint64_t slot(Category category) const noexcept {
    switch (category) {
      case Category::kCompat:
        return compat;
      case Category::kRoCompat:
        return roCompat;
      case Category::kIncompat:
        return incompat;
    }
    return 0;
  }

  constexpr bool has(Feature feature) const noexcept { return (slot(feature.category) & feature.bit) != 0; }

  constexpr TableFeatures &add(Feature feature) noexcept {
    switch (feature.category) {
      case Category::kCompat:
        compat |= feature.bit;
        break;
      case Category::kRoCompat:
        roCompat |= feature.bit;
        break;
      case Category::kIncompat:
        incompat |= feature.bit;
        break;
    }
    return *this;
  }

  constexpr TableFeatures &operator|=(const TableFeatures &other) noexcept {
    compat |= other.compat;
    roCompat |= other.roCompat;
    incompat |= other.incompat;
    return *this;
  }

  static constexpr TableFeatures supported() noexcept {
    TableFeatures features{};
    for (const auto &feature : kKnown) {
      features.add(feature);
    }
    return features;
  }

  static constexpr TableFeatures defaultForNewTable() noexcept {
    return TableFeatures{.roCompat = supported().roCompat};
  }

  constexpr TableFeatures unsupported() const noexcept {
    constexpr auto sup = supported();
    return TableFeatures{
        .compat = compat & ~sup.compat,
        .roCompat = roCompat & ~sup.roCompat,
        .incompat = incompat & ~sup.incompat,
    };
  }

  // Single-line representation for CLI output, startup logs, and error messages.
  std::string toString() const;
  // Fails with kNotImplemented when carrying an unsupported incompat feature bit.
  Result<Void> checkReadable(std::string_view tableName) const;
  // Fails with kNotImplemented on unsupported incompat bits, or kReadOnlyMode on unsupported ro_compat bits.
  Result<Void> checkWritable(std::string_view tableName) const;

  static consteval bool validKnownFeatures() noexcept {
    std::array<uint64_t, 3> seen{};
    for (const auto &feature : kKnown) {
      const auto idx = static_cast<size_t>(feature.category);
      const bool singleBit = feature.bit != 0 && (feature.bit & (feature.bit - 1)) == 0;
      if (idx >= seen.size() || !singleBit || (seen[idx] & feature.bit) != 0 || feature.name.empty() ||
          feature.name.find_first_of(std::string_view(" ,:\0\t\r\n", 7)) != std::string_view::npos) {
        return false;
      }
      seen[idx] |= feature.bit;
    }
    return true;
  }
};
static_assert(TableFeatures::validKnownFeatures());

}  // namespace hf3fs::blob_kv

FMT_BEGIN_NAMESPACE

template <>
struct formatter<hf3fs::blob_kv::TableFeatures> : formatter<std::string_view> {
  template <typename FormatContext>
  auto format(const hf3fs::blob_kv::TableFeatures &features, FormatContext &ctx) const {
    return formatter<std::string_view>::format(features.toString(), ctx);
  }
};

FMT_END_NAMESPACE
