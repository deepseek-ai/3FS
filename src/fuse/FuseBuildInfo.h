#pragma once

#include <string_view>

namespace hf3fs::fuse {

inline constexpr std::string_view kFuseBuildSection = ".hf3fs.build";

std::string_view fuseBuildMode();
std::string_view fuseBuildMetadata();

}  // namespace hf3fs::fuse
