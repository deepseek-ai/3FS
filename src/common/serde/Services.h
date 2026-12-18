#pragma once

#include <algorithm>
#include <concepts>
#include <functional>
#include <string>
#include <unordered_map>

#include "common/serde/CallContext.h"
#include "common/serde/Echo.h"
#include "common/serde/Service.h"
#include "common/utils/ConstructLog.h"
#include "common/utils/Coroutine.h"
#include "common/utils/Result.h"

namespace hf3fs::serde {

class Services {
 public:
  // Result of a type-erased HTTP handler: the serialized Result<RspType> JSON, plus a
  // flag marking a dynamic-method access-control denial. The static Read/Write/Admin
  // denials are rejected with HTTP 403 in Processor::processHttpRequest before the
  // handler runs, but a Dynamic denial can only be decided inside the handler (it
  // needs the deserialized request) — the flag lets Processor send it as 403 too,
  // instead of a 200 that status-code-based automation would read as success.
  struct HttpResult {
    std::string body;
    bool accessDenied = false;
  };

  // Type-erased HTTP handler: (serviceObj, CallContext&, jsonBody) -> HttpResult.
  using HttpHandler = CoTryTask<HttpResult> (*)(void *obj, CallContext &ctx, std::string_view jsonBody);

  struct HttpRoute {
    HttpHandler handler = nullptr;
    void *serviceObj = nullptr;
    std::shared_ptr<void *> alive;
    uint16_t serviceId = 0;
    uint16_t methodId = 0;
  };

  Services() { addService(std::make_shared<echo::ServiceImpl>(), true); }

  template <class Service>
  Result<Void> addService(std::shared_ptr<Service> &&obj, bool isRDMA) {
    std::shared_ptr<Service> shared = std::move(obj);
    for (auto i = 0u; i <= uint32_t(isRDMA); ++i) {
      auto &service = services_[i][Service::kServiceID];
      if (UNLIKELY(service.object != nullptr)) {
        return makeError(StatusCode::kInvalidArg, fmt::format("redundant service id: {}", Service::kServiceID));
      }
      service.getter = &MethodExtractor<Service, CallContext, &CallContext::invalidId>::get;
      service.object = shared.get();
      service.alive = std::shared_ptr<void *>(shared, nullptr);
      if constexpr (requires { Service{}.onError(Status::OK); }) {
        service.onError = &CallContext::customOnError<Service, &Service::onError>;
      }
      // Services with `kAccessControl = false` bypass the peer-IP whitelist entirely
      // (see CallContext::ServiceWrapper::accessControl).
      service.accessControl = !Service::kAccessControlDisabled;
      // Mount the method access table (admin / readonly / dynamic method id sets). A
      // declared-but-empty table still mounts the checker, so every method of such a
      // service defaults to Write.
      if constexpr (Service::kAccessTablesDeclared) {
        service.access = [](uint16_t id) -> MethodAccess {
          if (std::find(Service::kAdminMethodIds.begin(), Service::kAdminMethodIds.end(), id) !=
              Service::kAdminMethodIds.end()) {
            return MethodAccess::Admin;
          }
          if (std::find(Service::kReadonlyMethodIds.begin(), Service::kReadonlyMethodIds.end(), id) !=
              Service::kReadonlyMethodIds.end()) {
            return MethodAccess::Read;
          }
          if (std::find(Service::kDynamicMethodIds.begin(), Service::kDynamicMethodIds.end(), id) !=
              Service::kDynamicMethodIds.end()) {
            return MethodAccess::Dynamic;
          }
          return MethodAccess::Write;  // default to write: rejected under read-only whitelist
        };
      }
      // Prefer the implementation checker so it can consult live service configuration.
      // Services without an override keep the protocol's static checker.
      if constexpr (requires(Service &impl, uint16_t id, const void *req) { impl.dynamicAccess(id, req); }) {
        static_assert(
            requires(Service &impl, uint16_t id, const void *req) {
              { impl.dynamicAccess(id, req) } -> std::same_as<MethodAccess>;
            },
            "dynamicAccess must return MethodAccess");
        service.dynamicAccess = [](void *obj, uint16_t id, const void *req) {
          return static_cast<Service *>(obj)->dynamicAccess(id, req);
        };
      } else if constexpr (Service::kDynamicAccess != nullptr) {
        service.dynamicAccess = [](void *, uint16_t id, const void *req) { return Service::kDynamicAccess(id, req); };
      }
    }

    // Register HTTP routes for this service.
    registerHttpRoutes<Service>(shared.get(), std::shared_ptr<void *>(shared, nullptr));

    return Void{};
  }

