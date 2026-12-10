#include <atomic>
#include <chrono>
#include <cstring>
#include <folly/Random.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/GtestHelpers.h>
#include <gtest/gtest.h>
#include <map>
#include <string>
#include <thread>
#include <vector>

#include "SetupIB.h"
#include "common/net/ib/IBDevice.h"
#include "common/net/ib/RDMABuf.h"
#include "common/serde/Serde.h"
#include "common/utils/Coroutine.h"
#include "gtest/gtest.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::net {

class TestRDMARemoteBuf : public test::SetupIB {};

TEST_F(TestRDMARemoteBuf, Basic) {
  RDMARemoteBuf buf;
  ASSERT_FALSE(buf);
  for (auto rkey : buf.rkeys_) {
    EXPECT_EQ(rkey, RDMARemoteBuf::Rkey());
  }

  auto rdmaBuf = RDMABuf::allocate(4 << 20);
  ASSERT_TRUE(rdmaBuf);
  buf = rdmaBuf.toRemoteBuf();
  ASSERT_TRUE(buf);
}

TEST_F(TestRDMARemoteBuf, Subrange) {
  auto rdmaBuf = RDMABuf::allocate(4 << 20);
  ASSERT_TRUE(rdmaBuf);
  const auto buf = rdmaBuf.toRemoteBuf();
  ASSERT_TRUE(buf);
  ASSERT_EQ(buf.size(), 4 << 20);

  auto buf1 = buf;
  ASSERT_EQ(buf1, buf);
  ASSERT_EQ(buf1.advance(1 << 20), true);
  ASSERT_EQ(buf1.size(), 3 << 20);
  ASSERT_EQ(buf1.subtract(1 << 20), true);
  ASSERT_EQ(buf1.size(), 2 << 20);
  ASSERT_FALSE(buf1.advance(buf1.size() + 1));
  ASSERT_FALSE(buf1.subtract(buf1.size() + 1));

  ASSERT_NE(buf, buf1);
  ASSERT_EQ(buf.subrange(1 << 20, 2 << 20), buf1);
  ASSERT_EQ(buf.subrange(2 << 20, 1 << 20), buf1.subrange(1 << 20, 1 << 20));

  auto buf2 = buf;
  auto buf3 = buf2.first(1 << 20);
  auto buf4 = buf2.takeFirst(1 << 20);
  ASSERT_EQ(buf3, buf4);
  ASSERT_EQ(buf2, buf.subrange(1 << 20, 3 << 20));
  ASSERT_EQ(buf3.addr(), buf.addr());
  ASSERT_EQ(buf2.size(), 3 << 20);
  ASSERT_EQ(buf2.addr(), buf.addr() + (1 << 20));

  auto buf5 = buf;
  auto buf6 = buf.last(1 << 20);
  auto buf7 = buf5.takeLast(1 << 20);
  ASSERT_EQ(buf6, buf7);
  ASSERT_EQ(buf6, buf.subrange(3 << 20, 1 << 20));
  ASSERT_EQ(buf5.size(), 3 << 20);
  ASSERT_EQ(buf5.addr(), buf.addr());

  ASSERT_TRUE(buf.subrange(1 << 20, 3 << 20));
  ASSERT_FALSE(buf.subrange(4 << 20, 1));
  ASSERT_TRUE(buf.subrange(4 << 20, 0));
  ASSERT_TRUE(buf.first(buf.size()));
  ASSERT_TRUE(buf.last(buf.size()));
  ASSERT_FALSE(buf.first(buf.size() + 1));
  ASSERT_FALSE(buf.last(buf.size() + 1));

  auto buf8 = buf;
  ASSERT_FALSE(buf8.advance(buf.size() + 1));
  ASSERT_FALSE(buf8.subtract(buf.size() + 1));
}

