#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <type_traits>

#include "common/serde/MessagePacket.h"
#include "common/serde/Serde.h"
#include "common/utils/Coroutine.h"
#include "common/utils/Reflection.h"

namespace hf3fs::net {
struct UserRequestOptions;
}

namespace hf3fs::serde {

// Method access attribute for the per-peer-IP whitelist access control: under the
// read-only whitelist, Read methods are allowed, Write methods are rejected, and
// Admin methods are only callable from the admin whitelist (servers + admin hosts),
// regardless of read/write level. Dynamic methods need the request content to
// decide: after deserialization the service's dynamicAccess checker returns the
// access level (Read / Write / Admin) this particular request requires (e.g. meta
// open is a read or a write depending on the open flags, and meta remove as root
// with recursive=true is admin-only by default).
enum class MethodAccess : uint8_t { Read, Write, Dynamic, Admin };

namespace detail {

template <class T, class = void>
struct ReadonlyMethodIds {
  static constexpr bool declared = false;
  static constexpr std::array<uint16_t, 0> value{};
};
template <class T>
struct ReadonlyMethodIds<T, std::void_t<decltype(T::kReadonlyMethodIds)>> {
  static constexpr bool declared = true;
  static constexpr auto value = T::kReadonlyMethodIds;
};

template <class T, class = void>
struct DynamicMethodIds {
  static constexpr bool declared = false;
  static constexpr std::array<uint16_t, 0> value{};
};
template <class T>
struct DynamicMethodIds<T, std::void_t<decltype(T::kDynamicMethodIds)>> {
  static constexpr bool declared = true;
  static constexpr auto value = T::kDynamicMethodIds;
};

template <class T, class = void>
struct AdminMethodIds {
  static constexpr bool declared = false;
  static constexpr std::array<uint16_t, 0> value{};
};
template <class T>
struct AdminMethodIds<T, std::void_t<decltype(T::kAdminMethodIds)>> {
  static constexpr bool declared = true;
  static constexpr auto value = T::kAdminMethodIds;
};

// Explicit opt-out from the peer-IP whitelist: a service declares
// `static constexpr bool kAccessControl = false` to bypass access control entirely —
// its methods are callable even by non-whitelisted (kDenied) peers. Meant for
// connection-plumbing services that must always succeed (e.g. IBConnect: a GID-only
// whitelisted peer must be able to establish the RDMA connection, whose data-plane
// RPCs are then checked against its GID IP) and for services served by processes out
// of the whitelist's scope. This must be a conscious, documented decision — a service
// that declares neither method tables nor this marker fails to compile (see
// ServiceWrapper).
template <class T, class = void>
struct AccessControlDisabled {
  static constexpr bool value = false;  // not declared = not opted out
};
template <class T>
struct AccessControlDisabled<T, std::void_t<decltype(T::kAccessControl)>> {
  static constexpr bool value = !T::kAccessControl;
};

// Request-level checker for dynamic methods:
// MethodAccess dynamicAccess(uint16_t methodId, const void *req) — returns the
// access level (Read / Write / Admin) the deserialized request requires. Only
// present when the base service defines a `dynamicAccess` static function.
// Services::addService prefers an implementation-level checker when provided,
// allowing it to consult live configuration instead of this default.
template <class T, class = void>
struct DynamicChecker {
  static constexpr std::nullptr_t value = nullptr;
};
template <class T>
struct DynamicChecker<T, std::void_t<decltype(T::dynamicAccess)>> {
  static constexpr auto value = &T::dynamicAccess;
};

// True when no id appears in both lists. A readonly entry would shadow the dynamic
// request-level check (access() returns Read before Dynamic is ever considered).
template <class A, class B>
constexpr bool disjointMethodIds(const A &a, const B &b) {
  for (auto x : a) {
    for (auto y : b) {
      if (x == y) {
        return false;
      }
    }
  }
  return true;
}

}  // namespace detail

template <NameWrapper NAME, uint32_t ID>
struct ServiceBase {
  static constexpr auto kServiceNameWrapper = NAME;
  static constexpr std::string_view kServiceName = NAME;
  static constexpr uint16_t kServiceID = ID;
};

template <NameWrapper NAME, class T, class REQ, class RSP, uint16_t ID, auto METHOD>
struct MethodInfo {
  static constexpr auto nameWrapper = NAME;
  static constexpr std::string_view name = NAME;
  using Object = T;
  using ReqType = REQ;
  using RspType = RSP;
  static constexpr auto id = ID;
  static constexpr auto method = METHOD;
};

template <class T>
constexpr inline uint16_t MaxMethodId = 0;
template <class... T>
constexpr inline uint16_t MaxMethodId<std::tuple<T...>> = std::max({T::id...});

template <class T, template <class> class Service>
struct ServiceWrapper {
  static constexpr std::string_view kServiceName = Service<void>::kServiceName;
  static constexpr uint16_t kServiceID = Service<void>::kServiceID;

