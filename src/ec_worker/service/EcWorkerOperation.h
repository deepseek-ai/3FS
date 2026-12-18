#pragma once

#include "common/utils/Coroutine.h"
#include "core/utils/ServiceOperation.h"

namespace hf3fs::ec_worker::server {
struct EcWorkerOperatorImpl;
struct EcWorkerOperation : core::ServiceOperation {
  folly::Logger &getLogger() { return logger; }

 protected:
  EcWorkerOperation(EcWorkerOperatorImpl &i, folly::Logger &l)
      : impl(i),
        logger(l) {}

  EcWorkerOperatorImpl &impl;
  folly::Logger &logger;
};

template <NameWrapper OpName, bool IsUserRequest>
struct EcWorkerOperationTemplate : EcWorkerOperation {
  static constexpr std::string_view serviceName = "EcWorkerService";
  static constexpr std::string_view opName = OpName;
  static constexpr std::string_view metricNamePrefix = IsUserRequest ? "op" : "bg";

  static_assert(!serviceName.empty());
  static_assert(!opName.empty());
  static_assert(!metricNamePrefix.empty());

  explicit EcWorkerOperationTemplate(EcWorkerOperatorImpl &i)
      : EcWorkerOperation(i, getStaticLogger()) {}

  static const monitor::TagSet &getTagSet() {
    static auto tagSet = [] {
      monitor::TagSet ts;
      ts.addTag(monitor::TagKey::kInstance, String(opName));
      return ts;
    }();
    return tagSet;
  }

  static monitor::SimpleOperationRecorder::Guard startRecord() {
    static monitor::SimpleOperationRecorder recorder(fmt::format("{}.{}", serviceName, metricNamePrefix),
                                                     getTagSet(),
                                                     /*recordErrorCode=*/true);
    return recorder.record();
  }

  String serviceNameImpl() const final { return String(serviceName); }
  String toStringImpl() const final { return String(opName); }

 private:
  static folly::Logger &getStaticLogger() {
    static folly::Logger logger(fmt::format("ec_worker.{}.{}", IsUserRequest ? "op" : "bg", opName));
    return logger;
  }
};

template <NameWrapper OpName>
using EcWorkerOp = EcWorkerOperationTemplate<OpName, true>;

template <NameWrapper OpName>
using EcWorkerBg = EcWorkerOperationTemplate<OpName, false>;

inline auto runOpHandle(auto &&op, auto &&req) {
  return std::forward<decltype(op)>(op).handle(std::forward<decltype(req)>(req));
}

#define DEFINE_EC_WORKER_OP_CLASS(Method)                                 \
  using Method##OpBase = ::hf3fs::ec_worker::server::EcWorkerOp<#Method>; \
  struct Method##Op : public Method##OpBase

#define DEFINE_EC_WORKER_BG_CLASS(Method)                                 \
  using Method##OpBase = ::hf3fs::ec_worker::server::EcWorkerBg<#Method>; \
  struct Method##Op : public Method##OpBase

#define DEFINE_EC_WORKER_METHOD(method, Method, NORMAL_PATH_LOG_LEVEL)                                         \
  auto EcWorkerOperator::method(const Method##Req &req, const net::PeerInfo &peer) -> CoTryTask<Method##Rsp> { \
    Method##Op op(*impl_);                                                                                     \
    auto from = fmt::format("{} {}", UserIdentityFmt(req.user), peer.str);                                     \
    LOG_OP_##NORMAL_PATH_LOG_LEVEL(op, "start execution. from:{}", from);                                      \
    auto guard = op.startRecord();                                                                             \
    auto result = co_await op.handle(req);                                                                     \
    if (result.hasError()) {                                                                                   \
      guard.reportWithCode(result.error().code());                                                             \
      LOG_OP_ERR(op, "failed: {}. latency: {}", result.error(), guard.ellipse());                              \
      CO_RETURN_ERROR(result);                                                                                 \
    } else {                                                                                                   \
      guard.reportWithCode(StatusCode::kOK);                                                                   \
      LOG_OP_##NORMAL_PATH_LOG_LEVEL(op, "succeeded. latency: {}", guard.ellipse());                           \
      co_return result;                                                                                        \
    }                                                                                                          \
  }
}  // namespace hf3fs::ec_worker::server