TEST(TestRDMARemoteBufPure, SparseRkeySerdeRoundTrip) {
  static_assert(IBDevice::kMaxDeviceCnt == 16);
  EXPECT_EQ(IBDevice::kMaxDeviceCnt, 16u);

  auto rkeys = RDMARemoteBuf().rkeys();  // Rkey is private; reuse its array type
  rkeys[2] = {0x11223344u, 2};
  rkeys[7] = {0x55667788u, 7};
  rkeys[15] = {0x99aabbccu, 15};

  constexpr uint64_t kAddr = 0x7f0000100000ULL;
  constexpr size_t kSize = 65536u;
  RDMARemoteBuf src(kAddr, kSize, rkeys);

  auto wire = serde::serialize(src);
  // Wire format: addr (8) + size (8) + len (1) + 3 * (rkey (4) + devId (4)) = 41 bytes.
  EXPECT_EQ(wire.size(), sizeof(uint64_t) + sizeof(uint64_t) + sizeof(uint8_t) + 3u * (sizeof(uint32_t) + sizeof(int)));

  RDMARemoteBuf dst;
  ASSERT_OK(serde::deserialize(dst, wire));
  EXPECT_EQ(dst, src);
  EXPECT_EQ(dst.addr(), kAddr);
  EXPECT_EQ(dst.size(), kSize);

  EXPECT_EQ(dst.getRkey(2), std::optional<uint32_t>(0x11223344u));
  EXPECT_EQ(dst.getRkey(7), std::optional<uint32_t>(0x55667788u));
  EXPECT_EQ(dst.getRkey(15), std::optional<uint32_t>(0x99aabbccu));
  for (int devId = 0; devId < static_cast<int>(IBDevice::kMaxDeviceCnt); ++devId) {
    if (devId == 2 || devId == 7 || devId == 15) {
      EXPECT_EQ(dst.rkeys()[static_cast<size_t>(devId)].devId, devId);
    } else {
      EXPECT_EQ(dst.rkeys()[static_cast<size_t>(devId)].devId, -1);
      EXPECT_FALSE(dst.getRkey(devId).has_value());
    }
  }
  EXPECT_FALSE(dst.getRkey(-1).has_value());
  EXPECT_FALSE(dst.getRkey(static_cast<int>(IBDevice::kMaxDeviceCnt)).has_value());

  // Readable JSON serialization should also omit empty slots cleanly.
  auto json = serde::toJsonString(src);
  EXPECT_NE(json.find("\"devId\":2"), std::string::npos);
  EXPECT_NE(json.find("\"devId\":7"), std::string::npos);
  EXPECT_NE(json.find("\"devId\":15"), std::string::npos);
  EXPECT_EQ(json.find("\"devId\":-1"), std::string::npos);
}

TEST(TestRDMARemoteBufPure, DenseAndFullRkeySerdeRoundTrip) {
  {
    auto rkeys = RDMARemoteBuf().rkeys();  // Rkey is private; reuse its array type
    rkeys[0] = {0x1001u, 0};
    rkeys[1] = {0x2002u, 1};
    rkeys[2] = {0x3003u, 2};

    RDMARemoteBuf src(0x200000ULL, 131072u, rkeys);
    auto wire = serde::serialize(src);
    EXPECT_EQ(wire.size(),
              sizeof(uint64_t) + sizeof(uint64_t) + sizeof(uint8_t) + 3u * (sizeof(uint32_t) + sizeof(int)));

    RDMARemoteBuf dst;
    ASSERT_OK(serde::deserialize(dst, wire));
    EXPECT_EQ(dst, src);
    EXPECT_EQ(dst.getRkey(0), std::optional<uint32_t>(0x1001u));
    EXPECT_EQ(dst.getRkey(1), std::optional<uint32_t>(0x2002u));
    EXPECT_EQ(dst.getRkey(2), std::optional<uint32_t>(0x3003u));
    EXPECT_FALSE(dst.getRkey(3).has_value());
  }

  {
    auto rkeys = RDMARemoteBuf().rkeys();  // Rkey is private; reuse its array type
    for (size_t i = 0; i < IBDevice::kMaxDeviceCnt; ++i) {
      rkeys[i] = {0xabcd0000u + static_cast<uint32_t>(i), static_cast<int>(i)};
    }

    RDMARemoteBuf src(0x400000ULL, 262144u, rkeys);
    auto wire = serde::serialize(src);
    EXPECT_EQ(wire.size(),
              sizeof(uint64_t) + sizeof(uint64_t) + sizeof(uint8_t) +
                  IBDevice::kMaxDeviceCnt * (sizeof(uint32_t) + sizeof(int)));

    RDMARemoteBuf dst;
    ASSERT_OK(serde::deserialize(dst, wire));
    EXPECT_EQ(dst, src);
    for (size_t i = 0; i < IBDevice::kMaxDeviceCnt; ++i) {
      EXPECT_EQ(dst.getRkey(static_cast<int>(i)), std::optional<uint32_t>(0xabcd0000u + static_cast<uint32_t>(i)));
    }
  }
}

