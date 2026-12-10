#pragma once

#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace hf3fs::lib::gdr {

inline constexpr uint32_t kProtocolMagic = 0x33465347u;  // "3FSG"
inline constexpr uint32_t kProtocolVersion = 1u;
inline constexpr size_t kPageSize = 65536u;
inline constexpr size_t kPciBusIdBufLen = 32u;
inline constexpr uint64_t kRegFlagAllowRelaxedOrdering = (1ULL << 0);

enum class Op : uint16_t {
  kProbe = 1,
  kRegister = 2,
  kUnregister = 3,
};

struct MsgHeader {
  uint32_t magic = kProtocolMagic;
  uint32_t version = kProtocolVersion;
  uint16_t op = 0;
  uint16_t flags = 0;
  uint32_t payloadSize = 0;
};

struct ProbeReq {
  char pciBusId[kPciBusIdBufLen] = {};
};

// errNo is 0 on success or a positive POSIX errno on failure.
struct ProbeRsp {
  int32_t errNo = 0;
  uint32_t alignment = 0;
  uint32_t affineNicCount = 0;
  uint32_t affineDevMask = 0;
  uint64_t maxRegBytes = 0;
  uint8_t supported = 0;
  uint8_t reserved[7] = {};
};

struct RegisterReq {
  char pciBusId[kPciBusIdBufLen] = {};
  uint64_t alignedIova = 0;
  uint64_t alignedLen = 0;
  uint64_t viewOffset = 0;
  uint64_t viewLen = 0;
  uint64_t flags = 0;
};

// errNo is 0 on success or a positive POSIX errno on failure.
struct RegisterRsp {
  int32_t errNo = 0;
  uint32_t affineDevMask = 0;
  uint8_t iovId[16] = {};
};

struct UnregisterReq {
  uint8_t iovId[16] = {};
};

// errNo is 0 on success or a positive POSIX errno on failure.
struct UnregisterRsp {
  int32_t errNo = 0;
};

static_assert(std::is_trivially_copyable_v<MsgHeader> && std::is_standard_layout_v<MsgHeader>);
static_assert(sizeof(MsgHeader) == 16);

static_assert(std::is_trivially_copyable_v<ProbeReq> && std::is_standard_layout_v<ProbeReq>);
static_assert(sizeof(ProbeReq) == 32);

static_assert(std::is_trivially_copyable_v<ProbeRsp> && std::is_standard_layout_v<ProbeRsp>);
static_assert(sizeof(ProbeRsp) == 32);

static_assert(std::is_trivially_copyable_v<RegisterReq> && std::is_standard_layout_v<RegisterReq>);
static_assert(sizeof(RegisterReq) == 72);

static_assert(std::is_trivially_copyable_v<RegisterRsp> && std::is_standard_layout_v<RegisterRsp>);
static_assert(sizeof(RegisterRsp) == 24);

static_assert(std::is_trivially_copyable_v<UnregisterReq> && std::is_standard_layout_v<UnregisterReq>);
static_assert(sizeof(UnregisterReq) == 16);

static_assert(std::is_trivially_copyable_v<UnregisterRsp> && std::is_standard_layout_v<UnregisterRsp>);
static_assert(sizeof(UnregisterRsp) == 4);

inline constexpr size_t kMaxPacketSize = sizeof(MsgHeader) + sizeof(RegisterReq);

}  // namespace hf3fs::lib::gdr
