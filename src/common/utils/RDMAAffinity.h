#pragma once

#include <cstdint>

namespace hf3fs::net {

// Local connection constraints, never serialized. Host buffers are the identity
// for intersection. An empty intersection must NOT fall back to an arbitrary NIC.
struct RDMAAffinity {
  static constexpr unsigned kMaxDevices = 16;
  static constexpr uint16_t kAll = UINT16_MAX;
  static constexpr uint16_t bit(unsigned id) { return id < kMaxDevices ? uint16_t(1u << id) : 0; }

  constexpr RDMAAffinity() = default;
  constexpr RDMAAffinity(uint16_t allowed, uint16_t preferred)
      : allowed(allowed),
        preferred(preferred),
        required(true) {}

  uint16_t allowed = kAll;
  uint16_t preferred = kAll;
  bool required = false;

  constexpr bool allows(unsigned id) const { return allowed & bit(id); }
  constexpr bool prefers(unsigned id) const { return preferred & bit(id); }
  // Only devices that actually obtained an MR can participate in routing.
  constexpr RDMAAffinity registeredOn(uint16_t mask) const {
    return {uint16_t(allowed & mask), uint16_t(preferred & mask)};
  }

  constexpr bool operator==(const RDMAAffinity &) const = default;
  constexpr uint64_t key() const { return (uint64_t(required) << 32) | (uint32_t(allowed) << 16) | preferred; }
  constexpr RDMAAffinity operator&(RDMAAffinity other) const {
    if (!required) return other;
    if (!other.required) return *this;
    return {uint16_t(allowed & other.allowed), uint16_t(preferred & other.preferred)};
  }
};

}  // namespace hf3fs::net