TEST(TestRDMARemoteBufPure, EmptyRkeysSerdeRoundTrip) {
  RDMARemoteBuf src(0x8000ULL, 4096u, {});
  auto wire = serde::serialize(src);
  EXPECT_EQ(wire.size(), sizeof(uint64_t) + sizeof(uint64_t) + sizeof(uint8_t));

  RDMARemoteBuf dst;
  ASSERT_OK(serde::deserialize(dst, wire));
  EXPECT_EQ(dst, src);
  EXPECT_EQ(dst.addr(), 0x8000ULL);
  EXPECT_EQ(dst.size(), 4096u);
  for (int devId = 0; devId < static_cast<int>(IBDevice::kMaxDeviceCnt); ++devId) {
    EXPECT_FALSE(dst.getRkey(devId).has_value());
  }
}

TEST(TestRDMARemoteBufPure, DeserializeRejectsMalformedRkeys) {
  auto appendRaw = [](std::string &buf, const auto &val) {
    const size_t pos = buf.size();
    buf.resize(pos + sizeof(val));
    std::memcpy(buf.data() + pos, &val, sizeof(val));
  };

  auto makeHeader = [&](uint64_t addr, uint64_t size, uint8_t len) {
    std::string wire;
    appendRaw(wire, addr);
    appendRaw(wire, size);
    appendRaw(wire, len);
    return wire;
  };

  // 1. devId == kMaxDeviceCnt rejected with kDataCorruption.
  {
    auto wire = makeHeader(0x10000ULL, 4096u, 1u);
    uint32_t rkey = 0x12345678u;
    int badDevId = static_cast<int>(IBDevice::kMaxDeviceCnt);
    appendRaw(wire, rkey);
    appendRaw(wire, badDevId);
    RDMARemoteBuf dst;
    ASSERT_ERROR(serde::deserialize(dst, wire), StatusCode::kDataCorruption);
  }

  // 2. devId > kMaxDeviceCnt rejected with kDataCorruption.
  {
    auto wire = makeHeader(0x10000ULL, 4096u, 1u);
    uint32_t rkey = 0x12345678u;
    int badDevId = 100;
    appendRaw(wire, rkey);
    appendRaw(wire, badDevId);
    RDMARemoteBuf dst;
    ASSERT_ERROR(serde::deserialize(dst, wire), StatusCode::kDataCorruption);
  }

  // 3. Negative devId rejected with kDataCorruption.
  {
    auto wire = makeHeader(0x10000ULL, 4096u, 1u);
    uint32_t rkey = 0x12345678u;
    int badDevId = -1;
    appendRaw(wire, rkey);
    appendRaw(wire, badDevId);
    RDMARemoteBuf dst;
    ASSERT_ERROR(serde::deserialize(dst, wire), StatusCode::kDataCorruption);
  }

  // 4. Truncated payload rejected with kSerdeInsufficientLength.
  {
    auto wire = makeHeader(0x10000ULL, 4096u, 1u);
    RDMARemoteBuf dst;
    ASSERT_ERROR(serde::deserialize(dst, wire), StatusCode::kSerdeInsufficientLength);
  }

  // 5. len > kMaxDeviceCnt rejected with kDataCorruption.
  {
    auto wire = makeHeader(0x10000ULL, 4096u, static_cast<uint8_t>(IBDevice::kMaxDeviceCnt + 1));
    for (size_t i = 0; i <= IBDevice::kMaxDeviceCnt; ++i) {
      uint32_t rkey = 0x1000u + static_cast<uint32_t>(i);
      int devId = static_cast<int>(i % IBDevice::kMaxDeviceCnt);
      appendRaw(wire, rkey);
      appendRaw(wire, devId);
    }
    RDMARemoteBuf dst;
    ASSERT_ERROR(serde::deserialize(dst, wire), StatusCode::kDataCorruption);
  }

  // 6. Duplicate devId rejected with kDataCorruption.
  {
    auto wire = makeHeader(0x10000ULL, 4096u, 2u);
    uint32_t rkey = 0x12345678u;
    int devId = 3;
    appendRaw(wire, rkey);
    appendRaw(wire, devId);
    appendRaw(wire, rkey);
    appendRaw(wire, devId);
    RDMARemoteBuf dst;
    ASSERT_ERROR(serde::deserialize(dst, wire), StatusCode::kDataCorruption);
  }

  // 7. addr + size wraparound rejected with kDataCorruption.
  {
    auto wire = makeHeader(UINT64_MAX - 16ULL, 64ULL, 0u);
    RDMARemoteBuf dst;
    ASSERT_ERROR(serde::deserialize(dst, wire), StatusCode::kDataCorruption);
  }
}

