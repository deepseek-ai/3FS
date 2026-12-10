#include <cstdint>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "common/net/ib/PciTopology.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::net {
namespace {

namespace fs = std::filesystem;

class SyntheticSysfs {
 public:
  SyntheticSysfs()
      : tmpDir_("pci-topo"),
        root_(tmpDir_.path().string()) {
    fs::create_directories(root_ / "bus" / "pci" / "devices");
    fs::create_directories(root_ / "class" / "infiniband");
  }

  const fs::path &root() const { return root_; }

  void addPciDevice(const fs::path &relPath, const std::string &bdf, std::optional<int> numaNode = std::nullopt) {
    auto devDir = root_ / "devices" / relPath;
    fs::create_directories(devDir);
    if (numaNode.has_value()) {
      writeFile(devDir / "numa_node", std::to_string(*numaNode) + "\n");
    }
    fs::create_directory_symlink(devDir, root_ / "bus" / "pci" / "devices" / bdf);
  }

  void addIbDevice(const std::string &devName, const fs::path &pciRelPath, std::optional<int> numaNode = std::nullopt) {
    auto devDir = root_ / "devices" / pciRelPath;
    fs::create_directories(devDir);
    if (numaNode.has_value()) {
      writeFile(devDir / "numa_node", std::to_string(*numaNode) + "\n");
    }
    auto ibDir = root_ / "class" / "infiniband" / devName;
    fs::create_directories(ibDir);
    fs::create_directory_symlink(devDir, ibDir / "device");
  }

  void addIbDeviceWithoutPciLink(const std::string &devName) {
    fs::create_directories(root_ / "class" / "infiniband" / devName);
  }

  void addIbDeviceWithDanglingLink(const std::string &devName) {
    auto ibDir = root_ / "class" / "infiniband" / devName;
    fs::create_directories(ibDir);
    fs::create_directory_symlink(root_ / "devices" / "nonexistent", ibDir / "device");
  }

 private:
  static void writeFile(const fs::path &path, const std::string &content) {
    std::ofstream ofs(path);
    ASSERT_TRUE(ofs.is_open()) << "failed to create " << path.string();
    ofs << content;
  }

