#include "UserConfig.h"

#include "fbs/meta/Common.h"

namespace hf3fs::fuse {
void UserConfig::init(FuseConfig &config) {
  config_ = &config;
  configs_.reset(new AtomicSharedPtrTable<LocalConfig>(config.max_uid() + 1));

  storageMaxConcXmit_ = config.storage().net_client().rdma_control().max_concurrent_transmission();

  onConfigUpdated_ = config.addCallbackGuard([&config = config, this] {
    if (!inSysConfigUpdate_.load()) {
      storageMaxConcXmit_ = config.storage().net_client().rdma_control().max_concurrent_transmission();
    }

    std::lock_guard lock(userMtx_);
    for (auto u : users_) {
      auto lconf = configs_->table[u.toUnderType()].load();
      if (!lconf) {
        continue;
      }

      FuseConfig conf2 = config;

      std::lock_guard lock2(lconf->mtx);
      conf2.atomicallyUpdate(lconf->updatedItems, true);
      if (config.readonly()) {
        conf2.set_readonly(true);
      }
      lconf->config = std::move(conf2);
    }
  });
}

Result<std::pair<bool, int>> UserConfig::parseKey(const char *key) {
  if (!strncmp(key, "sys.", 4)) {
    auto it = std::find(systemKeys.begin(), systemKeys.end(), key + 4);
    if (it == systemKeys.end()) {
      return makeError(StatusCode::kInvalidArg, fmt::format("no such system key or key not customizable {}", key));
    } else {
      return std::make_pair(true, it - systemKeys.begin());
    }
  } else if (!strncmp(key, "usr.", 4)) {
    auto it = std::find(userKeys.begin(), userKeys.end(), key + 4);
    if (it == userKeys.end()) {
      return makeError(StatusCode::kInvalidArg, fmt::format("no such user key or key not customizable {}", key));
    } else {
      return std::make_pair(false, it - userKeys.begin());
    }
  } else {
    return makeError(StatusCode::kInvalidArg, fmt::format("key {} has to be prefixed with 'sys.' or 'usr.'", key));
  }
}

Result<VirtAttrs> UserConfig::setConfig(const char *key, const char *val, const meta::UserInfo &ui) {
  auto kres = parseKey(key);
  RETURN_ON_ERROR(kres);
  key += 4;

  auto [isSys, kidx] = *kres;
  XLOGF(DBG, "key {} is sys {} idx {}", key - 4, isSys, kidx);

  if (isSys) {
    if (ui.uid != meta::Uid(0)) {
      return makeError(MetaCode::kNoPermission, fmt::format("only root can modify system key '{}'", key - 4));
    }
    if (!strcmp(key, "storage.net_client.rdma_control.max_concurrent_transmission")) {
      auto n = atoi(val);
      if (n <= 0 || n > 2 * storageMaxConcXmit_) {
        return makeError(
            StatusCode::kInvalidArg,
            fmt::format(
                "invalid value '{}' for key '{}', possible reason is it is larger than twice of system setting {}",
                val,
                key - 4,
                storageMaxConcXmit_.load()));
      }
    }

    inSysConfigUpdate_.store(true);
    SCOPE_EXIT { inSysConfigUpdate_.store(false); };
    RETURN_ON_ERROR(config_->atomicallyUpdate({std::make_pair(key, val)}, true));
    return makeVirtSymlink(configIid(true, kidx), val, 0400, ui.uid.toUnderType(), ui.gid.toUnderType());
  } else {
    auto uid = ui.uid;

    std::lock_guard lock(userMtx_);
    if (!strcmp(key, "readonly") && strcmp(val, "true") && config_->readonly()) {
      // Recheck under userMtx_: a concurrent cluster-wide update must not leave
      // a newly published user configuration with readonly disabled.
      return makeError(StatusCode::kInvalidArg, "cannot turn off readonly mode when it is turned on by the sys admin");
    }

    auto uit = users_.find(uid);
    auto uidx = uid.toUnderType();
    XLOGF(DBG, "uid {} in user table {} max uid {}", uid, uit != users_.end(), configs_->table.size() - 1);

    if (uit == users_.end()) {
      if (uidx >= configs_->table.size()) {
        return makeError(MetaCode::kNoPermission, fmt::format("uid {} too large for user config", uid));
      }

      configs_->table[uidx].store(std::make_shared<LocalConfig>(*config_));
      users_.insert(uid);
    }

    auto lconf = configs_->table[uidx].load();

    std::lock_guard lock2(lconf->mtx);
    auto kv = std::make_pair(key, val);
    auto res = lconf->config.atomicallyUpdate({kv}, true);
    RETURN_ON_ERROR(res);
    lconf->updatedItems.emplace_back(std::move(kv));

    return makeVirtSymlink(configIid(false, kidx), val, 0400, uid.toUnderType(), ui.gid.toUnderType());
  }

  return makeError(MetaCode::kNoPermission, fmt::format("key '{}' not found in config, or not allowed to be set", key));
}

Result<VirtAttrs> UserConfig::lookupConfig(const char *key, const meta::UserInfo &ui) {
  XLOGF(DBG, "lookup config got uid {}", ui.uid);

  auto kres = parseKey(key);
  RETURN_ON_ERROR(kres);
  key += 4;

  auto [isSys, kidx] = *kres;
  return statConfig(configIid(isSys, kidx), ui);
}

const FuseConfig &UserConfig::getConfig(const meta::UserInfo &ui) {
  const auto index = ui.uid.toUnderType();
  if (index < configs_->table.size()) {
    // Entries are published once and retained until shutdown.
    if (auto local = configs_->table[index].load()) {
      return local->config;
    }
  }
  return *config_;
}

Result<VirtAttrs> UserConfig::statConfig(meta::InodeId iid, const meta::UserInfo &ui) {
  XLOGF(DBG, "stat config got uid {}", ui.uid);

  if (iid.virtTag() != meta::InodeId::VirtTag::kGetConf || iid.virtPayload() == 0) {
    return makeError(MetaCode::kNotFound, "iid not a config entry");
  }
  auto kidx = (int64_t)(iid.virtPayload() - 1);
  if (kidx >= (int64_t)(systemKeys.size() + userKeys.size())) {
    return makeError(MetaCode::kNotFound, "iid not a config entry");
  }
  auto isSys = kidx < (int64_t)systemKeys.size();
  if (!isSys) {
    kidx -= (int)systemKeys.size();
  }

  // Copying item metadata must not race the global-update callback's assignment.
  std::lock_guard lock(userMtx_);
  auto config = isSys ? *config_ : getConfig(ui);
  auto key = isSys ? systemKeys[kidx] : userKeys[kidx];
  return makeVirtSymlink(iid,
                         config.find(key).value()->toString(),
                         isSys ? 0444u : 0400u,
                         ui.uid.toUnderType(),
                         ui.gid.toUnderType());
}

VirtEntries UserConfig::listConfig(const meta::UserInfo &ui) {
  XLOGF(DBG, "list config got uid {}", ui.uid);

  auto entries = std::make_shared<std::vector<VirtEntry>>();
  entries->reserve(systemKeys.size() + userKeys.size());

  for (const auto &k : systemKeys) {
    auto key = "sys." + k;
    entries->push_back(VirtEntry{key, *lookupConfig(key.data(), ui)});
  }
  for (const auto &k : userKeys) {
    auto key = "usr." + k;
    entries->push_back(VirtEntry{key, *lookupConfig(key.data(), ui)});
  }

  return entries;
}
}  // namespace hf3fs::fuse