  CallContext::ServiceWrapper &getServiceById(uint16_t idx, bool isRDMA) { return services_[isRDMA].at(idx); }

  // Look up an HTTP route by path (e.g. "/Echo/echo").
  const HttpRoute *findHttpRoute(std::string_view path) const {
    auto it = httpRoutes_.find(std::string(path));
    return it != httpRoutes_.end() ? &it->second : nullptr;
  }

 private:
  // Instantiated per-method: type-erased HTTP handler that does JSON <-> struct conversion.
  // Returns the entire Result<RspType> serialized as JSON: {"value":{...}} or {"error":{...}}.
  template <class F>
  static CoTryTask<HttpResult> httpHandlerImpl(void *obj, CallContext &ctx, std::string_view jsonBody) {
    // 1. Deserialize JSON -> ReqType.
    typename F::ReqType req;
    auto r = serde::fromJsonString(req, jsonBody, JsonMode::Rpc);
    if (!r) {
      // Parser diagnostics can contain request data. Log the error type and size,
      // without the body or diagnostic message; rate limiting is per method.
      XLOGF_EVERY_MS(WARN,
                     1000,
                     "HTTP JSON deserialization failed: peer {}, path /{}/{}, body_size {}, error {}({})",
                     ctx.transport() ? ctx.transport()->describe() : ctx.peer(),
                     F::Object::kServiceName,
                     F::name,
                     jsonBody.size(),
                     StatusCode::toString(r.error().code()),
                     r.error().code());
      Result<typename F::RspType> errResult =
          makeError(StatusCode::kInvalidArg, fmt::format("JSON deserialization failed: {}", r.error().describe()));
      co_return HttpResult{serde::toJsonString(errResult, JsonMode::Rpc)};
    }

    // 2. Request-level access control: same as the serde path, for Dynamic methods
    // called by non-admin peers (the HTTP path bypasses CallContext::call). The
    // denial is flagged so Processor sends it as HTTP 403 like the static checks.
    if (auto res = ctx.checkDynamicRequest(F::id, &req); !res) {
      Result<typename F::RspType> errResult = makeError(std::move(res.error()));
      co_return HttpResult{serde::toJsonString(errResult, JsonMode::Rpc), /*accessDenied=*/true};
    }

    // 3. Call the service method.
    auto *svc = reinterpret_cast<typename F::Object *>(obj);
    Result<typename F::RspType> result = co_await (svc->*F::method)(ctx, req);

    // 4. Serialize the entire Result<RspType> -> JSON.
    co_return HttpResult{serde::toJsonString(result, JsonMode::Rpc)};
  }

  // Register HTTP routes for all methods of a Service via compile-time reflection.
  template <class Service, size_t I = 0>
  void registerHttpRoutes(void *obj, std::shared_ptr<void *> alive) {
    using FieldInfoList = refl::Helper::FieldInfoList<Service>;
    if constexpr (I < std::tuple_size_v<FieldInfoList>) {
      using F = std::tuple_element_t<I, FieldInfoList>;

      std::string path = fmt::format("/{}/{}", Service::kServiceName, F::name);

      HttpRoute route;
      route.handler = &httpHandlerImpl<F>;
      route.serviceObj = obj;
      route.alive = alive;
      route.serviceId = Service::kServiceID;
      route.methodId = F::id;

      httpRoutes_.emplace(std::move(path), std::move(route));

      registerHttpRoutes<Service, I + 1>(obj, alive);
    }
  }

  ConstructLog<"serde::Services"> constructLog_;
  std::vector<CallContext::ServiceWrapper> services_[2] = {
      std::vector<CallContext::ServiceWrapper>{65536},
      std::vector<CallContext::ServiceWrapper>{65536},
  };  // 0 for TCP, 1 for RDMA.

  // HTTP route table: "/ServiceName/MethodName" -> HttpRoute.
  std::unordered_map<std::string, HttpRoute> httpRoutes_;
};

}  // namespace hf3fs::serde
