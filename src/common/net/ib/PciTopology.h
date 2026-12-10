#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace hf3fs::net {

enum class PciDistanceTier : uint8_t {
  kPix = 0,
  kPxb = 1,
  kPhb = 2,
  kSys = 3,
  kUnknown = 4,
};

struct AffineIBDevice {
  uint8_t devId = 0;
  std::string devName;
  PciDistanceTier tier = PciDistanceTier::kUnknown;
  uint32_t hops = 0;

  bool operator==(const AffineIBDevice &) const = default;
};

std::optional<std::string> normalizePciBusId(std::string_view bdf);

PciDistanceTier parsePciDistanceTier(std::string_view name);

std::string_view pciDistanceTierName(PciDistanceTier tier);

class PciTopology {
 public:
  static std::vector<AffineIBDevice> rankDevices(std::string_view gpuPciBusId,
                                                 std::span<const std::pair<uint8_t, std::string>> ibDevices,
                                                 PciDistanceTier maxTier = PciDistanceTier::kPhb,
                                                 const std::filesystem::path &sysfsRoot = "/sys");

  static std::vector<uint8_t> findAffineDevices(std::string_view gpuPciBusId,
                                                PciDistanceTier maxTier = PciDistanceTier::kPhb,
                                                const std::filesystem::path &sysfsRoot = "/sys");
};

}  // namespace hf3fs::net
