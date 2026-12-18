#include "AdminUtils.h"

#include <string_view>
#include <utility>

#include "AdminEnv.h"
#include "common/utils/RenderConfig.h"
#include "common/utils/Toml.hpp"
#include "fbs/mgmtd/MgmtdTypes.h"

namespace hf3fs::client::cli {

CoTryTask<EcResyncIdRanges> fetchEcResyncIdRanges(AdminEnv &env, const std::shared_ptr<RoutingInfo> &ri) {
  auto configRes = co_await env.mgmtdClientGetter()->getConfig(flat::NodeType::EC_WORKER, flat::ConfigVersion(0));
  CO_RETURN_ON_ERROR(configRes);
  if (!configRes->has_value()) {
    co_return makeError(StatusCode::kInvalidConfig, "EC_WORKER config not found in mgmtd");
  }

  // The stored config is a jinja2 template; render it the way an EC worker would. Use a live EC worker's app
  // info as the rendering context so node-conditional templates resolve realistically.
  const flat::AppInfo *appInfo = nullptr;
  flat::AppInfo ecWorkerApp;
  auto ecWorkers = ri->getNodeBy(flat::selectNodeByType(flat::NodeType::EC_WORKER) && flat::selectActiveNode());
  if (!ecWorkers.empty()) {
    static_cast<flat::FbsAppInfo &>(ecWorkerApp) = ecWorkers.front().app;
    ecWorkerApp.clusterId = env.clusterId;
    ecWorkerApp.tags = ecWorkers.front().tags;
    appInfo = &ecWorkerApp;
  }
  auto rendered = renderConfig((*configRes)->content, appInfo);
  CO_RETURN_ON_ERROR(rendered);

  toml::parse_result parsed;
  try {
    parsed = toml::parse(*rendered);
  } catch (const toml::parse_error &e) {
    co_return makeError(StatusCode::kInvalidConfig,
                        fmt::format("failed to parse EC_WORKER config: {}", e.description()));
  }

  EcResyncIdRanges ranges;
  const std::pair<std::string_view, uint64_t &> keys[] = {
      {"min_resync_target_id", ranges.minTargetId},
      {"max_resync_target_id", ranges.maxTargetId},
      {"min_resync_chain_id", ranges.minChainId},
      {"max_resync_chain_id", ranges.maxChainId},
  };
  for (auto &[key, value] : keys) {
    const auto parsedValue = parsed.at_path(fmt::format("server.service.ec_resync.{}", key)).value<uint64_t>();
    if (!parsedValue) {
      co_return makeError(StatusCode::kInvalidConfig,
                          fmt::format("server.service.ec_resync.{} not found in EC_WORKER config", key));
    }
    value = *parsedValue;
  }
  co_return ranges;
}

}  // namespace hf3fs::client::cli
