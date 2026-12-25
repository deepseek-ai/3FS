#include <atomic>
#include <chrono>
#include <folly/Random.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/GtestHelpers.h>
#include <gtest/gtest.h>
#include <map>
#include <thread>
#include <vector>

#include "SetupIB.h"
#include "common/net/ib/LocalShm.h"
#include "common/net/ib/IBDevice.h"
#include "common/net/ib/RDMABuf.h"
#include "common/utils/Coroutine.h"
#include "common/utils/UtcTime.h"
#include "gtest/gtest.h"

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

TEST_F(TestRDMARemoteBuf, LocalShmRange) {
  auto buf = RDMABuf::allocate(4 << 20);
  ASSERT_TRUE(buf);
  auto remote = buf.toRemoteBuf();
  for (int dev = 0; dev < static_cast<int>(IBDevice::kMaxDeviceCnt); ++dev) {
    auto key = remote.getRkey(dev);
    if (!key) continue;
    localshm::Header h{localshm::signature, remote.addr(), remote.size(), *key, dev};
    auto tail = remote.subrange(remote.size() - 8, 8);
    EXPECT_TRUE(localshm::matches(h, remote.size(), tail, 8));
    EXPECT_FALSE(localshm::matches(h, remote.size(), tail, 9));
    EXPECT_FALSE(localshm::matches(h, remote.size(), tail, 0));
    EXPECT_FALSE(localshm::matches(h, remote.size() - 1, tail, 8));
    --h.base;
    EXPECT_FALSE(localshm::matches(h, remote.size(), tail, 8));
    ++h.base;
    h.key ^= 1;
    EXPECT_FALSE(localshm::matches(h, remote.size(), tail, 8));
    return;
  }
  FAIL() << "No registered device";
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

TEST_F(TestRDMABuf, TryExtend) {
  const auto buf = RDMABuf::allocate(4 << 20);
  const auto other = RDMABuf::allocate(1 << 20);

  auto merged = buf.subrange(0, 1 << 20);
  ASSERT_TRUE(merged.tryExtend(buf.subrange(1 << 20, 2 << 20)));
  ASSERT_EQ(merged, buf.subrange(0, 3 << 20));

  ASSERT_FALSE(merged.tryExtend(buf.subrange((3 << 20) + (1 << 19), 1 << 19)));
  ASSERT_FALSE(merged.tryExtend(buf.subrange(2 << 20, 1 << 20)));
  ASSERT_FALSE(merged.tryExtend(other));
  ASSERT_EQ(merged, buf.subrange(0, 3 << 20));

  ASSERT_TRUE(merged.tryExtend(buf.subrange(3 << 20, 1 << 20)));
  ASSERT_EQ(merged, buf);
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

TEST_F(TestRDMABufPool, CleanUp) {
  constexpr size_t kBufSize = 4 << 10L;
  constexpr size_t kBufNum = 10;
  auto pool = RDMABufPool::create(kBufSize, kBufNum);
  std::vector<net::RDMABuf> vec;
  for (size_t i = 0; i < kBufNum; i++) {
    vec.push_back(folly::coro::blockingWait(pool->allocate()));
  }
  vec.erase(vec.begin() + 1, vec.end());
  pool->releaseUnused(4);
  pool->releaseUnused(4);
  ASSERT_EQ(pool->createdCnt(), 5);
  pool->releaseUnused(6);
  ASSERT_EQ(pool->createdCnt(), 5);

  vec.clear();
  for (size_t i = 0; i < kBufNum; i++) {
    vec.push_back(folly::coro::blockingWait(pool->allocate()));
  }
  pool->releaseUnused(0);
  ASSERT_EQ(pool->createdCnt(), kBufNum);
  pool->releaseUnused(100);
  ASSERT_EQ(pool->createdCnt(), kBufNum);
}

TEST_F(TestRDMABufPool, SetCnt) {
  constexpr size_t kBufSize = 4 << 10L;
  constexpr size_t kBufNum = 10;
  auto pool = RDMABufPool::create(kBufSize, kBufNum);

  std::vector<net::RDMABuf> vec;
  for (size_t i = 0; i < kBufNum; i++) {
    vec.push_back(folly::coro::blockingWait(pool->allocate()));
  }
  pool->setBufCnt(kBufNum + 4);
  for (size_t i = 0; i < 4; i++) {
    vec.push_back(folly::coro::blockingWait(pool->allocate()));
  }
  pool->setBufCnt(4);
  vec.clear();
  ASSERT_EQ(pool->createdCnt(), 4);
  for (size_t i = 0; i < 4; i++) {
    vec.push_back(folly::coro::blockingWait(pool->allocate()));
  }
  auto buf = folly::coro::blockingWait(pool->allocate(0_ms));
  ASSERT_FALSE(buf);
}

TEST_F(TestRDMABufPool, failure) {
#ifdef NDEBUG
  GTEST_SKIP();
#else
  constexpr size_t kBufSize = 4 << 10L;
  constexpr size_t kBufNum = 1;
  auto pool = RDMABufPool::create(kBufSize, kBufNum);
  RDMABuf::injectFailure = true;
  auto buf = folly::coro::blockingWait(pool->allocate());
  ASSERT_FALSE(buf);
  ASSERT_EQ(pool->createdCnt(), 0);

  RDMABuf::injectFailure = false;
  auto buf2 = folly::coro::blockingWait(pool->allocate());
  ASSERT_TRUE(buf2);
  ASSERT_EQ(pool->createdCnt(), 1);

  auto buf3 = folly::coro::blockingWait(pool->allocate(0_ms));
  ASSERT_FALSE(buf3);
#endif
}

}  // namespace hf3fs::net
