#include <folly/executors/CPUThreadPoolExecutor.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/Collect.h>
#include <memory>

#include "common/serde/Serde.h"
#include "common/utils/ZSTD.h"
#include "fbs/mgmtd/RoutingInfo.h"
#include "fbs/mgmtd/Rpc.h"
#include "mgmtd/service/RoutingInfoSerdeCache.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::mgmtd::testing {
namespace {

std::shared_ptr<flat::RoutingInfo> makeRoutingInfo(uint64_t version) {
  auto ri = std::make_shared<flat::RoutingInfo>();
  ri->routingInfoVersion = flat::RoutingInfoVersion(version);
  return ri;
}

GetRoutingInfoRsp makeRsp(std::shared_ptr<flat::RoutingInfo> ri) {
  GetRoutingInfoRsp rsp;
  rsp.info = std::move(ri);
  return rsp;
}

// The cached bytes must be exactly the binary serialization of Result<GetRoutingInfoRsp> with the
// value set, i.e. what the normal makeResponse path would put in the payload table content.
TEST(TestRoutingInfoSerdeCache, SerializedBytesMatchExpected) {
  folly::CPUThreadPoolExecutor exec(2);
  RoutingInfoSerdeCache cache;

  auto ri = makeRoutingInfo(42);
  auto rsp = makeRsp(ri);

  auto bytes = folly::coro::blockingWait(cache.getSerialized(rsp).scheduleOn(&exec));
  Result<GetRoutingInfoRsp> expected = rsp;
  ASSERT_EQ(*bytes, serde::serialize(expected));

  // Round-trips back to the same routing info version.
  Result<GetRoutingInfoRsp> recovered = makeError(StatusCode::kUnknown);
  ASSERT_OK(serde::deserialize(recovered, *bytes));
  ASSERT_TRUE(recovered.hasValue());
  ASSERT_TRUE(bool(recovered.value().info));
  ASSERT_EQ(recovered.value().info->routingInfoVersion, flat::RoutingInfoVersion(42));
}

// Same shared_ptr identity returns the cached bytes object (no re-serialization).
TEST(TestRoutingInfoSerdeCache, SameSharedPtrReusesCachedBytes) {
  folly::CPUThreadPoolExecutor exec(2);
  RoutingInfoSerdeCache cache;

  auto ri = makeRoutingInfo(7);
  auto rspA = makeRsp(ri);
  auto first = folly::coro::blockingWait(cache.getSerialized(rspA).scheduleOn(&exec));
  auto rspB = makeRsp(ri);
  auto second = folly::coro::blockingWait(cache.getSerialized(rspB).scheduleOn(&exec));
  // Identical shared_ptr to the cached bytes => single-flight cache hit.
  ASSERT_EQ(first.get(), second.get());

  // A different routing info object produces a different cached entry.
  auto other = makeRoutingInfo(8);
  auto rspOther = makeRsp(other);
  auto third = folly::coro::blockingWait(cache.getSerialized(rspOther).scheduleOn(&exec));
  ASSERT_NE(first.get(), third.get());
}

// Concurrent requests for the same shared_ptr share a single serialization (single-flight) and all
// observe the same bytes object.
TEST(TestRoutingInfoSerdeCache, ConcurrentSingleFlight) {
  folly::CPUThreadPoolExecutor exec(8);
  RoutingInfoSerdeCache cache;

  auto ri = makeRoutingInfo(123);

  // Keep each rsp alive for the duration of the awaited tasks (getSerialized takes it by const ref).
  std::vector<GetRoutingInfoRsp> rsps;
  rsps.reserve(16);
  for (int i = 0; i < 16; ++i) {
    rsps.push_back(makeRsp(ri));
  }

  std::vector<folly::coro::TaskWithExecutor<RoutingInfoSerdeCache::Bytes>> tasks;
  for (int i = 0; i < 16; ++i) {
    tasks.push_back(cache.getSerialized(rsps[i]).scheduleOn(&exec));
  }
  auto results = folly::coro::blockingWait(folly::coro::collectAllRange(std::move(tasks)));

  ASSERT_FALSE(results.empty());
  for (const auto &r : results) {
    ASSERT_TRUE(bool(r));
    ASSERT_EQ(r.get(), results.front().get());
  }
}

// The LRU keeps only the most recent kCapacity entries.
TEST(TestRoutingInfoSerdeCache, LruEviction) {
  folly::CPUThreadPoolExecutor exec(2);
  RoutingInfoSerdeCache cache;

  constexpr size_t kCapacity = RoutingInfoSerdeCache::kCapacity;

  // Keep the routing info objects (and their rsps) alive so addresses are not reused.
  std::vector<std::shared_ptr<flat::RoutingInfo>> ris;
  std::vector<GetRoutingInfoRsp> rsps;
  std::vector<RoutingInfoSerdeCache::Bytes> firstBytes;
  for (size_t i = 0; i < kCapacity + 2; ++i) {
    ris.push_back(makeRoutingInfo(1000 + i));
    rsps.push_back(makeRsp(ris.back()));
    firstBytes.push_back(folly::coro::blockingWait(cache.getSerialized(rsps.back()).scheduleOn(&exec)));
  }

  // The oldest entry should have been evicted: requesting it again re-serializes into a new object.
  auto rspFront = makeRsp(ris.front());
  auto reBytes = folly::coro::blockingWait(cache.getSerialized(rspFront).scheduleOn(&exec));
  ASSERT_NE(reBytes.get(), firstBytes.front().get());

  // The most recent entry should still be cached: requesting it again returns the same object.
  auto rspBack = makeRsp(ris.back());
  auto recentBytes = folly::coro::blockingWait(cache.getSerialized(rspBack).scheduleOn(&exec));
  ASSERT_EQ(recentBytes.get(), firstBytes.back().get());
}

// The compressed bytes must decompress back to exactly the serialized payload bytes.
TEST(TestRoutingInfoSerdeCache, CompressedBytesRoundTrip) {
  folly::CPUThreadPoolExecutor exec(2);
  RoutingInfoSerdeCache cache;

  auto ri = makeRoutingInfo(42);
  auto rsp = makeRsp(ri);

  auto serialized = folly::coro::blockingWait(cache.getSerialized(rsp).scheduleOn(&exec));
  auto compressed = folly::coro::blockingWait(cache.getCompressed(rsp, /*level=*/1, /*threshold=*/0).scheduleOn(&exec));
  ASSERT_TRUE(compressed != nullptr);
  ASSERT_NE(*compressed, *serialized);

  std::string decompressed;
  auto bound = ZSTD_decompressBound(compressed->data(), compressed->size());
  ASSERT_FALSE(ZSTD_isError(bound));
  decompressed.resize(bound);
  auto ret = ZSTD_decompress(decompressed.data(), bound, compressed->data(), compressed->size());
  ASSERT_FALSE(ZSTD_isError(ret));
  decompressed.resize(ret);
  ASSERT_EQ(decompressed, *serialized);

  // The decompressed bytes round-trip back to the same routing info version.
  Result<GetRoutingInfoRsp> recovered = makeError(StatusCode::kUnknown);
  ASSERT_OK(serde::deserialize(recovered, decompressed));
  ASSERT_TRUE(recovered.hasValue());
  ASSERT_TRUE(bool(recovered.value().info));
  ASSERT_EQ(recovered.value().info->routingInfoVersion, flat::RoutingInfoVersion(42));
}

// Same shared_ptr identity returns the cached compressed bytes object (no re-compression), and both
// caches (serialized + compressed) coexist for the same entry.
TEST(TestRoutingInfoSerdeCache, CompressedCacheReuse) {
  folly::CPUThreadPoolExecutor exec(2);
  RoutingInfoSerdeCache cache;

  auto ri = makeRoutingInfo(7);
  auto rspA = makeRsp(ri);
  // getCompressed populates the serialized cache as a side effect.
  auto first = folly::coro::blockingWait(cache.getCompressed(rspA, 1, 0).scheduleOn(&exec));
  ASSERT_TRUE(first != nullptr);

  auto rspB = makeRsp(ri);
  auto second = folly::coro::blockingWait(cache.getCompressed(rspB, 1, 0).scheduleOn(&exec));
  ASSERT_EQ(first.get(), second.get());

  // The serialized cache entry is shared with the compressed one (single entry per snapshot).
  auto serializedA = folly::coro::blockingWait(cache.getSerialized(rspA).scheduleOn(&exec));
  auto serializedB = folly::coro::blockingWait(cache.getSerialized(rspB).scheduleOn(&exec));
  ASSERT_EQ(serializedA.get(), serializedB.get());

  // A different routing info object produces a different cached entry.
  auto other = makeRoutingInfo(8);
  auto rspOther = makeRsp(other);
  auto third = folly::coro::blockingWait(cache.getCompressed(rspOther, 1, 0).scheduleOn(&exec));
  ASSERT_TRUE(third != nullptr);
  ASSERT_NE(first.get(), third.get());
}

// getCompressed returns nullptr when compression does not apply; the caller falls back to the
// uncompressed serialized bytes.
TEST(TestRoutingInfoSerdeCache, CompressedNotWorthwhile) {
  folly::CPUThreadPoolExecutor exec(2);
  RoutingInfoSerdeCache cache;

  auto ri = makeRoutingInfo(9);
  auto rsp = makeRsp(ri);

  // Below the threshold: not compressed (the decision is cached for this snapshot).
  auto compressed = folly::coro::blockingWait(cache.getCompressed(rsp, 1, 1 << 30).scheduleOn(&exec));
  ASSERT_TRUE(compressed == nullptr);
  compressed = folly::coro::blockingWait(cache.getCompressed(rsp, 1, 1 << 30).scheduleOn(&exec));
  ASSERT_TRUE(compressed == nullptr);

  // Level 0 disables compression.
  auto ri2 = makeRoutingInfo(10);
  auto rsp2 = makeRsp(ri2);
  ASSERT_TRUE(folly::coro::blockingWait(cache.getCompressed(rsp2, 0, 0).scheduleOn(&exec)) == nullptr);

  // A response without routing info is never compressed.
  GetRoutingInfoRsp emptyRsp;
  ASSERT_TRUE(folly::coro::blockingWait(cache.getCompressed(emptyRsp, 1, 0).scheduleOn(&exec)) == nullptr);

  // The uncompressed serialized bytes are still served.
  auto serialized = folly::coro::blockingWait(cache.getSerialized(rsp).scheduleOn(&exec));
  ASSERT_TRUE(serialized != nullptr);
}

// Concurrent getCompressed requests for the same shared_ptr share a single compression
// (single-flight) and all observe the same bytes object.
TEST(TestRoutingInfoSerdeCache, CompressedConcurrentSingleFlight) {
  folly::CPUThreadPoolExecutor exec(8);
  RoutingInfoSerdeCache cache;

  auto ri = makeRoutingInfo(123);

  // Keep each rsp alive for the duration of the awaited tasks (getCompressed takes it by const ref).
  std::vector<GetRoutingInfoRsp> rsps;
  rsps.reserve(16);
  for (int i = 0; i < 16; ++i) {
    rsps.push_back(makeRsp(ri));
  }

  std::vector<folly::coro::TaskWithExecutor<RoutingInfoSerdeCache::Bytes>> tasks;
  for (int i = 0; i < 16; ++i) {
    tasks.push_back(cache.getCompressed(rsps[i], 1, 0).scheduleOn(&exec));
  }
  auto results = folly::coro::blockingWait(folly::coro::collectAllRange(std::move(tasks)));

  ASSERT_FALSE(results.empty());
  for (const auto &r : results) {
    ASSERT_TRUE(bool(r));
    ASSERT_EQ(r.get(), results.front().get());
  }
}

}  // namespace
}  // namespace hf3fs::mgmtd::testing
