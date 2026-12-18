#include <gtest/gtest.h>

#include "fuse/IoRing.h"

namespace hf3fs::test {
namespace {
using fuse::IoRing;

// the daemon rejects io ring shm files with no usable entry instead of building a 0-slot ring
TEST(TestIoRingEntries, IoRingEntriesOfTinyBuffer) {
  EXPECT_EQ(IoRing::ioRingEntries(0), 0);
  EXPECT_EQ(IoRing::ioRingEntries(IoRing::bytesRequired(-1)), 0);
  EXPECT_EQ(IoRing::ioRingEntries(IoRing::bytesRequired(0)), 0);
  EXPECT_EQ(IoRing::ioRingEntries(IoRing::bytesRequired(1) - 1), 0);
  for (int entries : {1, 2, 64, 4096}) {
    EXPECT_EQ(IoRing::ioRingEntries(IoRing::bytesRequired(entries)), entries);
  }
}

}  // namespace
}  // namespace hf3fs::test
