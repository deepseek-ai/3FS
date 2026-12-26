#pragma once

#include "FuseConfig.h"
#include "common/utils/AtomicSharedPtrTable.h"
#include "fbs/meta/Common.h"
#include "fbs/meta/Schema.h"
#include "fuse/virt/VirtNode.h"

namespace hf3fs::fuse {
class UserConfig {
 public:
  UserConfig() = default;
  void init(FuseConfig &config);
  void stop() { onConfigUpdated_.reset(); }
  Result<VirtAttrs> setConfig(const char *key, const char *val, const meta::UserInfo &ui);
  Result<VirtAttrs> lookupConfig(const char *key, const meta::UserInfo &ui);
  Result<VirtAttrs> statConfig(meta::InodeId iid, const meta::UserInfo &ui);
  VirtEntries listConfig(const meta::UserInfo &ui);

 public:
  const FuseConfig &getConfig(const meta::UserInfo &ui);
  bool readonly(const meta::UserInfo &ui) {
#ifdef FUSE_READ_ONLY
    (void)ui;
    return true;
#else
    return config_->readonly() || getConfig(ui).readonly();
#endif
  }

 public:
  const std::vector<std::string> systemKeys{"storage.net_client.rdma_control.max_concurrent_transmission",
                                            "storage.net_client.enable_rdma_control",
                                            "periodic_sync.enable",
                                            "periodic_sync.interval",
                                            "periodic_sync.flush_write_buf",
                                            "max_jobs_per_ioring",
                                            "blob_dir.revalidate_on_first_read",
                                            "blob_dir.estale_as_enoent",
                                            "fdatasync_update_length"};
  const std::vector<std::string> userKeys{"enable_read_cache",
                                          "readonly",
                                          "dryrun_bench_mode",
                                          "flush_on_stat",
                                          "sync_on_stat",
                                          "attr_timeout",
                                          "entry_timeout",
                                          "negative_timeout",
                                          "symlink_timeout",
                                          "auto_lazy_eof",
                                          "auto_lazy_eof_min_appends"};

 private:
  Result<std::pair<bool, int>> parseKey(const char *key);
  // config entries share the get-conf payload space (system keys first, then
  // user keys), whether addressed through get-conf (lookupConfig) or created
  // through set-conf (setConfig), so both are served by the same statConfig
  meta::InodeId configIid(bool isSys, int kidx) {
    return meta::InodeId::confEntry((isSys ? 0 : systemKeys.size()) + kidx);
  }

 private:
  FuseConfig *config_;
  struct LocalConfig {
    LocalConfig(const FuseConfig &globalConfig)
        : config(globalConfig) {}
    std::mutex mtx;
    FuseConfig config;
    std::vector<config::KeyValue> updatedItems;
  };
  std::unique_ptr<AtomicSharedPtrTable<LocalConfig>> configs_;
  std::mutex userMtx_;
  std::set<meta::Uid> users_;

 private:
  std::atomic<int> storageMaxConcXmit_;
  std::atomic<bool> inSysConfigUpdate_{false};
  std::unique_ptr<ConfigCallbackGuard> onConfigUpdated_;
};
}  // namespace hf3fs::fuse
