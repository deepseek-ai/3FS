#pragma once

#include <string>

#include "common/utils/AtomicSharedPtrTable.h"
#include "fbs/meta/Schema.h"
#include "fuse/virt/VirtNode.h"
#include "lib/common/Shm.h"

namespace hf3fs::fuse {
class IovTable {
 public:
  IovTable() = default;
  void init(const Path &mount, int cap);
  // maps the file at `shmPath`, or, for an fd registration, the already opened
  // and checked `memFd` (then `shmPath` is the registration target, shown by
  // readlink, and there is no file to unlink on removal)
  Result<std::pair<VirtAttrs, std::shared_ptr<lib::ShmBuf>>> addIov(const char *key,
                                                                    const Path &shmPath,
                                                                    int memFd,
                                                                    pid_t pid,
                                                                    uint64_t pidStartTime,
                                                                    const meta::UserInfo &ui,
                                                                    folly::Executor::KeepAlive<> exec,
                                                                    storage::client::StorageClient &sc);
  Result<std::shared_ptr<lib::ShmBuf>> rmIov(const char *key, const meta::UserInfo &ui);
  Result<VirtAttrs> lookupIov(const char *key, const meta::UserInfo &ui);
  std::optional<int> iovDesc(meta::InodeId iid);
  Result<VirtAttrs> statIov(int key, const meta::UserInfo &ui);

 public:
  VirtEntries listIovs(const meta::UserInfo &ui);

 private:
  //  static const std::string linkPref;

 public:
  std::string mountName;
  std::shared_mutex shmLock;
  robin_hood::unordered_map<Uuid, int> shmsById;
  std::unique_ptr<AtomicSharedPtrTable<lib::ShmBuf>> iovs;

 private:
  mutable std::shared_mutex iovdLock_;
  robin_hood::unordered_map<std::string, int> iovds_;
};
}  // namespace hf3fs::fuse
