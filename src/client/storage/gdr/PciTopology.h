#pragma once

#include <filesystem>
#include <limits>
#include <span>

#include "common/utils/RDMAAffinity.h"

namespace hf3fs::gdr {

struct PciDevice {
  unsigned id;
  std::filesystem::path path;
};

// Canonical sysfs paths start with /sys/devices/pciDDDD:BB. Require the same
// PCI root (a NUMA node alone is insufficient); registration is the final test.
inline net::RDMAAffinity selectHcas(const std::filesystem::path &gpu, std::span<const PciDevice> devices) {
  auto root = [](auto path) {
    for (; path.has_relative_path(); path = path.parent_path()) {
      if (path.filename().string().starts_with("pci") && path.parent_path().filename() == "devices") return path;
    }
    return std::filesystem::path{};
  };
  auto gpuRoot = root(gpu);
  net::RDMAAffinity result{0, 0};
  if (gpuRoot.empty()) return result;
  auto best = std::numeric_limits<int>::max();
  for (const auto &[id, path] : devices) {
    auto bit = net::RDMAAffinity::bit(id);
    if (!bit || root(path) != gpuRoot) continue;
    result.allowed |= bit;
    auto hops = path.lexically_relative(gpu);
    auto distance = std::distance(hops.begin(), hops.end());
    if (distance < best) {
      result.preferred = 0;
      best = distance;
    }
    if (distance == best) result.preferred |= bit;
  }
  return result;
}

}  // namespace hf3fs::gdr