TEST(TestRDMARemoteBufPure, SubrangeRejectsOverflow) {
  RDMARemoteBuf remote(0x10000ULL, 4096u, {});
  EXPECT_TRUE(remote.subrange(0, 4096).valid());
  EXPECT_FALSE(remote.subrange(4097, 0).valid());
  EXPECT_FALSE(remote.subrange(SIZE_MAX - 16, 32).valid());
  EXPECT_FALSE(remote.subrange(16, SIZE_MAX).valid());

  RDMARemoteBuf nearMax(UINT64_MAX - 64ULL, 128u, {});
  EXPECT_TRUE(nearMax.subrange(64, 0).valid());
  EXPECT_FALSE(nearMax.subrange(65, 1).valid());
}

class TestRDMABuf : public test::SetupIB {};

TEST_F(TestRDMABuf, Default) {
  RDMABuf buf;
  ASSERT_FALSE(buf);
  ASSERT_FALSE(buf.toRemoteBuf());
  ASSERT_FALSE(buf.toRemoteBuf().getRkey(0));

  RDMABuf buf2 = buf;
  ASSERT_FALSE(buf2);
}

TEST_F(TestRDMABuf, Allocate) {
  std::queue<RDMABuf> bufs;
  for (auto i = 0; i < 100; i++) {
    auto size = folly::Random::rand32(8, 8 << 20);
    auto buf = RDMABuf::allocate(size);
    ASSERT_TRUE(buf);
    ASSERT_NE(buf.ptr(), nullptr);
    ASSERT_EQ(buf.size(), size);
    bufs.push(buf);
  }

  while (!bufs.empty()) {
    auto buf = std::move(bufs.front());
    bufs.pop();

    std::map<int, RDMABufMR> map;
    for (auto &dev : IBDevice::all()) {
      auto mr = buf.getMR(dev->id());
      map[dev->id()] = mr;
      ASSERT_NE(mr, nullptr);
    }
    ASSERT_TRUE(buf.toRemoteBuf());
    // ASSERT_EQ(buf.reregMR(), 0);
    // for (auto &dev : IBDevice::all()) {
    //   auto mr = buf.getMR(dev->id());
    //   ASSERT_NE(mr, nullptr);
    //   ASSERT_NE(mr, map[dev->id()]);
    // }
  }
}

