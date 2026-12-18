#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <type_traits>
#include <utility>

#include "common/serde/Serde.h"

namespace hf3fs::flat {
struct UserInfo;
}

namespace hf3fs::serde {

// By default, use the reflected field named userInfo with type flat::UserInfo.
// A specialization can set kSupported to false or supply get() for another
// layout. Returning nullptr from get() uses unkeyed admission for that request.
// A specialization can override the scheduling UID with
// uint32_t getUid(const Request &, const flat::UserInfo &).
template <class Request>
struct RequestUserInfo {
 private:
  using Accessor = const flat::UserInfo *(*)(const Request &);

  static consteval Accessor findAccessor() {
    Accessor accessor = nullptr;
    if constexpr (SerdeType<Request>) {
      refl::Helper::iterate<Request>([&]<class Field>(Field) {
        if constexpr (Field::name == "userInfo" &&
                      std::is_same_v<std::remove_reference_t<decltype(std::declval<Request &>().*Field::getter)>,
                                     flat::UserInfo>) {
          accessor = [](const Request &req) { return std::addressof(req.*Field::getter); };
        }
      });
    }
    return accessor;
  }

  static constexpr Accessor accessor_ = findAccessor();

 public:
  static constexpr bool kSupported = accessor_ != nullptr;

  static const flat::UserInfo *get(const Request &req) {
    if constexpr (kSupported) {
      return accessor_(req);
    }
    return nullptr;
  }
};

template <class Request>
std::optional<uint32_t> requestUserUid(const Request &req) {
  using UserInfo = RequestUserInfo<Request>;
  if constexpr (UserInfo::kSupported) {
    if (const auto *user = UserInfo::get(req)) {
      if constexpr (requires { UserInfo::getUid(req, *user); }) {
        static_assert(std::is_same_v<decltype(UserInfo::getUid(req, *user)), uint32_t>);
        return UserInfo::getUid(req, *user);
      } else {
        return user->uid.toUnderType();
      }
    }
  }
  return std::nullopt;
}

}  // namespace hf3fs::serde
