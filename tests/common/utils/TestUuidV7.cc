#include <folly/container/F14Set.h>
#include <gtest/gtest.h>
#include <limits>
#include <thread>
#include <vector>

#include "common/utils/SerDeser.h"
#include "common/utils/UuidV7.h"

namespace hf3fs::tests {
namespace {

TEST(UuidV7, RfcVectorAndValidation) {
  // RFC 9562 Appendix A.6 test vector: 2022-02-22T19:22:22.000Z (1645557742000 ms).
  auto rfc = Uuid::fromHexString("017F22E2-79B0-7CC3-98C4-DC0C0C07398F");
  ASSERT_TRUE(rfc);
  EXPECT_TRUE(UuidV7::isValid(*rfc));
  auto ms = UuidV7::unixMs(*rfc);
  ASSERT_TRUE(ms);
  EXPECT_EQ(*ms, 1645557742000ULL);
  auto ts = UuidV7::timestamp(*rfc);
  ASSERT_TRUE(ts);
  EXPECT_EQ(*ts, UtcTime::fromMicroseconds(1645557742000LL * 1000));

  // Non-v7 UUIDs fail with StatusCode::kInvalidArg.
  for (const Uuid &invalid : {Uuid::zero(), Uuid::max(), Uuid::random()}) {
    EXPECT_FALSE(UuidV7::isValid(invalid));
    auto badMs = UuidV7::unixMs(invalid);
    ASSERT_FALSE(badMs);
    EXPECT_EQ(badMs.error().code(), StatusCode::kInvalidArg);
    auto badTs = UuidV7::timestamp(invalid);
    ASSERT_FALSE(badTs);
    EXPECT_EQ(badTs.error().code(), StatusCode::kInvalidArg);
  }

  // Version 7 nibble with non-RFC variants (`0b0xxxxxxx`, `0b110xxxxx`, `0b111xxxxx`) must also be rejected.
  for (uint8_t variantByte : {uint8_t{0x00}, uint8_t{0x7F}, uint8_t{0xC0}, uint8_t{0xE0}, uint8_t{0xFF}}) {
    Uuid badVariant = *rfc;
    badVariant.data[8] = variantByte;
    EXPECT_FALSE(UuidV7::isValid(badVariant));
    auto badMs = UuidV7::unixMs(badVariant);
    ASSERT_FALSE(badMs);
    EXPECT_EQ(badMs.error().code(), StatusCode::kInvalidArg);
  }
}

TEST(UuidV7, TimestampAndSubMillisecondOrdering) {
  constexpr int64_t kBaseMs = 1700000000123LL;
  const UtcTime expectedMs = UtcTime::fromMicroseconds(kBaseMs * 1000);
  Uuid prev = Uuid::zero();
  for (int64_t subUs = 0; subUs < 1000; ++subUs) {
    const UtcTime t = UtcTime::fromMicroseconds(kBaseMs * 1000 + subUs);
    const Uuid id = UuidV7::generate(t);
    ASSERT_TRUE(UuidV7::isValid(id));
    EXPECT_FALSE(id.is_nil());

    const auto hex = id.toHexString();
    EXPECT_EQ(hex[14], '7');
    EXPECT_TRUE(hex[19] == '8' || hex[19] == '9' || hex[19] == 'a' || hex[19] == 'b') << hex;

    auto ms = UuidV7::unixMs(id);
    ASSERT_TRUE(ms);
    EXPECT_EQ(*ms, static_cast<uint64_t>(kBaseMs));
    auto decoded = UuidV7::timestamp(id);
    ASSERT_TRUE(decoded);
    EXPECT_EQ(*decoded, expectedMs);

    EXPECT_LT(prev, id);
    EXPECT_LT(prev.asStringView(), id.asStringView());
    EXPECT_LT(prev.toHexString(), hex);
    EXPECT_LT(Serializer::serRawArgs(prev), Serializer::serRawArgs(id));
    prev = id;
  }

  // Default `generate()` uses current wall clock.
  const int64_t beforeMs = UtcTime::now().toMicroseconds() / 1000;
  const Uuid nowId = UuidV7::generate();
  const int64_t afterMs = UtcTime::now().toMicroseconds() / 1000;
  ASSERT_TRUE(UuidV7::isValid(nowId));
  EXPECT_GE(*UuidV7::unixMs(nowId), static_cast<uint64_t>(beforeMs));
  EXPECT_LE(*UuidV7::unixMs(nowId), static_cast<uint64_t>(afterMs));

  // Clamping at negative and >48-bit boundaries.
  const Uuid neg = UuidV7::generate(UtcTime::fromMicroseconds(-5000));
  ASSERT_TRUE(UuidV7::isValid(neg));
  EXPECT_FALSE(neg.is_nil());
  EXPECT_EQ(*UuidV7::unixMs(neg), 0u);
  EXPECT_EQ(*UuidV7::timestamp(neg), UtcTime::fromMicroseconds(0));

  const UtcTime expectedMaxMs = UtcTime::fromMicroseconds(static_cast<int64_t>(UuidV7::kMaxUnixMs * 1000));
  const Uuid atMax = UuidV7::generate(UuidV7::kMaxTimestamp);
  ASSERT_TRUE(UuidV7::isValid(atMax));
  EXPECT_EQ(*UuidV7::unixMs(atMax), UuidV7::kMaxUnixMs);
  EXPECT_EQ(*UuidV7::timestamp(atMax), expectedMaxMs);

  const Uuid aboveMax = UuidV7::generate(UtcTime::fromMicroseconds(std::numeric_limits<int64_t>::max()));
  ASSERT_TRUE(UuidV7::isValid(aboveMax));
  EXPECT_EQ(*UuidV7::unixMs(aboveMax), UuidV7::kMaxUnixMs);
  EXPECT_EQ(*UuidV7::timestamp(aboveMax), expectedMaxMs);
}

TEST(UuidV7, GeneratorMonotonicityAndConcurrency) {
  UuidV7Generator gen;
  // First call at epoch 0 preserves tick 0 rather than bumping to 1.
  const Uuid atZero = gen.next(UtcTime::fromMicroseconds(0));
  EXPECT_EQ(*UuidV7::unixMs(atZero), 0u);
  EXPECT_EQ(atZero.data[6], 0x70);
  EXPECT_EQ(atZero.data[7], 0x00);
  const Uuid secondAtZero = gen.next(UtcTime::fromMicroseconds(0));
  EXPECT_LT(atZero, secondAtZero);

  // Burst of 10,000 IDs at a frozen timestamp crosses sub-ms `0xFFF` into subsequent milliseconds monotonically,
  // and remains monotonic across a simulated backward clock jump.
  const UtcTime frozen = UtcTime::fromMicroseconds(1700000000000123LL);
  Uuid prev = secondAtZero;
  for (int i = 0; i < 10000; ++i) {
    const Uuid cur = gen.next(frozen);
    ASSERT_LT(prev, cur);
    prev = cur;
  }
  EXPECT_GT(*UuidV7::unixMs(prev), 1700000000000ULL);
  const Uuid afterRollback = gen.next(frozen - 10_s);
  EXPECT_LT(prev, afterRollback);

  // Saturation at the 48-bit ceiling steps through the remaining sub-us ticks (`0xFFB..0xFFF`) and then saturates at
  // `0x7FFF` without wrapping around to 0.
  UuidV7Generator maxGen;
  Uuid maxPrev = maxGen.next(UuidV7::kMaxTimestamp);
  for (int i = 0; i < 4; ++i) {
    const Uuid cur = maxGen.next(UtcTime::fromMicroseconds(std::numeric_limits<int64_t>::max()));
    EXPECT_LT(maxPrev, cur);
    maxPrev = cur;
  }
  const Uuid saturated = maxGen.next(UtcTime::fromMicroseconds(std::numeric_limits<int64_t>::max()));
  EXPECT_TRUE(UuidV7::isValid(saturated));
  EXPECT_EQ(*UuidV7::unixMs(saturated), UuidV7::kMaxUnixMs);
  EXPECT_EQ(saturated.data[6], 0x7F);
  EXPECT_EQ(saturated.data[7], 0xFF);

  // Multi-threaded uniqueness and per-thread monotonicity on a shared generator.
  UuidV7Generator sharedGen;
  constexpr size_t kThreads = 8;
  constexpr size_t kPerThread = 2000;
  std::vector<std::vector<Uuid>> perThread(kThreads);
  std::vector<std::thread> threads;
  for (size_t t = 0; t < kThreads; ++t) {
    threads.emplace_back([&, t] {
      auto &out = perThread[t];
      out.reserve(kPerThread);
      for (size_t i = 0; i < kPerThread; ++i) {
        Uuid id = sharedGen();
        if (!out.empty()) {
          EXPECT_LT(out.back(), id);
        }
        out.push_back(id);
      }
    });
  }
  for (auto &th : threads) {
    th.join();
  }
  folly::F14FastSet<Uuid> all;
  all.reserve(kThreads * kPerThread);
  for (const auto &vec : perThread) {
    for (const Uuid &id : vec) {
      EXPECT_TRUE(UuidV7::isValid(id));
      EXPECT_TRUE(all.insert(id).second);
    }
  }
}

}  // namespace
}  // namespace hf3fs::tests
