#include "UserToken.h"

#include <folly/Random.h>
#include <folly/base64.h>
#include <folly/hash/Checksum.h>
#include <folly/lang/Bits.h>
#include <folly/ssl/OpenSSLHash.h>

namespace hf3fs::core {
namespace {
const uint16_t magicNum = 0xF1DB;          // read-write token
const uint16_t readonlyMagicNum = 0xF1DC;  // read-only token derived from a read-write token
// clang-format off
constexpr std::array<uint8_t, 18> mapping = {
  12, 6, 0,
  13, 7, 1,
  14, 8, 2,
  15, 9, 3,
  16, 10, 4,
  17, 11, 5,
};
// clang-format on

String packToken(uint16_t magic, uint32_t uid, uint64_t salt) {
  static_assert(folly::Endian::order == folly::Endian::Order::LITTLE);

  std::array<uint8_t, 18> tmp;
  auto *p = tmp.data();

  static_assert(sizeof(magic) == 2);
  std::memcpy(p, &magic, sizeof(magic));
  p += sizeof(magic);

  static_assert(sizeof(uid) == 4);
  std::memcpy(p, &uid, sizeof(uid));
  p += sizeof(uid);

  static_assert(sizeof(salt) == 8);
  std::memcpy(p, &salt, sizeof(salt));
  p += sizeof(salt);

  auto crc = folly::crc32(tmp.data(), 14, 0);
  static_assert(sizeof(crc) == 4);
  std::memcpy(p, &crc, sizeof(crc));

  std::array<char, 18> buffer;
  for (size_t i = 0; i < 18; ++i) {
    buffer[mapping[i]] = tmp[i];
  }
  return folly::base64Encode(std::string_view(buffer.data(), buffer.size()));
}
}  // namespace

String encodeUserToken(uint32_t uid, uint64_t salt) { return packToken(magicNum, uid, salt); }

Result<DecodedUserToken> decodeUserToken(std::string_view token) {
  try {
    auto decoded = folly::base64Decode(token);
    if (decoded.size() != 18) return makeError(StatusCode::kInvalidFormat, "Decode token fail: invalid format");

    std::array<uint8_t, 18> tmp;
    for (size_t i = 0; i < 18; ++i) {
      tmp[i] = decoded[mapping[i]];
    }

    uint16_t mn = 0;
    uint32_t uid = 0, crc = 0;
    uint64_t salt = 0;
    auto *p = tmp.data();
    std::memcpy(&mn, p, sizeof(mn));
    p += sizeof(mn);
    std::memcpy(&uid, p, sizeof(uid));
    p += sizeof(uid);
    std::memcpy(&salt, p, sizeof(salt));
    p += sizeof(salt);
    std::memcpy(&crc, p, sizeof(crc));

    if (mn != magicNum && mn != readonlyMagicNum) {
      return makeError(StatusCode::kInvalidFormat, "Decode token fail: invalid format");
    }

    auto expectedCrc = folly::crc32(tmp.data(), 14, 0);
    if (crc != expectedCrc) {
      return makeError(StatusCode::kInvalidFormat, "Decode token fail: invalid crc");
    }
    return DecodedUserToken{uid, salt, mn == readonlyMagicNum};
  } catch (const folly::base64_decode_error &e) {
    return makeError(StatusCode::kInvalidFormat, "Decode token fail: {}", e.what());
  }
}

Result<flat::Uid> decodeUidFromUserToken(std::string_view token) {
  auto r = decodeUserToken(token);
  RETURN_ON_ERROR(r);
  return flat::Uid{r->uid};
}

Result<String> deriveReadonlyToken(std::string_view rwToken) {
  auto decoded = decodeUserToken(rwToken);
  RETURN_ON_ERROR(decoded);
  if (decoded->readonly) {
    return makeError(StatusCode::kInvalidFormat, "Cannot derive from a read-only token");
  }

  std::array<uint8_t, 32> digest;
  folly::ssl::OpenSSLHash::sha256(folly::MutableByteRange(digest.data(), digest.size()),
                                  folly::ByteRange(reinterpret_cast<const uint8_t *>(rwToken.data()), rwToken.size()));

  uint64_t salt = 0;
  static_assert(sizeof(salt) <= digest.size());
  std::memcpy(&salt, digest.data(), sizeof(salt));
  return packToken(readonlyMagicNum, decoded->uid, salt);
}

Result<bool> validateUserToken(const flat::UserAttr &attr, std::string_view token, UtcTime now) {
  auto decoded = decodeUserToken(token);
  RETURN_ON_ERROR(decoded);
  if (!decoded->readonly) {
    RETURN_ON_ERROR(attr.validateToken(token, now));
    return false;
  }

  // read-only tokens are not stored: recompute the derivation from each stored read-write token.
  auto matches = [&](const flat::Token &rwToken) {
    auto derived = deriveReadonlyToken(rwToken);
    return derived.hasValue() && *derived == token;
  };
  if (matches(attr.token)) {
    return true;
  }
  for (auto it = attr.tokens.rbegin(); it != attr.tokens.rend(); ++it) {
    if (matches(it->token)) {
      if (it->active(now)) {
        return true;
      }
      return makeError(StatusCode::kTokenStale);
    }
  }
  return makeError(StatusCode::kTokenMismatch);
}

// The salt only needs to make tokens issued for the same uid distinct, but it is also the
// only secret part of the token, so draw it from a CSPRNG for full 64-bit entropy instead
// of the (predictable, wall-clock correlated) FDB read version used before.
String encodeUserToken(uint32_t uid) { return encodeUserToken(uid, folly::Random::secureRandom<uint64_t>()); }
}  // namespace hf3fs::core
