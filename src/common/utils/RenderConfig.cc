#include "RenderConfig.h"

#include <jinja2cpp/template.h>
#include <jinja2cpp/user_callable.h>

#include "common/utils/StringUtils.h"
#include "common/utils/SysResource.h"
#include "fmt/core.h"

namespace hf3fs {
namespace {
auto getMapFromGenericMap(const jinja2::GenericMap &m, const String &key) {
  if (!m.HasValue(key)) throw std::runtime_error(fmt::format("'{}' not found", key));
  auto v = m.GetValueByName(key);
  const auto *vm = v.getPtr<jinja2::GenericMap>();
  if (!vm) throw std::runtime_error(fmt::format("'{}' not GenericMap", key));
  return *vm;
}

template <typename T, bool ThrowIfMissing>
std::conditional_t<ThrowIfMissing, T, std::optional<T>> getValueFromGenericMap(const jinja2::GenericMap &m,
                                                                               const String &key) {
  if (m.HasValue(key)) {
    auto value = m.GetValueByName(key);
    auto *p = value.getPtr<T>();
    if (p) return *p;
  }
  if constexpr (ThrowIfMissing)
    throw std::runtime_error(fmt::format("'{}' missing", key));
  else
    return std::nullopt;
}

template <bool ThrowIfMissing>
std::conditional_t<ThrowIfMissing, String, std::optional<String>> getStringFromGenericMap(const jinja2::GenericMap &m,
                                                                                          const String &key) {
  if (m.HasValue(key)) {
    auto value = m.GetValueByName(key);
    auto s = value.getPtr<nonstd::string_view>();
    if (s) return String(*s);
  }
  if constexpr (ThrowIfMissing)
    throw std::runtime_error(fmt::format("'{}' missing", key));
  else
    return std::nullopt;
}
}  // namespace

Result<flat::ReleaseVersion> parseReleaseVersion(const String &str, const flat::ReleaseVersion &actual) {
  {
    auto [r, tagDate] = scn::scan_tuple<uint32_t>(str, "{}");
    if (r && r.range().empty()) {
      return flat::ReleaseVersion(actual.getIsReleaseVersion(),
                                  tagDate,
                                  actual.getPatchVersion(),
                                  actual.getPipelineId(),
                                  actual.getCommitHashShort());
    }
  }
  for (auto branch : {"rel", "dev"}) {
    auto fmt = fmt::format("{{}}-{}-{{}}", branch);
    auto [r, tagDate, patchVersion] = scn::scan_tuple<uint32_t, uint32_t>(str, fmt);
    if (r && r.range().empty()) {
      return flat::ReleaseVersion(std::string(branch) == "rel",
                                  tagDate,
                                  patchVersion,
                                  actual.getPipelineId(),
                                  actual.getCommitHashShort());
    }
  }
  {
    auto [r, tagDate, branch] = scn::scan_tuple<uint32_t, String>(str, "{}-{}");
    if (r && r.range().empty()) {
      return flat::ReleaseVersion(branch == "rel",
                                  tagDate,
                                  actual.getPatchVersion(),
                                  actual.getPipelineId(),
                                  actual.getCommitHashShort());
    }
  }
  {
    auto [r, major, minor, patch, pipelineId] =
        scn::scan_tuple<uint8_t, uint8_t, uint8_t, uint32_t>(str, "{}.{}.{}-{}");
    if (r && r.range().empty()) {
      return flat::ReleaseVersion::fromV0(major,
                                          minor,
                                          patch,
                                          actual.commitHashShort,
                                          actual.buildTimeInSeconds,
                                          pipelineId);
    }
  }
  {
    auto [r, major, minor, patch] = scn::scan_tuple<uint8_t, uint8_t, uint8_t>(str, "{}.{}.{}");
    if (r && r.range().empty()) {
      return flat::ReleaseVersion::fromV0(major,
                                          minor,
                                          patch,
                                          actual.commitHashShort,
                                          actual.buildTimeInSeconds,
                                          actual.buildPipelineId);
    }
    if (!r) {
      return MAKE_ERROR_F(StatusCode::kInvalidArg,
                          "parse releaseVersion failed. SCN({}): {}",
                          toStringView(r.error().code()),
                          r.error().msg());
    }
    return MAKE_ERROR_F(StatusCode::kInvalidArg, "parse releaseVersion failed: unknown format '{}'", str);
  }
}

Result<String> renderConfig(const String &configTemplate,
                            const flat::AppInfo *appInfo,
                            const std::map<String, String> *envs) {
  jinja2::ValuesMap params;
  flat::AppInfo defaultAppInfo;
  if (!appInfo) {
    defaultAppInfo.releaseVersion = flat::ReleaseVersion::fromVersionInfo();
    defaultAppInfo.pid = SysResource::pid();
    auto hostnameRes = SysResource::hostname();
    RETURN_ON_ERROR(hostnameRes);
    defaultAppInfo.hostname = std::move(*hostnameRes);
    appInfo = &defaultAppInfo;
  }

  {
    jinja2::ValuesMap tags;
    for (const auto &tp : appInfo->tags) {
      tags[tp.key] = tp.value;
    }

    jinja2::ValuesMap app;
    app["nodeId"] = appInfo->nodeId.toUnderType();
    app["hostname"] = appInfo->hostname;
    app["pid"] = appInfo->pid;
    app["tags"] = std::move(tags);
    app["clusterId"] = appInfo->clusterId;

    params["app"] = std::move(app);
  }

  {
    jinja2::ValuesMap env;
    for (const auto &[k, v] : SysResource::getAllEnvs()) {
      env[k] = v;
    }
    if (envs) {
      for (const auto &[k, v] : *envs) {
        env[k] = v;
      }
    }
    params["env"] = env;
  }

  params["hasTag"] = MakeCallable(
      [](const jinja2::GenericMap &app, const String &tagKey) {
        auto tagsMap = getMapFromGenericMap(app, "tags");
        return tagsMap.HasValue(tagKey);
      },
      jinja2::ArgInfo{"app"},
      jinja2::ArgInfo{"tagKey"});

  params["hasTagValue"] = MakeCallable(
      [](const jinja2::GenericMap &app, const String &tagKey, const String &tagValue) {
        auto tagsMap = getMapFromGenericMap(app, "tags");
        auto value = getStringFromGenericMap<false>(tagsMap, tagKey);
        return value && *value == tagValue;
      },
      jinja2::ArgInfo{"app"},
      jinja2::ArgInfo{"tagKey"},
      jinja2::ArgInfo{"tagValue"});

  auto releaseVersionCompare = MakeCallable(
      [&](const jinja2::GenericMap &, const String &relation, const String &arg) -> bool {
        auto actual = appInfo->releaseVersion;
        auto expectRes = parseReleaseVersion(arg, actual);
        if (!expectRes) {
          throw std::runtime_error(String(expectRes.error().message()));
        }
        auto expect = *expectRes;
        if (relation == "<") return actual < expect;
        if (relation == "<=") return actual <= expect;
        if (relation == "==") return actual == expect;
        if (relation == ">") return actual > expect;
        if (relation == ">=") return actual >= expect;
        if (relation == "!=") return actual != expect;
        throw std::runtime_error(fmt::format("Unsupported relation: {}", relation));
      },
      jinja2::ArgInfo{"app"},
      jinja2::ArgInfo{"relation"},
      jinja2::ArgInfo{"arg"});

  params["relaseVersionCompare"] = releaseVersionCompare;
  params["releaseVersionCompare"] = releaseVersionCompare;

  jinja2::Template tpl;
  auto loadRes = tpl.Load(configTemplate);
  if (!loadRes) {
    return makeError(StatusCode::kInvalidConfig,
                     fmt::format("Failed to render config: {}", loadRes.error().ToString()));
  }

  auto res = tpl.RenderAsString(params);
  if (res) {
    return res.value();
  } else {
    return makeError(StatusCode::kInvalidConfig, fmt::format("Failed to render config: {}", res.error().ToString()));
  }
}
}  // namespace hf3fs
