#include "NewCoreService.h"

#include "common/utils/RenderConfig.h"
#include "common/utils/suicide.h"
#include "fbs/core/service/Rpc.h"

namespace hf3fs::core {

Result<Void> NewCoreService::updateConfig(const String &configContent, const String &configDesc) {
  auto lock = std::unique_lock(appMutex_);
  if (!app_->configPushable()) {
    XLOGF(WARN,
          "Update config ignored: this app declares that its config is not hotupdatable. desc: {}\nConfig content:\n{}",
          configDesc,
          configContent);
    Result<Void> error = makeError(StatusCode::kCannotPushConfig);
    cm_.updateConfigRecord(error.error(), configDesc);
    return error;
  }
  auto res = cm_.updateConfig(configContent, configDesc, *app_->getConfig(), app_->info());
  if (res) {
    app_->onConfigUpdated();
  }
  return res;
}

Result<Void> NewCoreService::validateConfig(const String &configContent, const String &configDesc) {
  auto lock = std::unique_lock(appMutex_);
  auto *cfg = app_->getConfig();
  auto renderRes = hf3fs::renderConfig(configContent, app_->info());
  if (renderRes.hasError()) {
    XLOGF(ERR,
          "Validate config failed at rendering: {}. desc: {}\nConfig content:\n{}",
          renderRes.error(),
          configDesc,
          configContent);
    RETURN_ERROR(renderRes);
  }
  auto validateRes = cfg->validateUpdate(std::string_view(*renderRes));
  if (validateRes.hasError()) {
    XLOGF(ERR,
          "Validate config failed at validating: {}. desc: {}\nConfig content:\n{}\nRendered content:\n{}",
          validateRes.error(),
          configDesc,
          configContent,
          *renderRes);
    RETURN_ERROR(validateRes);
  }
  XLOGF(INFO,
        "Validate config succeeded. desc: {}\nConfig content:\n{}\nRendered content:\n{}",
        configDesc,
        configContent,
        *renderRes);
  return Void{};
}

CoTryTask<EchoRsp> NewCoreService::echo(serde::CallContext &ctx, const EchoReq &req) {
  co_return req;  //
}

CoTryTask<GetConfigRsp> NewCoreService::getConfig(serde::CallContext &ctx, const GetConfigReq &req) {
  auto lock = std::unique_lock(appMutex_);
  auto cfg = app_->getConfig();
  auto toml = cfg->toToml(req.configKey);
  CO_RETURN_ON_ERROR(toml);
  std::stringstream ss;
  ss << toml::toml_formatter(*toml, toml::toml_formatter::default_flags & ~toml::format_flags::indentation);
  co_return GetConfigRsp::create(ss.str());
}

CoTryTask<RenderConfigRsp> NewCoreService::renderConfig(serde::CallContext &ctx, const RenderConfigReq &req) {
  auto lock = std::unique_lock(appMutex_);
  auto res = [globalApp = app_](const String &configContent,
                                bool testUpdate,
                                bool isHotUpdate) -> Result<std::pair<String, Result<String>>> {
    if (!globalApp) {
      return makeError(StatusCode::kNoApplication);
    }
    auto renderRes = hf3fs::renderConfig(configContent, globalApp->info());
    RETURN_ON_ERROR(renderRes);
    if (!testUpdate) {
      return std::make_pair(std::move(*renderRes), Result<String>(""));
    }
    auto cfg = globalApp->getConfig();
    auto newCfg = cfg->clonePtr();
    auto updateRes = newCfg->atomicallyUpdate(std::string_view(*renderRes), isHotUpdate);
    if (updateRes.hasError()) {
      return std::make_pair(std::move(*renderRes), Result<String>(makeError(updateRes.error())));
    } else {
      return std::make_pair(std::move(*renderRes), Result<String>(newCfg->toString()));
    }
  }(req.configTemplate, req.testUpdate, req.isHotUpdate);

  CO_RETURN_ON_ERROR(res);

  auto &[content, updateRes] = *res;
  if (updateRes) {
    co_return RenderConfigRsp::create(std::move(content), Status(StatusCode::kOK), std::move(*updateRes));
  } else {
    co_return RenderConfigRsp::create(std::move(content), std::move(updateRes.error()));
  }
}

CoTryTask<HotUpdateConfigRsp> NewCoreService::hotUpdateConfig(serde::CallContext &ctx, const HotUpdateConfigReq &req) {
  CO_RETURN_ON_ERROR(co_await configAdminAuth_.authorize(req, ctx));
  auto lock = std::unique_lock(appMutex_);
  auto res = cm_.hotUpdateConfig(req.update, req.render, *app_->getConfig(), app_->info());
  if (res) {
    app_->onConfigUpdated();
  }
  CO_RETURN_ON_ERROR(res);
  co_return HotUpdateConfigRsp::create();
}

CoTryTask<GetLastConfigUpdateRecordRsp> NewCoreService::getLastConfigUpdateRecord(
    serde::CallContext &ctx,
    const GetLastConfigUpdateRecordReq &req) {
  auto lock = std::unique_lock(appMutex_);
  co_return GetLastConfigUpdateRecordRsp::create(cm_.lastConfigUpdateRecord);
}

CoTryTask<ShutdownRsp> NewCoreService::shutdown(serde::CallContext &ctx, const ShutdownReq &req) {
  CO_RETURN_ON_ERROR(co_await configAdminAuth_.authorize(req, ctx));
  CO_RETURN_ON_ERROR(suicide(req.graceful));
  co_return ShutdownRsp::create();
}

}  // namespace hf3fs::core
