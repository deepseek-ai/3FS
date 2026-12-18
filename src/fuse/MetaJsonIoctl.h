#pragma once

#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "common/utils/Result.h"

namespace hf3fs::fuse {
// Reserved transport for future operations bound to an opened file/directory.
// Pure byte framing; identity comes separately from the FUSE inode, never JSON.
struct MetaJsonIoctl {
  static Result<std::string> request(std::span<const char> input, size_t outputSize);
  static Result<std::vector<char>> response(std::string_view payload, size_t capacity);
};
}  // namespace hf3fs::fuse
