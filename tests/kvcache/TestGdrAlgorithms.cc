#include <array>
#include <gtest/gtest.h>
#include <isa-l/crc.h>
#include <isa-l/erasure_code.h>
#include <random>
#include <vector>

#include "client/kvcache/FragmentLayout.h"
#include "client/storage/gdr/Kernel.h"
#include "client/storage/gdr/PciTopology.h"

namespace hf3fs::gdr {
namespace {

TEST(GdrAlgorithms, CRC32CMatchesStorageRegister) {
  constexpr CrcTable table;
  std::mt19937 rng(19);
  std::vector<uint8_t> bytes(kTile + 1);
  for (auto &byte : bytes) byte = rng();
  auto data = bytes.data() + 1;  // A slice need not be naturally aligned.
  EXPECT_EQ(table.extend(~0u, reinterpret_cast<const uint8_t *>("123456789"), 9), ~0xe3069283u);
  for (unsigned full = 0; full <= kThreads; ++full) {
    std::array<uint32_t, kThreads> tree{~0u};
    for (unsigned i = 0; i < full; ++i) {
      tree[i] = table.extend(tree[i], data + i * kLaneBytes, kLaneBytes);
    }
    for (unsigned step = 1, p = 0; step < kThreads; step *= 2, ++p) {
      for (unsigned i = 0; i + 2 * step <= full; i += 2 * step) {
        tree[i] = table.shift(tree[i], p) ^ tree[i + step];
      }
    }
    for (auto tail : {0u, 1u, 7u, kLaneBytes - 1}) {
      auto length = full * kLaneBytes + tail;
      if (length <= kTile) {
        EXPECT_EQ(table.finish(tree.data(), data, length), crc32_iscsi_base(data, length, ~0u)) << length;
      }
    }
  }
}

TEST(GdrAlgorithms, FieldMatchesIsalExhaustively) {
  for (unsigned a = 0; a < 256; ++a) {
    for (unsigned b = 0; b < 256; ++b) ASSERT_EQ(multiply(a, b), gf_mul(a, b));
  }
}

TEST(GdrAlgorithms, ParityAndRecovery) {
  for (int k : {4, 10}) {
    for (auto generate : {gf_gen_rs_matrix, gf_gen_cauchy1_matrix}) {
      constexpr int length = 263;
      std::vector<uint8_t> matrix((k + 2) * k), tables(k * 2 * 32);
      generate(matrix.data(), k + 2, k);
      ec_init_tables_base(k, 2, matrix.data() + k * k, tables.data());
      std::vector<std::array<uint8_t, length>> data(k + 2);
      std::vector<uint8_t *> ptrs;
      for (auto &part : data) ptrs.push_back(part.data());
      for (int i = 0; i < k; ++i) {
        for (int j = 0; j < length; ++j) data[i][j] = (j + i) * 57;
      }
      ec_encode_data_base(length, k, 2, tables.data(), ptrs.data(), ptrs.data() + k);
      auto apply = [&](int row, const auto &coefficients) {
        for (int j = 0; j < length; ++j) {
          uint8_t value = 0;
          for (int i = 0; i < k; ++i) value ^= multiply(ptrs[i][j], coefficients[row * k + i]);
          ASSERT_EQ(value, data[row][j]);
        }
      };
      apply(k, matrix);
      apply(k + 1, matrix);
      std::vector<uint8_t> selected(matrix.begin() + 2 * k, matrix.end()), inverse(k * k);
      ASSERT_EQ(gf_invert_matrix(selected.data(), inverse.data(), k), 0);
      ptrs.erase(ptrs.begin(), ptrs.begin() + 2);
      apply(0, inverse);
      apply(1, inverse);
    }
  }
}

TEST(GdrAlgorithms, FragmentBoundsIncludePaddingOnlyFragments) {
  using kvcache::detail::FragmentLayout;
  for (unsigned k : {2, 4, 10, 17, 254}) {
    for (unsigned length = 1; length < 8192; ++length) {
      auto gpu = FragmentLayout(length, k, 2, true);
      auto host = FragmentLayout(length, k, 2, false);
      ASSERT_EQ(gpu.userBytes(), length);
      ASSERT_EQ(host.scratchBytes(), 0);
      ASSERT_EQ(host.userBytes(), uint64_t(k + 2) * ((length + k - 1) / k));
      ASSERT_EQ(gpu.direct * gpu.fragmentLen + gpu.tail(), length);
      ASSERT_LT(k * gpu.fragmentLen - length, k);
      for (unsigned i = 0; i < k + 2; ++i) {
        ASSERT_LE(gpu.offset(i) + gpu.fragmentLen, i < gpu.direct ? gpu.userBytes() : gpu.scratchBytes());
        ASSERT_EQ(host.offset(i), uint64_t(i) * gpu.fragmentLen);
      }
    }
  }
}

TEST(GdrTopology, DisjointRootsAndSparseRegistrations) {
  using net::RDMAAffinity;
  const std::array devices{
      PciDevice{1, "/sys/devices/pci0000:00/00:01.0/01:00.0"},
      PciDevice{6, "/sys/devices/pci0000:00/00:02.0/02:00.0"},
      PciDevice{15, "/sys/devices/pci0000:80/80:03.0/81:00.0"},
      PciDevice{2, {}},
  };
  auto left = selectHcas("/sys/devices/pci0000:00/00:02.0/03:00.0", devices);
  auto right = selectHcas("/sys/devices/pci0000:80/80:03.0/82:00.0", devices);
  EXPECT_EQ(left, RDMAAffinity(0x42, 0x40));
  EXPECT_EQ(right, RDMAAffinity(0x8000, 0x8000));
  EXPECT_EQ((left & right).allowed, 0);
  EXPECT_TRUE((left & right).required);
  EXPECT_EQ((left & RDMAAffinity{}), left);
  EXPECT_EQ((RDMAAffinity{} & right), right);
  EXPECT_EQ((left & RDMAAffinity(2, 2)), RDMAAffinity(2, 0));
  EXPECT_EQ(left.registeredOn(0x42), left);
  EXPECT_EQ(left.registeredOn(2), RDMAAffinity(2, 0));
  EXPECT_EQ(left.registeredOn(0), RDMAAffinity(0, 0));
  EXPECT_FALSE(left.registeredOn(0x8000).allowed);
  EXPECT_TRUE(left.registeredOn(0).required);
  EXPECT_NE(RDMAAffinity().key(), RDMAAffinity(0xffff, 0xffff).key());
  EXPECT_FALSE(selectHcas({}, devices).allowed);
  EXPECT_FALSE(left.allows(16));
  EXPECT_FALSE(left.allows(-1));
}

}  // namespace
}  // namespace hf3fs::gdr