  folly::test::TemporaryDirectory tmpDir_;
  fs::path root_;
};

TEST(TestPciTopology, NormalizePciBusId) {
  // Full 12-char BDF (lowercase and uppercase).
  EXPECT_EQ(normalizePciBusId("0000:19:00.0"), std::optional<std::string>("0000:19:00.0"));
  EXPECT_EQ(normalizePciBusId("0000:AF:1B.7"), std::optional<std::string>("0000:af:1b.7"));
  EXPECT_EQ(normalizePciBusId("ABCD:EF:01.a"), std::optional<std::string>("abcd:ef:01.a"));

  // Short 7-char BDF (prepends "0000:" and lowercases).
  EXPECT_EQ(normalizePciBusId("19:00.0"), std::optional<std::string>("0000:19:00.0"));
  EXPECT_EQ(normalizePciBusId("AB:CD.E"), std::optional<std::string>("0000:ab:cd.e"));

  // Invalid formats.
  EXPECT_FALSE(normalizePciBusId("").has_value());
  EXPECT_FALSE(normalizePciBusId("19:00").has_value());
  EXPECT_FALSE(normalizePciBusId("0000:19:00").has_value());
  EXPECT_FALSE(normalizePciBusId("0000:19:00.00").has_value());
  EXPECT_FALSE(normalizePciBusId("0000-19:00.0").has_value());
  EXPECT_FALSE(normalizePciBusId("0000:19-00.0").has_value());
  EXPECT_FALSE(normalizePciBusId("0000:19:00:0").has_value());
  EXPECT_FALSE(normalizePciBusId("19-00.0").has_value());
  EXPECT_FALSE(normalizePciBusId("19:00:0").has_value());
  EXPECT_FALSE(normalizePciBusId("0000:1g:00.0").has_value());
  EXPECT_FALSE(normalizePciBusId("zz:00.0").has_value());

  // Path traversal and embedded separator / NUL attacks.
  EXPECT_FALSE(normalizePciBusId("../00:00.0").has_value());
  EXPECT_FALSE(normalizePciBusId("../../etc/pw").has_value());
  EXPECT_FALSE(normalizePciBusId("0000:../00.0").has_value());
  EXPECT_FALSE(normalizePciBusId("0000:00:00/0").has_value());
  EXPECT_FALSE(normalizePciBusId("0000:19:00.0/..").has_value());
  EXPECT_FALSE(normalizePciBusId(std::string_view("19:00.0\0", 8)).has_value());
}

TEST(TestPciTopology, ParseAndFormatPciDistanceTier) {
  EXPECT_EQ(parsePciDistanceTier("PIX"), PciDistanceTier::kPix);
  EXPECT_EQ(parsePciDistanceTier("pix"), PciDistanceTier::kPix);
  EXPECT_EQ(parsePciDistanceTier("Pix"), PciDistanceTier::kPix);

  EXPECT_EQ(parsePciDistanceTier("PXB"), PciDistanceTier::kPxb);
  EXPECT_EQ(parsePciDistanceTier("pxb"), PciDistanceTier::kPxb);

  EXPECT_EQ(parsePciDistanceTier("PHB"), PciDistanceTier::kPhb);
  EXPECT_EQ(parsePciDistanceTier("phb"), PciDistanceTier::kPhb);

  EXPECT_EQ(parsePciDistanceTier("SYS"), PciDistanceTier::kSys);
  EXPECT_EQ(parsePciDistanceTier("sys"), PciDistanceTier::kSys);

  // Unknown strings default to PHB.
  EXPECT_EQ(parsePciDistanceTier(""), PciDistanceTier::kPhb);
  EXPECT_EQ(parsePciDistanceTier("UNKNOWN"), PciDistanceTier::kPhb);
  EXPECT_EQ(parsePciDistanceTier("NVL"), PciDistanceTier::kPhb);

  EXPECT_EQ(pciDistanceTierName(PciDistanceTier::kPix), "PIX");
  EXPECT_EQ(pciDistanceTierName(PciDistanceTier::kPxb), "PXB");
  EXPECT_EQ(pciDistanceTierName(PciDistanceTier::kPhb), "PHB");
  EXPECT_EQ(pciDistanceTierName(PciDistanceTier::kSys), "SYS");
  EXPECT_EQ(pciDistanceTierName(PciDistanceTier::kUnknown), "UNKNOWN");
}

TEST(TestPciTopology, RankDevicesCoversAllTiersHopsAndMaxTierFiltering) {
  SyntheticSysfs sysfs;

  // GPU under root complex pci0000:16, switch 0000:17:00.0, downstream port 0000:18:01.0 (chain len 5).
  sysfs.addPciDevice("pci0000:16/0000:16:00.0/0000:17:00.0/0000:18:01.0/0000:19:00.0", "0000:19:00.0", 0);

  // PIX devices at different hop distances (and equal-hop tie-breaking by devId).
  sysfs.addIbDevice("mlx5_pix_close", "pci0000:16/0000:16:00.0/0000:17:00.0/0000:18:01.0/0000:19:00.1", 0);  // 2 hops
  sysfs.addIbDevice("mlx5_pix_mid_b", "pci0000:16/0000:16:00.0/0000:17:00.0/0000:18:02.0/0000:1a:00.0", 0);  // 4 hops
  sysfs.addIbDevice("mlx5_pix_mid_a", "pci0000:16/0000:16:00.0/0000:17:00.0/0000:18:03.0/0000:1a:01.0", 0);  // 4 hops
  sysfs.addIbDevice("mlx5_pix_far", "pci0000:16/0000:16:00.0/0000:1b:00.0/0000:1c:00.0", 0);                 // 5 hops

  // PXB device: same root complex pci0000:16, different root port 0000:16:02.0 (commonDepth == 1, 6 hops).
  sysfs.addIbDevice("mlx5_pxb", "pci0000:16/0000:16:02.0/0000:1d:00.0", 0);

  // PHB device: different root complex pci0000:3a, same NUMA node 0 (hops = 5 + 3 = 8).
  sysfs.addIbDevice("mlx5_phb", "pci0000:3a/0000:3a:00.0/0000:3b:00.0", 0);

  // SYS devices: different root complex, different NUMA node 1 or unknown NUMA (-1).
  sysfs.addIbDevice("mlx5_sys", "pci0000:80/0000:80:00.0/0000:81:00.0", 1);
  sysfs.addIbDevice("mlx5_sys_nonuma", "pci0000:90/0000:90:00.0/0000:91:00.0", -1);

  // UNKNOWN devices: missing or dangling sysfs device symlink.
  sysfs.addIbDeviceWithoutPciLink("mlx5_unknown");
  sysfs.addIbDeviceWithDanglingLink("mlx5_dangling");

  // Intentionally pass devices in unsorted order, plus invalid path-traversal names.
  const std::vector<std::pair<uint8_t, std::string>> ibDevices{
      {9, "mlx5_dangling"},
      {8, "mlx5_unknown"},
      {7, "mlx5_sys_nonuma"},
      {6, "mlx5_sys"},
      {4, "mlx5_phb"},
      {2, "mlx5_pxb"},
      {0, "mlx5_pix_far"},
      {3, "mlx5_pix_mid_b"},
      {1, "mlx5_pix_mid_a"},
      {5, "mlx5_pix_close"},
      {10, "../mlx5_pix_close"},
      {11, "sub/mlx5_pix_close"},
      {12, ".."},
      {13, ""},
  };

  // Full ranking with maxTier = kUnknown.
  auto allRanked = PciTopology::rankDevices("19:00.0", ibDevices, PciDistanceTier::kUnknown, sysfs.root());
  ASSERT_EQ(allRanked.size(), 10u);

  EXPECT_EQ(allRanked[0], (AffineIBDevice{5, "mlx5_pix_close", PciDistanceTier::kPix, 2}));
  EXPECT_EQ(allRanked[1], (AffineIBDevice{1, "mlx5_pix_mid_a", PciDistanceTier::kPix, 4}));
  EXPECT_EQ(allRanked[2], (AffineIBDevice{3, "mlx5_pix_mid_b", PciDistanceTier::kPix, 4}));
  EXPECT_EQ(allRanked[3], (AffineIBDevice{0, "mlx5_pix_far", PciDistanceTier::kPix, 5}));
  EXPECT_EQ(allRanked[4], (AffineIBDevice{2, "mlx5_pxb", PciDistanceTier::kPxb, 6}));
  EXPECT_EQ(allRanked[5], (AffineIBDevice{4, "mlx5_phb", PciDistanceTier::kPhb, 8}));
  EXPECT_EQ(allRanked[6], (AffineIBDevice{6, "mlx5_sys", PciDistanceTier::kSys, 8}));
  EXPECT_EQ(allRanked[7], (AffineIBDevice{7, "mlx5_sys_nonuma", PciDistanceTier::kSys, 8}));
  EXPECT_EQ(allRanked[8], (AffineIBDevice{8, "mlx5_unknown", PciDistanceTier::kUnknown, 0}));
  EXPECT_EQ(allRanked[9], (AffineIBDevice{9, "mlx5_dangling", PciDistanceTier::kUnknown, 0}));

  // Uppercase full BDF input produces identical results.
  auto upperRanked = PciTopology::rankDevices("0000:19:00.0", ibDevices, PciDistanceTier::kUnknown, sysfs.root());
  EXPECT_EQ(upperRanked, allRanked);

  // maxTier = kPix: only the 4 PIX devices.
  auto pixOnly = PciTopology::rankDevices("0000:19:00.0", ibDevices, PciDistanceTier::kPix, sysfs.root());
  ASSERT_EQ(pixOnly.size(), 4u);
  for (const auto &dev : pixOnly) {
    EXPECT_EQ(dev.tier, PciDistanceTier::kPix);
  }
  EXPECT_EQ(pixOnly.front().devName, "mlx5_pix_close");
  EXPECT_EQ(pixOnly.back().devName, "mlx5_pix_far");

  // maxTier = kPxb: 4 PIX + 1 PXB.
  auto pxbMax = PciTopology::rankDevices("0000:19:00.0", ibDevices, PciDistanceTier::kPxb, sysfs.root());
  ASSERT_EQ(pxbMax.size(), 5u);
  EXPECT_EQ(pxbMax.back().devName, "mlx5_pxb");

  // maxTier = kPhb: 4 PIX + 1 PXB + 1 PHB.
  auto phbMax = PciTopology::rankDevices("0000:19:00.0", ibDevices, PciDistanceTier::kPhb, sysfs.root());
  ASSERT_EQ(phbMax.size(), 6u);
  EXPECT_EQ(phbMax.back().devName, "mlx5_phb");

  // maxTier = kSys: excludes UNKNOWN/dangling.
  auto sysMax = PciTopology::rankDevices("0000:19:00.0", ibDevices, PciDistanceTier::kSys, sysfs.root());
  ASSERT_EQ(sysMax.size(), 8u);
  EXPECT_EQ(sysMax.back().devName, "mlx5_sys_nonuma");
}

TEST(TestPciTopology, BestTierSelectionAndFallbackWhenHigherTiersAbsent) {
  SyntheticSysfs sysfs;

  // GPU on pci0000:50, NUMA 1.
  sysfs.addPciDevice("pci0000:50/0000:50:00.0/0000:51:00.0", "0000:51:00.0", 1);

  // Two PHB NICs (same NUMA 1, different root complexes) and one SYS NIC (NUMA 0).
  sysfs.addIbDevice("mlx5_phb_a", "pci0000:60/0000:60:00.0/0000:61:00.0", 1);
  sysfs.addIbDevice("mlx5_phb_b", "pci0000:70/0000:70:00.0/0000:71:00.0/0000:72:00.0", 1);
  sysfs.addIbDevice("mlx5_sys_other", "pci0000:10/0000:10:00.0/0000:11:00.0", 0);

  const std::vector<std::pair<uint8_t, std::string>> ibDevices{
      {0, "mlx5_sys_other"},
      {4, "mlx5_phb_b"},
      {2, "mlx5_phb_a"},
  };

  // Requiring PIX or PXB returns empty because only PHB/SYS exist.
  EXPECT_TRUE(PciTopology::rankDevices("0000:51:00.0", ibDevices, PciDistanceTier::kPix, sysfs.root()).empty());
  EXPECT_TRUE(PciTopology::rankDevices("0000:51:00.0", ibDevices, PciDistanceTier::kPxb, sysfs.root()).empty());

  // With maxTier = kSys, all 3 rank, and best-tier selection picks both PHB devices (sorted by hops) before SYS.
  auto ranked = PciTopology::rankDevices("0000:51:00.0", ibDevices, PciDistanceTier::kSys, sysfs.root());
  ASSERT_EQ(ranked.size(), 3u);

  const auto bestTier = ranked.front().tier;
  EXPECT_EQ(bestTier, PciDistanceTier::kPhb);
  std::vector<uint8_t> bestTierIds;
  for (const auto &entry : ranked) {
    if (entry.tier != bestTier) {
      break;
    }
    bestTierIds.push_back(entry.devId);
  }
  EXPECT_EQ(bestTierIds, (std::vector<uint8_t>{2, 4}));
  EXPECT_EQ(ranked[2].tier, PciDistanceTier::kSys);
  EXPECT_EQ(ranked[2].devId, 0u);
}

TEST(TestPciTopology, HandlesInvalidOrMissingGpuPathGracefully) {
  SyntheticSysfs sysfs;
  sysfs.addIbDevice("mlx5_0", "pci0000:16/0000:16:00.0/0000:17:00.0", 0);
  const std::vector<std::pair<uint8_t, std::string>> ibDevices{{0, "mlx5_0"}};

  // Invalid / traversal GPU BDF returns empty even with kUnknown.
  EXPECT_TRUE(PciTopology::rankDevices("../bad", ibDevices, PciDistanceTier::kUnknown, sysfs.root()).empty());
  EXPECT_TRUE(PciTopology::rankDevices("not-a-bdf", ibDevices, PciDistanceTier::kUnknown, sysfs.root()).empty());

  // Valid BDF missing from sysfs yields kUnknown (filtered out by kPhb, returned by kUnknown).
  EXPECT_TRUE(PciTopology::rankDevices("0000:ff:00.0", ibDevices, PciDistanceTier::kPhb, sysfs.root()).empty());
  auto unknownRes = PciTopology::rankDevices("0000:ff:00.0", ibDevices, PciDistanceTier::kUnknown, sysfs.root());
  ASSERT_EQ(unknownRes.size(), 1u);
  EXPECT_EQ(unknownRes[0], (AffineIBDevice{0, "mlx5_0", PciDistanceTier::kUnknown, 0}));
}

}  // namespace
}  // namespace hf3fs::net
