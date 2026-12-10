#include "common/net/ib/PciTopology.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <fstream>
#include <iterator>
#include <regex>
#include <tuple>

#include "common/net/ib/IBDevice.h"

namespace hf3fs::net {
namespace {

constexpr std::array<std::string_view, 5> kTierNames{"PIX", "PXB", "PHB", "SYS", "UNKNOWN"};

std::string toLower(std::string_view s) {
  std::string out(s);
  std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) { return std::tolower(c); });
  return out;
}

std::optional<std::string> matchLower(std::string_view s, const std::regex &re) {
  return std::regex_match(s.begin(), s.end(), re) ? std::optional(toLower(s)) : std::nullopt;
}

std::optional<int> readNumaNode(const std::filesystem::path &deviceDir) {
  static const std::regex re("\\s*(-?[0-9]+)\\s*");
  std::ifstream ifs(deviceDir / "numa_node");
  std::string line;
  std::smatch m;
  if (deviceDir.empty() || !std::getline(ifs, line) || !std::regex_match(line, m, re)) {
    return std::nullopt;
  }
  int value = -1;
  const char *num = line.data() + m.position(1);
  return std::from_chars(num, num + m.length(1), value).ec == std::errc{} ? std::optional(value) : std::nullopt;
}

struct ResolvedPciDevice {
  std::vector<std::string> chain;  // [0] = "pciDDDD:BB", [1..] = "dddd:bb:dd.f" bridges + leaf device
  std::optional<int> numaNode;
};

std::optional<ResolvedPciDevice> resolvePciDevice(const std::filesystem::path &sysfsPath) {
  // Linux sysfs PCI host bridge directory name: "pciDDDD:BB" (e.g. "pci0000:16").
  static const std::regex rootRe("pci[[:xdigit:]]{4,}:[[:xdigit:]]{2}", std::regex::icase);
  std::error_code ec;
  auto canonicalPath = std::filesystem::canonical(sysfsPath, ec);
  if (ec) {
    return std::nullopt;
  }
  ResolvedPciDevice resolved;
  std::filesystem::path prefix, pciDir;  // pciDir: deepest PCI device directory (for numa_node)
  for (const auto &comp : canonicalPath) {
    prefix /= comp;
    auto name = comp.string();
    auto normalized = resolved.chain.empty() ? matchLower(name, rootRe)
                      : name.size() == 12    ? normalizePciBusId(name)
                                             : std::nullopt;
    if (normalized) {
      resolved.chain.push_back(std::move(*normalized));
      pciDir = prefix;
    }
  }
  if (resolved.chain.empty()) {
    return std::nullopt;
  }
  resolved.numaNode = readNumaNode(canonicalPath);
  if (!resolved.numaNode && pciDir != canonicalPath) {
    resolved.numaNode = readNumaNode(pciDir);
  }
  return resolved;
}

std::pair<PciDistanceTier, uint32_t> pciDistance(const ResolvedPciDevice &gpu, const ResolvedPciDevice &nic) {
  const auto &a = gpu.chain, &b = nic.chain;
  if (a[0] != b[0]) {
    bool sameNuma = gpu.numaNode && nic.numaNode && *gpu.numaNode >= 0 && *gpu.numaNode == *nic.numaNode;
    return {sameNuma ? PciDistanceTier::kPhb : PciDistanceTier::kSys, static_cast<uint32_t>(a.size() + b.size())};
  }
  size_t common = std::mismatch(a.begin(), a.end(), b.begin(), b.end()).first - a.begin();
  return {common >= 2 ? PciDistanceTier::kPix : PciDistanceTier::kPxb,
          static_cast<uint32_t>(a.size() + b.size() - 2 * common)};
}

}  // namespace

std::optional<std::string> normalizePciBusId(std::string_view bdf) {
  static const std::regex shortRe("[[:xdigit:]]{2}:[[:xdigit:]]{2}\\.[[:xdigit:]]");
  static const std::regex fullRe("[[:xdigit:]]{4}:[[:xdigit:]]{2}:[[:xdigit:]]{2}\\.[[:xdigit:]]");
  if (auto id = matchLower(bdf, shortRe)) {
    return "0000:" + *id;
  }
  return matchLower(bdf, fullRe);
}

PciDistanceTier parsePciDistanceTier(std::string_view name) {
  // "UNKNOWN" is not a valid config value, unrecognized names fall back to PHB.
  auto lower = toLower(name);
  auto it = std::find_if(kTierNames.begin(), kTierNames.end() - 1, [&](auto n) { return toLower(n) == lower; });
  return it == kTierNames.end() - 1 ? PciDistanceTier::kPhb : static_cast<PciDistanceTier>(it - kTierNames.begin());
}

std::string_view pciDistanceTierName(PciDistanceTier tier) {
  auto idx = static_cast<size_t>(tier);
  return idx < kTierNames.size() ? kTierNames[idx] : kTierNames.back();
}

std::vector<AffineIBDevice> PciTopology::rankDevices(std::string_view gpuPciBusId,
                                                     std::span<const std::pair<uint8_t, std::string>> ibDevices,
                                                     PciDistanceTier maxTier,
                                                     const std::filesystem::path &sysfsRoot) {
  auto normalizedGpu = normalizePciBusId(gpuPciBusId);
  if (!normalizedGpu) {
    return {};
  }
  auto gpu = resolvePciDevice(sysfsRoot / "bus" / "pci" / "devices" / *normalizedGpu);

  std::vector<AffineIBDevice> ranked;
  for (const auto &[devId, devName] : ibDevices) {
    // Reject names that could escape the sysfs class directory.
    if (devName.empty() || devName == "." || devName == ".." ||
        devName.find_first_of(std::string_view("/\\\0", 3)) != std::string::npos) {
      continue;
    }
    AffineIBDevice entry;
    entry.devId = devId;
    entry.devName = devName;
    auto nic = gpu ? resolvePciDevice(sysfsRoot / "class" / "infiniband" / devName / "device") : std::nullopt;
    if (nic) {
      std::tie(entry.tier, entry.hops) = pciDistance(*gpu, *nic);
    }
    if (entry.tier <= maxTier) {
      ranked.push_back(std::move(entry));
    }
  }
  std::sort(ranked.begin(), ranked.end(), [](const AffineIBDevice &a, const AffineIBDevice &b) {
    return std::tie(a.tier, a.hops, a.devId, a.devName) < std::tie(b.tier, b.hops, b.devId, b.devName);
  });
  return ranked;
}

std::vector<uint8_t> PciTopology::findAffineDevices(std::string_view gpuPciBusId,
                                                    PciDistanceTier maxTier,
                                                    const std::filesystem::path &sysfsRoot) {
  std::vector<std::pair<uint8_t, std::string>> ibDevices;
  for (const auto &dev : IBDevice::all()) {
    if (dev) {
      ibDevices.emplace_back(dev->id(), dev->name());
    }
  }
  auto ranked = rankDevices(gpuPciBusId, ibDevices, maxTier, sysfsRoot);
  auto end = std::find_if(ranked.begin(), ranked.end(), [&](auto &e) { return e.tier != ranked.front().tier; });
  std::vector<uint8_t> result;
  std::transform(ranked.begin(), end, std::back_inserter(result), [](auto &e) { return e.devId; });
  return result;
}

}  // namespace hf3fs::net
