#pragma once

#include <cstdint>
#include <infiniband/verbs.h>
#include <optional>
#include <string_view>

#include "common/utils/Result.h"

namespace hf3fs::net {

inline constexpr uint32_t kGidTypeRoCEv2 = 2;

// Resolve the public kernel driver ID when opening a device context.
std::optional<uint32_t> queryGidDriverId(std::string_view deviceName) noexcept;

using GidIoctl = int (*)(int, unsigned long, void *);
// Compatibility helper for verbs versions without ibv_query_gid_ex.
// Query only the type: ioctl first, sysfs if unavailable. ENODATA returns type 0
// so a slot removed during the scan is not selected as RoCE v2.
Result<uint32_t> queryGidType(ibv_context *context,
                              uint8_t port,
                              int index,
                              std::optional<uint32_t> driverId,
                              GidIoctl ioctlFn = nullptr);

}  // namespace hf3fs::net
