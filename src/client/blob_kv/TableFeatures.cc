#include "client/blob_kv/TableFeatures.h"

namespace hf3fs::blob_kv {

std::string TableFeatures::toString() const {
  if (empty()) {
    return std::string(kNoneName);
  }
  std::string out;
  for (const Category category : kCategories) {
    const uint64_t mask = slot(category);
    if (mask == 0) {
      continue;
    }
    if (!out.empty()) {
      out.push_back(' ');
    }
    out.append(categoryName(category));
    out.push_back(':');
    bool first = true;
    uint64_t remaining = mask;
    for (const auto &feature : kKnown) {
      if (feature.category == category && (mask & feature.bit) != 0) {
        if (!first) {
          out.push_back(',');
        }
        out.append(feature.name);
        remaining &= ~feature.bit;
        first = false;
      }
    }
    if (remaining != 0) {
      if (!first) {
        out.push_back(',');
      }
      out.append(fmt::format("{}{:#x}", kUnknownPrefix, remaining));
    }
  }
  return out;
}

Result<Void> TableFeatures::checkReadable(std::string_view tableName) const {
  const uint64_t unknownIncompat = unsupported().incompat;
  if (unknownIncompat != 0) {
    return makeError(StatusCode::kNotImplemented,
                     fmt::format("Table {} requires unsupported features [{}] (supported: {}); upgrade BlobKV",
                                 tableName,
                                 TableFeatures{.incompat = unknownIncompat},
                                 supported()));
  }
  return Void{};
}

Result<Void> TableFeatures::checkWritable(std::string_view tableName) const {
  RETURN_ON_ERROR(checkReadable(tableName));
  const uint64_t unknownRoCompat = unsupported().roCompat;
  if (unknownRoCompat != 0) {
    return makeError(StatusCode::kReadOnlyMode,
                     fmt::format("Table {} requires unsupported features [{}] (supported: {}); upgrade BlobKV to write",
                                 tableName,
                                 TableFeatures{.roCompat = unknownRoCompat},
                                 supported()));
  }
  return Void{};
}

}  // namespace hf3fs::blob_kv
