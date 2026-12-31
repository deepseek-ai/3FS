#include "common/net/Allocator.h"
#include "common/utils/DownwardBytes.h"
#include "common/utils/Size.h"
#include "tests/GtestHelpers.h"

namespace hf3fs {
namespace {

std::vector<std::pair<size_t, bool>> logger;

struct Allocator {
 public:
  static constexpr size_t kDefaultSize = 1_MB;
  static std::uint8_t *allocate(size_t size) {
    size = std::max(size, kDefaultSize);
    logger.emplace_back(size, true);
    return new uint8_t[size];
  }

  static void deallocate(const uint8_t *buf, size_t size) {
    size = std::max(size, kDefaultSize);
    logger.emplace_back(size, false);
    delete[] buf;
  }
};

TEST(TestDownwardBytes, Normal) {
  ASSERT_EQ(logger.size(), 0);

  {
    DownwardBytes<Allocator> bytes;
    ASSERT_EQ(bytes.capacity(), 1_MB);
    ASSERT_EQ(logger.size(), 1);
    ASSERT_EQ(logger.back().first, 1_MB);
    ASSERT_TRUE(logger.back().second);
  }
  ASSERT_EQ(logger.size(), 2);
  ASSERT_EQ(logger.back().first, 1_MB);
  ASSERT_FALSE(logger.back().second);

  {
    DownwardBytes<Allocator> bytes;
    auto old = bytes.data();
    ASSERT_EQ(bytes.capacity(), 1_MB);
    ASSERT_EQ(logger.size(), 3);
    ASSERT_EQ(logger.back().first, 1_MB);
    ASSERT_TRUE(logger.back().second);

    std::vector<uint8_t> empty(512_KB, 'A');
    bytes.append(empty.data(), empty.size());
    ASSERT_EQ(bytes.data() + 512_KB, old);
    ASSERT_EQ(bytes.data()[0], 'A');
    ASSERT_EQ(bytes.data()[512_KB - 1], 'A');
    ASSERT_EQ(bytes.capacity(), 1_MB);
    ASSERT_EQ(bytes.size(), 512_KB);
    ASSERT_EQ(logger.size(), 3);

    std::fill(empty.begin(), empty.end(), 'B');
    bytes.append(empty.data(), empty.size());
    ASSERT_EQ(bytes.data() + 1_MB, old);
    ASSERT_EQ(bytes.data()[0], 'B');
    ASSERT_EQ(bytes.data()[512_KB - 1], 'B');
    ASSERT_EQ(bytes.data()[512_KB], 'A');
    ASSERT_EQ(bytes.data()[1_MB - 1], 'A');
    ASSERT_EQ(bytes.capacity(), 1_MB);
    ASSERT_EQ(bytes.size(), 1_MB);
    ASSERT_EQ(logger.size(), 3);

    std::fill(empty.begin(), empty.end(), 'C');
    bytes.append(empty.data(), 1);
    ASSERT_NE(bytes.data() + 1_MB + 1, old);
    ASSERT_EQ(bytes.data()[0], 'C');
    ASSERT_EQ(bytes.data()[1], 'B');
    ASSERT_EQ(bytes.data()[512_KB], 'B');
    ASSERT_EQ(bytes.data()[512_KB + 1], 'A');
    ASSERT_EQ(bytes.data()[1_MB], 'A');
    ASSERT_EQ(bytes.capacity(), 2_MB);
    ASSERT_EQ(bytes.size(), 1_MB + 1);
    ASSERT_EQ(logger.size(), 5);
    ASSERT_EQ(logger[3].first, 2_MB);
    ASSERT_TRUE(logger[3].second);
    ASSERT_EQ(logger[4].first, 1_MB);
    ASSERT_FALSE(logger[4].second);

    size_t offset, capacity;
    auto buf = bytes.release(offset, capacity);
    ASSERT_EQ(logger.size(), 5);
    ASSERT_EQ(bytes.data(), nullptr);
    ASSERT_EQ(bytes.size(), 0);
    ASSERT_EQ(bytes.capacity(), 0);
    ASSERT_EQ(offset, 1_MB - 1);
    ASSERT_EQ(capacity, 2_MB);
    ASSERT_EQ(buf[offset], 'C');
    Allocator::deallocate(buf, capacity);
  }
  ASSERT_EQ(logger.size(), 6);
  ASSERT_EQ(logger.back().first, 2_MB);
  ASSERT_FALSE(logger.back().second);

  {
    DownwardBytes<Allocator> bytes;
    ASSERT_EQ(bytes.capacity(), 1_MB);
    ASSERT_EQ(logger.size(), 7);
    ASSERT_EQ(logger.back().first, 1_MB);
    ASSERT_TRUE(logger.back().second);

    std::vector<uint8_t> empty(2_MB, 'A');
    bytes.append(empty.data(), empty.size());
    ASSERT_EQ(logger.size(), 9);
    ASSERT_EQ(logger.back().first, 1_MB);
    ASSERT_FALSE(logger.back().second);
    ASSERT_EQ(logger[7].first, 2_MB);
    ASSERT_TRUE(logger[7].second);
  }
  ASSERT_EQ(logger.size(), 10);
  ASSERT_EQ(logger.back().first, 2_MB);
  ASSERT_FALSE(logger.back().second);
}

// The reserve test keeps the buffer empty, so it only needs a token for each allocation.
struct CapacityOnlyAllocator {
  static constexpr size_t kDefaultSize = 0;
  static uint8_t *allocate(size_t) { return new uint8_t; }
  static void deallocate(uint8_t *buf, size_t) { delete buf; }
};

TEST(TestDownwardBytes, ReservePastFourGiB) {
  DownwardBytes<CapacityOnlyAllocator> bytes;
  bytes.reserve(2_GB + 1);
  bytes.reserve(4_GB + 1);
  EXPECT_EQ(bytes.capacity(), 4_GB + 2);
  EXPECT_EQ(bytes.size(), 0);

  size_t offset, capacity;
  auto buf = bytes.release(offset, capacity);
  EXPECT_EQ(offset, 4_GB + 2);
  EXPECT_EQ(capacity, 4_GB + 2);
  CapacityOnlyAllocator::deallocate(buf, capacity);
}

TEST(TestDownwardBytes, LargeUserBufferCapacity) {
  DownwardBytes<UserBufferAllocator> bytes;
  bytes.setBuffer(nullptr, 4_GB + 1);
  EXPECT_EQ(bytes.capacity(), 4_GB + 1);
  EXPECT_EQ(bytes.size(), 0);
}

TEST(TestDownwardBytes, LengthPastFourGiB) {
  DownwardBytes<void> bytes;
  uint8_t value{};
  bytes.append(&value, 4_GB - 1);
  bytes.append(&value, 1);
  EXPECT_EQ(bytes.size(), 4_GB);
  bytes.append(&value, 4_GB + 1);
  EXPECT_EQ(bytes.size(), 8_GB + 1);
}

struct TrackingAllocator {
  static constexpr size_t kDefaultSize = 64;
  static inline int64_t liveAllocs = 0;
  static inline int64_t zeroAllocs = 0;
  static inline int64_t nullDeallocs = 0;

