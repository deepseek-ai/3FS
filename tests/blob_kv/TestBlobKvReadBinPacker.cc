#include <gtest/gtest.h>
#include <vector>

#include "client/blob_kv/ReadBinPacker.h"

namespace hf3fs::blob_kv {
namespace {

TEST(BlobKvReadBinPacker, AllFitInOneBin) {
  std::vector<uint32_t> lengths = {100, 200, 300, 400};
  auto bins = planReadBins(lengths, 1024);

  ASSERT_EQ(bins.size(), 1u);
  ASSERT_EQ(bins[0].slots.size(), 4u);
  EXPECT_EQ(bins[0].usedBytes, 1000u);

  uint32_t expectedOffset = 0;
  for (size_t i = 0; i < 4; i++) {
    EXPECT_EQ(bins[0].slots[i].readIndex, i);
    EXPECT_EQ(bins[0].slots[i].offsetInBuf, expectedOffset);
    expectedOffset += lengths[i];
  }
}

TEST(BlobKvReadBinPacker, SpillAcrossBins) {
  // capacity=500: bin0 gets 200+200, bin1 gets 200+200, bin2 gets 200
  std::vector<uint32_t> lengths = {200, 200, 200, 200, 200};
  auto bins = planReadBins(lengths, 500);

  ASSERT_EQ(bins.size(), 3u);
  ASSERT_EQ(bins[0].slots.size(), 2u);
  ASSERT_EQ(bins[1].slots.size(), 2u);
  ASSERT_EQ(bins[2].slots.size(), 1u);

  EXPECT_EQ(bins[0].slots[0].readIndex, 0u);
  EXPECT_EQ(bins[0].slots[0].offsetInBuf, 0u);
  EXPECT_EQ(bins[0].slots[1].readIndex, 1u);
  EXPECT_EQ(bins[0].slots[1].offsetInBuf, 200u);
  EXPECT_EQ(bins[1].slots[0].readIndex, 2u);
  EXPECT_EQ(bins[1].slots[0].offsetInBuf, 0u);
  EXPECT_EQ(bins[2].slots[0].readIndex, 4u);
  EXPECT_EQ(bins[2].slots[0].offsetInBuf, 0u);
}

TEST(BlobKvReadBinPacker, SingleLargeReadFillsBin) {
  std::vector<uint32_t> lengths = {1000};
  auto bins = planReadBins(lengths, 1000);

  ASSERT_EQ(bins.size(), 1u);
  ASSERT_EQ(bins[0].slots.size(), 1u);
  EXPECT_EQ(bins[0].slots[0].offsetInBuf, 0u);
  EXPECT_EQ(bins[0].usedBytes, 1000u);
}

TEST(BlobKvReadBinPacker, OffsetContiguityWithinBins) {
  std::vector<uint32_t> lengths = {100, 150, 200, 250, 300};
  auto bins = planReadBins(lengths, 400);

  size_t totalSlots = 0;
  for (auto &bin : bins) {
    EXPECT_LE(bin.usedBytes, 400u);
    uint32_t expectedOffset = 0;
    for (auto &slot : bin.slots) {
      EXPECT_EQ(slot.offsetInBuf, expectedOffset);
      expectedOffset += lengths[slot.readIndex];
      totalSlots++;
    }
    EXPECT_EQ(bin.usedBytes, expectedOffset);
  }
  // Every read is planned into exactly one bin (no overflow concept).
  EXPECT_EQ(totalSlots, lengths.size());
}

TEST(BlobKvReadBinPacker, SequentialOrderPreserved) {
  // Suffix-reuse invariant relies on sequential first-fit: readIndex values
  // across bins must be 0..n-1 in order.
  std::vector<uint32_t> lengths = {300, 300, 300, 300, 300, 300, 300};
  auto bins = planReadBins(lengths, 1000);

  size_t expected = 0;
  for (auto &bin : bins) {
    for (auto &slot : bin.slots) {
      EXPECT_EQ(slot.readIndex, expected);
      expected++;
    }
  }
  EXPECT_EQ(expected, lengths.size());
}

TEST(BlobKvReadBinPacker, EmptyInput) {
  std::vector<uint32_t> lengths;
  auto bins = planReadBins(lengths, 1024);
  EXPECT_TRUE(bins.empty());
}

}  // namespace
}  // namespace hf3fs::blob_kv
