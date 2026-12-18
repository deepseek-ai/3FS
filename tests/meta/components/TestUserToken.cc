#include <folly/Random.h>

#include "core/user_token/UserToken.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::meta::server::test {
namespace {
class UserTokenTest : public ::testing::Test {
 protected:
  void test(uint32_t uid, uint64_t salt) {
    auto token = core::encodeUserToken(uid, salt);
    XLOGF(DBG, "encode({}, {}) -> {}", uid, salt, token);

    auto decodeRes = core::decodeUserToken(token);
    ASSERT_OK(decodeRes);

    ASSERT_EQ(uid, decodeRes->uid);
    ASSERT_EQ(salt, decodeRes->salt);
    ASSERT_FALSE(decodeRes->readonly);

    auto decodeRes2 = core::decodeUidFromUserToken(token);
    ASSERT_OK(decodeRes2);
    ASSERT_EQ(uid, *decodeRes2);
  }
};

TEST_F(UserTokenTest, test) {
  for (uint32_t i = 0; i < 100; ++i) {
    for (uint64_t j = 0; j < 100; ++j) {
      test(i, j);
    }
  }
  for (size_t i = 0; i < 10000; ++i) {
    auto uid = folly::Random::rand32();
    auto ts = folly::Random::rand64();
    test(uid, ts);
  }
}

TEST_F(UserTokenTest, randomSalt) {
  // tokens issued for the same uid should never repeat
  auto t1 = core::encodeUserToken(42);
  auto t2 = core::encodeUserToken(42);
  ASSERT_NE(t1, t2);
  auto d1 = core::decodeUserToken(t1);
  auto d2 = core::decodeUserToken(t2);
  ASSERT_OK(d1);
  ASSERT_OK(d2);
  ASSERT_EQ(d1->uid, 42u);
  ASSERT_EQ(d2->uid, 42u);
  ASSERT_NE(d1->salt, d2->salt);
}

TEST_F(UserTokenTest, deriveReadonly) {
  auto rw = core::encodeUserToken(42, folly::Random::rand64());

  auto ro = core::deriveReadonlyToken(rw);
  ASSERT_OK(ro);
  ASSERT_NE(*ro, rw);

  // derivation is deterministic
  auto ro2 = core::deriveReadonlyToken(rw);
  ASSERT_OK(ro2);
  ASSERT_EQ(*ro, *ro2);

  // different rw tokens derive different ro tokens
  auto otherRo = core::deriveReadonlyToken(core::encodeUserToken(42, folly::Random::rand64()));
  ASSERT_OK(otherRo);
  ASSERT_NE(*ro, *otherRo);

  // ro token decodes to the same uid and is marked readonly
  auto decoded = core::decodeUserToken(*ro);
  ASSERT_OK(decoded);
  ASSERT_EQ(decoded->uid, 42u);
  ASSERT_TRUE(decoded->readonly);
  auto uid = core::decodeUidFromUserToken(*ro);
  ASSERT_OK(uid);
  ASSERT_EQ(*uid, flat::Uid(42));

  // cannot derive from a ro token or from garbage
  ASSERT_ERROR(core::deriveReadonlyToken(*ro), StatusCode::kInvalidFormat);
  ASSERT_ERROR(core::deriveReadonlyToken("not-a-token"), StatusCode::kInvalidFormat);
}

TEST_F(UserTokenTest, validateUserToken) {
  auto now = UtcClock::now();
  auto activeRw = core::encodeUserToken(7);
  auto staleRw = core::encodeUserToken(7);
  flat::UserAttr attr;
  attr.token = flat::Token{core::encodeUserToken(7)};
  attr.tokens.push_back(flat::TokenAttr{flat::Token{staleRw}, UtcTime::fromMicroseconds(1)});  // expired
  attr.tokens.push_back(flat::TokenAttr{flat::Token{activeRw}, now + Duration(std::chrono::days(7))});

  // rw tokens validate as before, readonly = false
  {
    auto res = core::validateUserToken(attr, attr.token, now);
    ASSERT_OK(res);
    ASSERT_FALSE(*res);
    auto res2 = core::validateUserToken(attr, activeRw, now);
    ASSERT_OK(res2);
    ASSERT_FALSE(*res2);
    ASSERT_ERROR(core::validateUserToken(attr, staleRw, now), StatusCode::kTokenStale);
    ASSERT_ERROR(core::validateUserToken(attr, core::encodeUserToken(7), now), StatusCode::kTokenMismatch);
  }

  // ro tokens derived from stored rw tokens validate, readonly = true
  {
    auto res = core::validateUserToken(attr, *core::deriveReadonlyToken(attr.token), now);
    ASSERT_OK(res);
    ASSERT_TRUE(*res);
    auto res2 = core::validateUserToken(attr, *core::deriveReadonlyToken(activeRw), now);
    ASSERT_OK(res2);
    ASSERT_TRUE(*res2);
  }

  // ro derived from an expired rw token is stale; from an unknown rw token mismatches
  ASSERT_ERROR(core::validateUserToken(attr, *core::deriveReadonlyToken(staleRw), now), StatusCode::kTokenStale);
  ASSERT_ERROR(core::validateUserToken(attr, *core::deriveReadonlyToken(core::encodeUserToken(7)), now),
               StatusCode::kTokenMismatch);

  // rotating the primary rw token invalidates the old derived ro token
  {
    auto oldRo = *core::deriveReadonlyToken(attr.token);
    flat::UserAttr rotated = attr;
    rotated.token = flat::Token{core::encodeUserToken(7)};
    rotated.tokens.clear();
    ASSERT_ERROR(core::validateUserToken(rotated, oldRo, now), StatusCode::kTokenMismatch);
  }

  // a tampered ro token fails validation
  {
    auto ro = *core::deriveReadonlyToken(attr.token);
    for (size_t i = 0; i < ro.size(); ++i) {
      auto tampered = ro;
      tampered[i] = tampered[i] == 'A' ? 'B' : 'A';
      if (tampered == ro) continue;
      auto res = core::validateUserToken(attr, tampered, now);
      ASSERT_TRUE(res.hasError()) << fmt::format("tampered pos {}: {}", i, tampered);
    }
  }
}
}  // namespace
}  // namespace hf3fs::meta::server::test
