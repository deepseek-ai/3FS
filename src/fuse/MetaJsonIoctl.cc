#include "MetaJsonIoctl.h"

#include <algorithm>

#include "lib/api/fuse.h"

namespace hf3fs::fuse {
Result<std::string> MetaJsonIoctl::request(std::span<const char> input, size_t outputSize) {
  if (outputSize < 2 || outputSize > lib::fuse::kMetaJsonIoctlMaxCapacity || input.size() != outputSize) {
    return makeError(StatusCode::kInvalidArg, "invalid meta JSON ioctl buffer capacity");
  }
  auto end = std::find(input.begin(), input.end(), '\0');
  if (end == input.begin() || end == input.end()) {
    return makeError(StatusCode::kInvalidArg, "meta JSON ioctl requires nonempty NUL-terminated JSON");
  }
  return std::string(input.begin(), end);
}

Result<std::vector<char>> MetaJsonIoctl::response(std::string_view payload, size_t capacity) {
  if (capacity < 2 || capacity > lib::fuse::kMetaJsonIoctlMaxCapacity) {
    return makeError(StatusCode::kInvalidArg, "invalid meta JSON ioctl buffer capacity");
  }
  if (payload.size() >= capacity) {
    return makeError(MetaCode::kFileTooLarge, "meta JSON ioctl response has no room for its NUL terminator");
  }
  if (payload.find('\0') != std::string_view::npos) {
    return makeError(StatusCode::kIOError, "meta JSON ioctl received an embedded NUL in the response");
  }
  std::vector<char> output(capacity, '\0');
  std::copy(payload.begin(), payload.end(), output.begin());
  return output;
}
}  // namespace hf3fs::fuse