  // Readonly / dynamic / admin method id sets inherited from the base service
  // (compile-time). Methods in no set default to Write (rejected under the read-only
  // whitelist). Taken from Service<void> because Service<T> can't be instantiated
  // here: T (the CRTP-derived impl) is still incomplete.
  static constexpr auto kReadonlyMethodIds = detail::ReadonlyMethodIds<Service<void>>::value;
  static constexpr auto kDynamicMethodIds = detail::DynamicMethodIds<Service<void>>::value;
  static constexpr auto kAdminMethodIds = detail::AdminMethodIds<Service<void>>::value;
  // Every servable service must make an explicit access-control decision: either
  // declare at least one method id set above (participate; unlisted methods default to
  // Write), or declare `static constexpr bool kAccessControl = false` (bypass the
  // whitelist entirely, see detail::AccessControlDisabled). A silent default is a
  // footgun for a security feature, so neither declaring anything nor declaring both
  // is accepted.
  static constexpr bool kAccessTablesDeclared = detail::ReadonlyMethodIds<Service<void>>::declared ||
                                                detail::DynamicMethodIds<Service<void>>::declared ||
                                                detail::AdminMethodIds<Service<void>>::declared;
  static constexpr bool kAccessControlDisabled = detail::AccessControlDisabled<Service<void>>::value;
  static_assert(kAccessTablesDeclared || kAccessControlDisabled,
                "the service must either declare access-control method tables (kReadonlyMethodIds / "
                "kDynamicMethodIds / kAdminMethodIds) or explicitly opt out with "
                "`static constexpr bool kAccessControl = false`");
  static_assert(!(kAccessTablesDeclared && kAccessControlDisabled),
                "`kAccessControl = false` contradicts the declared access-control method tables");
  static_assert(detail::disjointMethodIds(kReadonlyMethodIds, kDynamicMethodIds),
                "a method id must not appear in both the readonly and the dynamic list");
  // An admin entry shadowed by a readonly / dynamic one would let non-admin peers call
  // it (access() would return Read / Dynamic before Admin is ever considered).
  static_assert(detail::disjointMethodIds(kAdminMethodIds, kReadonlyMethodIds),
                "a method id must not appear in both the admin and the readonly list");
  static_assert(detail::disjointMethodIds(kAdminMethodIds, kDynamicMethodIds),
                "a method id must not appear in both the admin and the dynamic list");
  // Request-level checker for dynamic methods; nullptr when the base service does
  // not define dynamicAccess.
  static constexpr auto kDynamicAccess = detail::DynamicChecker<Service<void>>::value;
  // A dynamic method without a request-level checker would silently pass the entry
  // check and skip the request-level one — fully allowed for read-only peers.
  static_assert(kDynamicMethodIds.empty() || !std::is_null_pointer_v<decltype(kDynamicAccess)>,
                "kDynamicMethodIds declared but dynamicAccess is not defined (would fail open)");

 protected:
  friend struct ::hf3fs::refl::Helper;
  template <class U = T>
  static auto CollectField(::hf3fs::refl::Rank<> rank) -> refl::Helper::FieldInfoList<Service<U>>;
};

template <class T, class C, auto DEFAULT = nullptr>
class MethodExtractor {
 public:
  static const auto &get(uint16_t id) {
    static constexpr MethodExtractor ins;
    static constexpr Method invalid{DEFAULT};
    return id <= ins.kMaxThreadId ? ins.table[id] : invalid;
  }

 protected:
  consteval MethodExtractor() {
    for (uint16_t i = 0; i <= kMaxThreadId; ++i) {
      table[i] = calc(i);
    }
  }

  template <size_t I = 0>
  consteval auto calc(uint16_t id) {
    if constexpr (I == std::tuple_size_v<FieldInfoList>) {
      return Method{DEFAULT};
    } else {
      using FieldInfo = std::tuple_element_t<I, FieldInfoList>;
      return FieldInfo::id == id ? bind<FieldInfo>() : calc<I + 1>(id);
    }
  }

 private:
  template <class F>
  static constexpr auto bind() {
    if constexpr (requires { C::template bindMethod<F>(); }) {
      return C::template bindMethod<F>();
    } else {
      return &C::template call<F>;
    }
  }

