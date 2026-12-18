#pragma once

#include "common/utils/Result.h"
#include "common/utils/UtcTime.h"
#include "fbs/core/user/User.h"

namespace hf3fs::core {
String encodeUserToken(uint32_t uid, uint64_t salt);
// encode with a salt drawn from a CSPRNG
String encodeUserToken(uint32_t uid);

struct DecodedUserToken {
  uint32_t uid;
  uint64_t salt;
  bool readonly;
};
Result<DecodedUserToken> decodeUserToken(std::string_view token);
Result<flat::Uid> decodeUidFromUserToken(std::string_view token);

// Derives a read-only token from a read-write token. The derived token embeds the first
// 8 bytes of sha256(rwToken), so it can be recomputed from the stored read-write tokens
// during validation and is never persisted; rotating or expiring the read-write token
// invalidates all tokens derived from it.
Result<String> deriveReadonlyToken(std::string_view rwToken);

// Validates a presented token (read-write or derived read-only) against the user's stored
// read-write tokens. Returns whether the matched token is a read-only token.
Result<bool> validateUserToken(const flat::UserAttr &attr, std::string_view token, UtcTime now);
}  // namespace hf3fs::core