  static void resetCounters() {
    liveAllocs = 0;
    zeroAllocs = 0;
    nullDeallocs = 0;
  }

  static uint8_t *allocate(size_t size) {
    if (size == 0) {
      ++zeroAllocs;
    }
    ++liveAllocs;
    return new uint8_t[size > 0 ? size : 1];
  }

  static void deallocate(const uint8_t *buf, size_t) {
    if (buf == nullptr) {
      ++nullDeallocs;
      return;
    }
    --liveAllocs;
    delete[] buf;
  }
};

TEST(TestDownwardBytes, MoveAssignmentFreesPreviousBuffer) {
  TrackingAllocator::resetCounters();
  {
    DownwardBytes<TrackingAllocator> dst;
    DownwardBytes<TrackingAllocator> src;
    const std::string_view payload = "hello";
    src.append(payload.data(), payload.size());
    EXPECT_EQ(TrackingAllocator::liveAllocs, 2);

    dst = std::move(src);
    EXPECT_EQ(TrackingAllocator::liveAllocs, 1);
    EXPECT_EQ(dst.toString(), payload);
    EXPECT_EQ(src.size(), 0u);
    EXPECT_EQ(src.capacity(), 0u);
    EXPECT_EQ(src.data(), nullptr);

    // Self move-assignment must be a no-op.
    auto &selfRef = dst;
    dst = std::move(selfRef);
    EXPECT_EQ(TrackingAllocator::liveAllocs, 1);
    EXPECT_EQ(dst.toString(), payload);
  }
  EXPECT_EQ(TrackingAllocator::liveAllocs, 0);
  EXPECT_EQ(TrackingAllocator::nullDeallocs, 0);
}

TEST(TestDownwardBytes, CopyMovedFromAndEmptyBuffers) {
  TrackingAllocator::resetCounters();
  {
    DownwardBytes<TrackingAllocator> movedFrom;
    DownwardBytes<TrackingAllocator> holder(std::move(movedFrom));
    EXPECT_EQ(movedFrom.data(), nullptr);
    EXPECT_EQ(movedFrom.capacity(), 0u);

    DownwardBytes<TrackingAllocator> copyOfMoved(movedFrom);
    EXPECT_EQ(copyOfMoved.size(), 0u);
    EXPECT_EQ(copyOfMoved.capacity(), 0u);
    EXPECT_EQ(copyOfMoved.data(), nullptr);
    EXPECT_EQ(TrackingAllocator::zeroAllocs, 0);

    DownwardBytes<TrackingAllocator> assignedFromMoved;
    const std::string_view payload = "abc";
    assignedFromMoved.append(payload.data(), payload.size());
    assignedFromMoved = movedFrom;
    EXPECT_EQ(assignedFromMoved.size(), 0u);

    // Copy-assigning non-empty source into a moved-from target must allocate cleanly without null dealloc.
    holder.append(payload.data(), payload.size());
    copyOfMoved = holder;
    EXPECT_EQ(copyOfMoved.toString(), payload);
    EXPECT_EQ(TrackingAllocator::nullDeallocs, 0);
  }
  EXPECT_EQ(TrackingAllocator::liveAllocs, 0);
  EXPECT_EQ(TrackingAllocator::zeroAllocs, 0);
  EXPECT_EQ(TrackingAllocator::nullDeallocs, 0);
}

TEST(TestDownwardBytes, ReserveAfterResetOrReleaseSkipsNullDeallocate) {
  TrackingAllocator::resetCounters();
  {
    DownwardBytes<TrackingAllocator> bytes;
    bytes.reset();
    EXPECT_EQ(TrackingAllocator::liveAllocs, 0);
    bytes.append(uint8_t{42});
    EXPECT_EQ(bytes.size(), 1u);
    EXPECT_EQ(bytes[0], 42);
    EXPECT_EQ(TrackingAllocator::nullDeallocs, 0);

    size_t offset = 0;
    size_t capacity = 0;
    uint8_t *raw = bytes.release(offset, capacity);
    TrackingAllocator::deallocate(raw, capacity);

    bytes.reserve(32);
    EXPECT_EQ(bytes.capacity(), 32u);
    EXPECT_EQ(bytes.size(), 0u);
    EXPECT_EQ(TrackingAllocator::nullDeallocs, 0);
  }
  EXPECT_EQ(TrackingAllocator::liveAllocs, 0);
  EXPECT_EQ(TrackingAllocator::nullDeallocs, 0);
}

TEST(TestDownwardBytes, AppendZeroBytesWithNullPointer) {
  TrackingAllocator::resetCounters();
  {
    DownwardBytes<TrackingAllocator> bytes;
    std::string_view empty;
    ASSERT_EQ(empty.data(), nullptr);
    bytes.append(empty.data(), empty.size());
    EXPECT_EQ(bytes.size(), 0u);

    bytes.reset();
    bytes.append(empty.data(), empty.size());
    EXPECT_EQ(bytes.size(), 0u);
    EXPECT_EQ(bytes.data(), nullptr);
    EXPECT_EQ(TrackingAllocator::liveAllocs, 0);
  }

  DownwardBytes<UserBufferAllocator> userBytes;
  userBytes.setBuffer(nullptr, 1024);
  userBytes.append(static_cast<const char *>(nullptr), 0);
  EXPECT_EQ(userBytes.size(), 0u);

  uint8_t backing[8]{};
  userBytes.setBuffer(backing, sizeof(backing));
  userBytes.append(static_cast<const char *>(nullptr), 0);
  EXPECT_EQ(userBytes.size(), 0u);
  userBytes.append(uint8_t{'Z'});
  EXPECT_EQ(userBytes.size(), 1u);
  EXPECT_EQ(userBytes[0], 'Z');
}

}  // namespace
}  // namespace hf3fs
