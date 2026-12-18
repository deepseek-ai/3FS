#pragma once

#include <cstddef>
#include <cstdint>
#include <sys/ioctl.h>

namespace hf3fs::net::detail {

// Only gidType is consumed. The remaining fields preserve the kernel ABI.
struct alignas(8) GidEntry {
  uint8_t unusedGid[16]{};
  uint32_t unusedIndex = 0;
  uint32_t unusedPort = 0;
  uint32_t gidType = 0;
  uint32_t unusedNetdevIndex = 0;
};

static_assert(sizeof(GidEntry) == 32 && alignof(GidEntry) == 8);
static_assert(offsetof(GidEntry, gidType) == 24);

// Stable Linux RDMA UAPI subset. Do not include rdma_user_ioctl_cmds.h here:
// older distro kernel headers conflict with rdma-core's rdma_driver_id enum.
struct GidIoctlAttr {
  uint16_t attrId;
  uint16_t len;
  uint16_t flags;
  uint16_t reserved;
  alignas(8) uint64_t data;
};

struct GidIoctlRequest {
  uint16_t length, objectId, methodId, numAttrs;
  alignas(8) uint64_t reserved1;
  uint32_t driverId, reserved2;
  GidIoctlAttr attrs[4];
};

static_assert(sizeof(GidIoctlAttr) == 16);
static_assert(offsetof(GidIoctlAttr, data) == 8);
static_assert(offsetof(GidIoctlRequest, attrs) == 24);
static_assert(sizeof(GidIoctlRequest) == 88);
// RDMA_VERBS_IOCTL encodes the 24-byte header, not the complete request.
inline constexpr unsigned long kGidIoctlCommand = _IOC(_IOC_READ | _IOC_WRITE, 0x1b, 1, 24);
inline constexpr uint16_t kMandatory = 1;

}  // namespace hf3fs::net::detail