  using FieldInfoList = refl::Helper::FieldInfoList<T>;
  using Method = decltype(bind<std::tuple_element_t<0, FieldInfoList>>());
  static constexpr auto kMaxThreadId = MaxMethodId<FieldInfoList>;
  std::array<Method, kMaxThreadId + 1> table;
};

#define SERDE_SERVICE(NAME, ID) SERDE_SERVICE_2(NAME, NAME, ID)

#define SERDE_SERVICE_2(STRUCT_NAME, SERVICE_NAME, ID) \
  template <class T = void>                            \
  struct STRUCT_NAME : public ::hf3fs::serde::ServiceBase<#SERVICE_NAME, ID>

#define SERDE_SERVICE_METHOD(NAME, ID, REQ, RSP)  \
  SERDE_SERVICE_METHOD_SENDER(NAME, ID, REQ, RSP) \
  SERDE_SERVICE_METHOD_REFL(NAME, ID, REQ, RSP)

#define SERDE_SERVICE_METHOD_SENDER(NAME, ID, REQ, RSP)                                                    \
 public:                                                                                                   \
  static constexpr auto NAME##MethodId = ID;                                                               \
                                                                                                           \
  template <class Context>                                                                                 \
  static CoTryTask<RSP> NAME(Context &ctx,                                                                 \
                             const REQ &req,                                                               \
                             const ::hf3fs::net::UserRequestOptions *options = nullptr,                    \
                             ::hf3fs::serde::Timestamp *timestamp = nullptr) {                             \
    co_return co_await ctx.template call<kServiceNameWrapper, #NAME, REQ, RSP, kServiceID, ID>(req,        \
                                                                                               options,    \
                                                                                               timestamp); \
  }                                                                                                        \
                                                                                                           \
  template <class Context>                                                                                 \
  static Result<RSP> NAME##Sync(Context &ctx,                                                              \
                                const REQ &req,                                                            \
                                const ::hf3fs::net::UserRequestOptions *options = nullptr,                 \
                                ::hf3fs::serde::Timestamp *timestamp = nullptr) {                          \
    return ctx.template callSync<kServiceNameWrapper, #NAME "Sync", REQ, RSP, kServiceID, ID>(req,         \
                                                                                              options,     \
                                                                                              timestamp);  \
  }

#define SERDE_SERVICE_METHOD_REFL(NAME, ID, REQ, RSP)                                                 \
 private:                                                                                             \
  struct MethodId##ID : std::type_identity<REFL_NOW> {};                                              \
  static auto CollectField(::hf3fs::refl::Rank<std::tuple_size_v<typename MethodId##ID::type> + 1>) { \
    if constexpr (std::is_void_v<T>) {                                                                \
      return ::hf3fs::refl::Append_t<typename MethodId##ID::type,                                     \
                                     ::hf3fs::serde::MethodInfo<#NAME, T, REQ, RSP, ID, nullptr>>{};  \
    } else {                                                                                          \
      return ::hf3fs::refl::Append_t<typename MethodId##ID::type,                                     \
                                     ::hf3fs::serde::MethodInfo<#NAME, T, REQ, RSP, ID, &T::NAME>>{}; \
    }                                                                                                 \
  }                                                                                                   \
  friend struct ::hf3fs::refl::Helper

#define SERDE_SERVICE_CLIENT(CLIENT_NAME, BASE_NAME)                                                    \
  template <class T = void>                                                                             \
  struct CLIENT_NAME {                                                                                  \
    static constexpr auto kServiceName = BASE_NAME<T>::kServiceName;                                    \
    static constexpr auto kServiceID = BASE_NAME<T>::kServiceID;                                        \
                                                                                                        \
    template <NameWrapper name, typename Context, typename Req>                                         \
    static auto send(Context &ctx,                                                                      \
                     const Req &req,                                                                    \
                     const ::hf3fs::net::UserRequestOptions *options = nullptr,                         \
                     ::hf3fs::serde::Timestamp *timestamp = nullptr) {                                  \
      auto handler = [&](auto type)                                                                     \
        requires(decltype(type)::name == name && std::is_same_v<Req, typename decltype(type)::ReqType>) \
      {                                                                                                 \
        using M = std::decay_t<decltype(type)>;                                                         \
        return ctx.template call<BASE_NAME<T>::kServiceNameWrapper,                                     \
                                 name,                                                                  \
                                 typename M::ReqType,                                                   \
                                 typename M::RspType,                                                   \
                                 BASE_NAME<T>::kServiceID,                                              \
                                 M::id>(req, options, timestamp);                                       \
      };                                                                                                \
      return ::hf3fs::refl::Helper::visit<BASE_NAME<T>>(std::move(handler));                            \
    }                                                                                                   \
  }

}  // namespace hf3fs::serde
