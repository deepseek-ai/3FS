#pragma once

#include <cstdint>

namespace hf3fs::kvcache::detail {

// The user owns exactly length bytes on device. For host IO, the user
// provides both data and parity. Offsets are relative to the owning view.
struct FragmentLayout {
  constexpr FragmentLayout(uint64_t length, uint32_t k, uint32_t m, bool device)
      : length(length),
        fragmentLen(k && length ? (length - 1) / k + 1 : 0),
        k(k),
        total(k + m),
        direct(device && fragmentLen ? length / fragmentLen : total) {}

  constexpr uint64_t userBytes() const { return direct == total ? total * fragmentLen : length; }
  constexpr uint64_t scratchBytes() const { return (total - direct) * fragmentLen; }
  constexpr uint64_t offset(uint32_t i) const { return (i < direct ? i : i - direct) * fragmentLen; }
  constexpr uint64_t tail() const { return fragmentLen ? length % fragmentLen : 0; }

  uint64_t length;
  uint64_t fragmentLen;
  uint32_t k, total, direct;
};

}  // namespace hf3fs::kvcache::detail
