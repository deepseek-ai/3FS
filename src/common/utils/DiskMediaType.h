#pragma once

#include <cstdint>

namespace hf3fs {

enum class DiskMediaType : uint8_t {
  UNKNOWN = 0,
  HDD = 1,
  SSD = 2,
};

}  // namespace hf3fs
