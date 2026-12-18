#pragma once

#include "common/app/ApplicationBase.h"
#include "common/app/ConfigManager.h"
#include "common/serde/CallContext.h"
#include "core/service/ConfigAdminAuth.h"
#include "fbs/core/service/CoreServiceBase.h"

namespace hf3fs::core {
class NewCoreService : public serde::ServiceWrapper<NewCoreService, CoreServiceBase> {
 public:
  NewCoreService(ApplicationBase *app, ConfigAdminAuth::Validator validate)
      : app_(app),
        configAdminAuth_(std::move(validate)) {
    XLOGF_IF(FATAL, app == nullptr, "invalid app ptr");
    XLOGF_IF(FATAL, app->getConfig() == nullptr, "invalid app config ptr");
  }

  Result<Void> updateConfig(const String &configContent, const String &configDesc);

  Result<Void> validateConfig(const String &configContent, const String &configDesc);

  ConfigStatus getConfigStatus() {
    auto lock = std::unique_lock(appMutex_);
    return cm_.configStatus;
  }

#define DEFINE_SERDE_SERVICE_METHOD_FULL(svc, name, Name, id, reqtype, rsptype) \
  CoTryTask<rsptype> name(serde::CallContext &ctx, const reqtype &req);

#include "fbs/core/service/CoreServiceDef.h"

 private:
  ApplicationBase *app_ = nullptr;
  ConfigAdminAuth configAdminAuth_;
  std::mutex appMutex_;
  app::ConfigManager cm_;
};
}  // namespace hf3fs::core
