#include "KvCacheLibConfig.h"

#include <folly/logging/xlog.h>
#include <sstream>

#include "common/utils/RenderConfig.h"

namespace hf3fs::kvcache::lib {

namespace {
hf3fs::Result<hf3fs::Void> validateSessionClient(const client::MgmtdClientForClient::Config &mgmtd) {
  if (!mgmtd.enable_auto_extend_client_session() || mgmtd.auto_extend_client_session_interval() <= 0_s) {
    return makeError(StatusCode::kConfigValidateFailed, "Mgmtd config requires periodic client session renewal");
  }
  if (mgmtd.enable_auto_heartbeat() || mgmtd.longest_heartbeat_free_interval() != 0_s) {
    return makeError(StatusCode::kConfigValidateFailed, "KvCacheLib uses client sessions, not server heartbeats");
  }
  return Void{};
}

/// The sections the launcher shares with the runtime config, [client] and [mgmtd], as a TOML document with all their
/// values, defaults included. The launcher's other sections are not runtime keys.
std::string sharedLauncherSections(const KvCacheLauncherConfig &launcher) {
  toml::table shared;
  shared.insert("client", launcher.client().toToml());
  shared.insert("mgmtd", launcher.mgmtd().toToml());
  return config::tomlToString(shared);
}
}  // namespace

hf3fs::Result<hf3fs::Void> KvCacheLauncherConfig::overallValidate() const { return validateSessionClient(mgmtd()); }

hf3fs::Result<hf3fs::Void> KvCacheRuntimeConfig::overallValidate() const { return validateSessionClient(mgmtd()); }

hf3fs::Result<SplitRuntimeConfig> splitRuntimeConfig(std::string_view rendered) {
  toml::table table;
  try {
    table = toml::parse(rendered);
  } catch (const toml::parse_error &e) {
    std::stringstream ss;
    ss << e;
    return makeError(StatusCode::kConfigParseError, ss.str());
  }
  auto *app = table.get("app");
  if (app == nullptr) {
    // Passed on unchanged, so configs without [app] are parsed exactly as before.
    return SplitRuntimeConfig{.runtime = std::string(rendered), .app = {}};
  }
  if (!app->is_table()) {
    return makeError(StatusCode::kConfigInvalidType, "app must be a table");
  }
  // `app = { ... }` is a valid inline table, which would serialize as `{ ... }`: write its keys at the top level.
  app->as_table()->is_inline(false);
  SplitRuntimeConfig split{.runtime = {}, .app = config::tomlToString(*app)};
  table.erase("app");
  split.runtime = config::tomlToString(table);
  return split;
}

RuntimeConfigUpdater::RuntimeConfigUpdater(const flat::AppInfo &appInfo, const KvCacheLauncherConfig &launcher)
    : appInfo_(appInfo) {
  // [client] and [mgmtd] start as copies of the launcher's, so a published config only sets what differs. This
  // cannot fail: the values come from a launcher config, which passed the same validation.
  auto res = config_.atomicallyUpdate(std::string_view(sharedLauncherSections(launcher)), /*isHotUpdate=*/false);
  XLOGF_IF(FATAL, !res, "KvCacheLib: copy launcher sections into the runtime config failed: {}", res.error());
}

hf3fs::Result<hf3fs::Void> RuntimeConfigUpdater::checkApplied() const {
  if (applied_) return hf3fs::Void{};
  if (!lastError_.isOK()) return makeError(lastError_);
  return makeError(StatusCode::kInvalidArg, "No runtime config published in mgmtd");
}

hf3fs::Result<hf3fs::Void> RuntimeConfigUpdater::apply(const String &content, const String &desc) {
  // E.g. republished with only a new description: nothing to render, update or call back.
  if (applied_ && content == lastAppliedContent_) {
    return hf3fs::Void{};
  }
  if (!lastError_.isOK() && content == lastFailedContent_) {
    return makeError(lastError_);
  }
  auto result = [&]() -> hf3fs::Result<hf3fs::Void> {
    auto rendered = renderConfig(content, &appInfo_);
    RETURN_ON_ERROR(rendered);
    auto split = splitRuntimeConfig(*rendered);
    RETURN_ON_ERROR(split);
    RETURN_ON_ERROR(config_.atomicallyUpdate(std::string_view(split->runtime), /*isHotUpdate=*/applied_));
    *appConfig_.wlock() = std::move(split->app);
    return hf3fs::Void{};
  }();
  if (!result) {
    lastFailedContent_ = content;
    lastError_ = result.error();
    XLOGF(WARN,
          "KvCacheLib: runtime config update failed, keeping the previous config until a new version is published: "
          "{}. {}",
          result.error(),
          desc);
    return result;
  }
  applied_ = true;
  lastAppliedContent_ = content;
  lastFailedContent_.clear();
  lastError_ = hf3fs::Status::OK;
  XLOGF(INFO, "KvCacheLib: runtime config applied. {}", desc);
  return hf3fs::Void{};
}

}  // namespace hf3fs::kvcache::lib
