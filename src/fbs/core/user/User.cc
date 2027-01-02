#include "User.h"

#include <algorithm>
#include <charconv>
#include <fmt/ranges.h>
#include <utility>
#include <vector>

#include "common/serde/SerdeComparisons.h"

namespace hf3fs::flat {
namespace {
constexpr std::pair<std::string_view, UserCapabilities::Capability> kCapabilityNames[] = {
    {"chown-transfer", UserCapabilities::kChownTransfer},
};

bool parseHex(std::string_view str, uint64_t &value) {
  auto [end, ec] = std::from_chars(str.data(), str.data() + str.size(), value, 16);
  return !str.empty() && ec == std::errc() && end == str.data() + str.size();
}
}  // namespace

Result<UserCapabilities> UserCapabilities::parse(std::string_view names) {
  uint64_t bits = 0;
  if (names.empty() || names == "none") return UserCapabilities(bits);
  while (true) {
    auto pos = names.find(',');
    auto name = names.substr(0, pos);
    auto it = std::find_if(std::begin(kCapabilityNames), std::end(kCapabilityNames), [&](const auto &entry) {
      return entry.first == name;
    });
    if (it != std::end(kCapabilityNames)) {
      bits |= it->second;
    } else if (uint64_t unknown = 0; name.starts_with("0x") && parseHex(name.substr(2), unknown)) {
      bits |= unknown;  // bits of newer versions, as written by toString()
    } else {
      return makeError(StatusCode::kInvalidArg, fmt::format("unknown user capability '{}'", name));
    }
    if (pos == std::string_view::npos) return UserCapabilities(bits);
    names.remove_prefix(pos + 1);
  }
}

std::string UserCapabilities::toString() const {
  std::vector<std::string> names;
  auto unknown = bits_;
  for (const auto &[name, capability] : kCapabilityNames) {
    if (has(capability)) names.emplace_back(name);
    unknown &= ~uint64_t(capability);
  }
  if (unknown) names.push_back(fmt::format("0x{:x}", unknown));
  return names.empty() ? "none" : fmt::format("{}", fmt::join(names, ","));
}

UserInfo::UserInfo(Uid uid, Gid gid, std::string token)
    : UserInfo(uid, gid, {}, std::move(token)) {}

UserInfo::UserInfo(Uid uid, Gid gid, std::vector<Gid> groups, std::string token)
    : uid(uid),
      gid(gid),
      groups(std::move(groups)),
      token(std::move(token)) {}

bool UserInfo::isRoot() const { return uid == 0; }

bool UserInfo::inGroup(Gid group) const {
  return gid == group || std::find(groups.begin(), groups.end(), group) != groups.end();
}

bool UserInfo::operator==(const UserInfo &o) const {
  return uid == o.uid && gid == o.gid && groups == o.groups && token == o.token;
}

bool UserInfo::compareUserAndToken(const UserInfo &a, const UserInfo &b) {
  return a.uid == b.uid && a.gid == b.gid && a.token == b.token;
}

bool TokenAttr::active(UtcTime now) const { return isEndless() || endTime > now; }
bool TokenAttr::isEndless() const { return endTime.isZero(); }
bool TokenAttr::operator==(const TokenAttr &other) const { return serde::equals(*this, other); }

Result<Void> UserAttr::validateToken(std::string_view token, UtcTime now) const {
  if (this->token == token) {
    return Void{};
  }
  for (auto it = tokens.rbegin(); it != tokens.rend(); ++it) {
    const auto &ta = *it;
    if (ta.token == token) {
      if (ta.active(now)) {
        return Void{};
      }
      return makeError(StatusCode::kTokenStale);
    }
  }
  return makeError(StatusCode::kTokenMismatch);
}

Result<Void> UserAttr::addNewToken(std::string_view token,
                                   UtcTime now,
                                   bool invalidateExisted,
                                   size_t maxTokens,
                                   Duration tokenLifetimeExtendLength) {
  if (invalidateExisted) {
    this->tokens.clear();
    this->token = token;
    return Void{};
  }

  if (this->token == token) {
    return Void{};
  }

  if (!invalidateExisted) {
    std::vector<TokenAttr> newTokens;
    for (auto &sa : tokens) {
      if (sa.active(now) && sa.token != token) {
        newTokens.push_back(std::move(sa));
      }
    }
    newTokens.push_back(TokenAttr{this->token, now + tokenLifetimeExtendLength.asUs()});

    if (newTokens.size() + 1 >= maxTokens) {
      return makeError(StatusCode::kTooManyTokens,
                       fmt::format("count of tokens by now: {}. max: {}", newTokens.size(), maxTokens));
    }
    this->tokens = std::move(newTokens);
  }

  this->token = token;
  return Void{};
}

bool UserAttr::operator==(const UserAttr &other) const { return serde::equals(*this, other); }

}  // namespace hf3fs::flat
