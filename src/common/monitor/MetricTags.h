#pragma once

#include <folly/logging/xlog.h>
#include <string_view>

namespace hf3fs::monitor {

// Only columns shared by counters and distributions are exposed. The unused
// distributions-only "method" column cannot be used by the common metrics API.
// Adding an enum value requires deploying the column to both tables first.
enum class TagKey {
  kHost,
  kPod,
  kInstance,
  kTag,
  kThread,
  kUid,
  kStatusCode,
  kMountName,
  kIo,
};

namespace detail {

inline std::string_view invalidTagName(TagKey key) {
  XLOGF(DFATAL, "Invalid metric TagKey: {}", static_cast<int>(key));
  return {};
}

}  // namespace detail

constexpr std::string_view tagName(TagKey key) {
  switch (key) {
    case TagKey::kHost:
      return "host";
    case TagKey::kPod:
      return "pod";
    case TagKey::kInstance:
      return "instance";
    case TagKey::kTag:
      return "tag";
    case TagKey::kThread:
      return "thread";
    case TagKey::kUid:
      return "uid";
    case TagKey::kStatusCode:
      return "statusCode";
    case TagKey::kMountName:
      return "mount_name";
    case TagKey::kIo:
      return "io";
  }
  return detail::invalidTagName(key);
}

}  // namespace hf3fs::monitor