TEST_F(TestRDMABuf, Subrange) {
  const auto buf = RDMABuf::allocate(4 << 20);
  ASSERT_TRUE(buf);
  ASSERT_EQ(buf.size(), 4 << 20);
  ASSERT_EQ(buf.capacity(), buf.size());

  auto buf1 = buf;
  ASSERT_EQ(buf1, buf);
  ASSERT_EQ(buf1.advance(1 << 20), true);
  ASSERT_EQ(buf1.capacity(), 4 << 20);
  ASSERT_EQ(buf1.size(), 3 << 20);
  ASSERT_EQ(buf1.subtract(1 << 20), true);
  ASSERT_EQ(buf1.capacity(), 4 << 20);
  ASSERT_EQ(buf1.size(), 2 << 20);
  ASSERT_FALSE(buf1.advance(buf1.size() + 1));
  ASSERT_FALSE(buf1.subtract(buf1.size() + 1));

  ASSERT_NE(buf, buf1);
  ASSERT_EQ(buf.subrange(1 << 20, 2 << 20), buf1);
  ASSERT_EQ(buf.subrange(2 << 20, 1 << 20), buf1.subrange(1 << 20, 1 << 20));

  auto buf2 = buf;
  auto buf3 = buf2.first(1 << 20);
  auto buf4 = buf2.takeFirst(1 << 20);
  ASSERT_EQ(buf3, buf4);
  ASSERT_EQ(buf2, buf.subrange(1 << 20, 3 << 20));
  ASSERT_EQ(buf3.ptr(), buf.ptr());
  ASSERT_EQ(buf2.size(), 3 << 20);
  ASSERT_EQ(buf2.ptr(), buf.ptr() + (1 << 20));

  auto buf5 = buf;
  auto buf6 = buf.last(1 << 20);
  auto buf7 = buf5.takeLast(1 << 20);
  ASSERT_EQ(buf6, buf7);
  ASSERT_EQ(buf6, buf.subrange(3 << 20, 1 << 20));
  ASSERT_EQ(buf5.size(), 3 << 20);
  ASSERT_EQ(buf5.ptr(), buf.ptr());

  ASSERT_TRUE(buf.subrange(1 << 20, 3 << 20));
  ASSERT_FALSE(buf.subrange(4 << 20, 1));
  ASSERT_TRUE(buf.subrange(4 << 20, 0));
  ASSERT_TRUE(buf.first(buf.size()));
  ASSERT_TRUE(buf.last(buf.size()));
  ASSERT_FALSE(buf.first(buf.size() + 1));
  ASSERT_FALSE(buf.last(buf.size() + 1));

  auto buf8 = buf;
  ASSERT_FALSE(buf8.advance(buf.size() + 1));
  ASSERT_FALSE(buf8.subtract(buf.size() + 1));
}

class TestRDMABufPool : public test::SetupIB {};

TEST_F(TestRDMABufPool, Basic) {
  constexpr size_t kBufSize = 4 << 10L;
  constexpr size_t kBufNum = 10;
  auto pool = RDMABufPool::create(kBufSize, kBufNum);

  folly::coro::blockingWait([&]() -> CoTask<void> {
    std::queue<RDMABuf> bufs;
    for (size_t i = 0; i < kBufNum; i++) {
      auto buf = co_await pool->allocate();
      CO_ASSERT_TRUE(buf);
      bufs.push(buf);
    }

    auto buf = co_await pool->allocate(std::chrono::milliseconds(10));
    CO_ASSERT_FALSE(buf);

    auto firstPtr = bufs.front().ptr();
    std::atomic_bool allocated(false);
    auto firstBuf = bufs.front();
    bufs.pop();
    std::jthread proc([&allocated, first = std::move(firstBuf)]() {
      std::this_thread::sleep_for(std::chrono::milliseconds(500));
      EXPECT_EQ(allocated.load(), false);
    });
    buf = co_await pool->allocate();
    CO_ASSERT_EQ(firstPtr, buf.ptr());
    bufs.push(buf);

    while (!bufs.empty()) {
      auto buf = bufs.front();
      bufs.pop();
      CO_ASSERT_EQ(buf.capacity(), kBufSize);
      CO_ASSERT_NE(buf.ptr(), nullptr);
      std::map<int, RDMABufMR> map;
      for (auto &dev : IBDevice::all()) {
        auto mr = buf.getMR(dev->id());
        map[dev->id()] = mr;
        CO_ASSERT_NE(mr, nullptr);
      }
      buf.toRemoteBuf();
      // CO_ASSERT_EQ(buf.reregMR(), 0);
      // for (auto &dev : IBDevice::all()) {
      //   auto mr = buf.getMR(dev->id());
      //   CO_ASSERT_NE(mr, nullptr);
      //   CO_ASSERT_NE(mr, map[dev->id()]);
      // }
    }
  }());
}

}  // namespace hf3fs::net
