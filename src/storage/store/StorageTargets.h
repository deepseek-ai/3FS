#pragma once

#include <folly/Synchronized.h>
#include <map>
#include <mutex>

#include "chunk_engine/src/cxx.rs.h"
#include "common/utils/CPUExecutorGroup.h"
#include "common/utils/CoLockManager.h"
#include "common/utils/ConfigBase.h"
#include "common/utils/RobinHood.h"
#include "common/utils/SysResource.h"
#include "fbs/mgmtd/HeartbeatInfo.h"
#include "fbs/storage/Common.h"
#include "storage/service/TargetMap.h"
#include "storage/store/ChunkEngine.h"
#include "storage/store/StorageTarget.h"

namespace hf3fs::test {
struct StorageTargetsHelper;
}

namespace hf3fs::storage {

class StorageTargets {
 public:
  class Config : public ConfigBase<Config> {
    CONFIG_ITEM(target_paths, std::vector<Path>{}, [](auto &vec) { return !vec.empty(); });
    CONFIG_ITEM(target_num_per_path, 0u);
    // optional standalone root path for chunk engine meta RocksDB. empty (default) keeps
    // the legacy layout `{target_path}/engine/meta`. if set, the meta RocksDB of the engine
    // on disk at `{target_path}` is placed at
    // `{meta_rocksdb_path}/{target_path with '/' replaced by '_'}`.
    CONFIG_ITEM(meta_rocksdb_path, Path{});
    CONFIG_ITEM(use_direct_io_for_wal, false);
    CONFIG_ITEM(use_direct_reads, false);
    CONFIG_ITEM(block_cache_size, 0_B);
    CONFIG_HOT_UPDATED_ITEM(meta_cache_max_size, 400_MB);  // total meta-cache budget, split across target engines.
    CONFIG_HOT_UPDATED_ITEM(space_info_cache_timeout, 5_s);
    CONFIG_HOT_UPDATED_ITEM(allow_disk_without_uuid, false);
    CONFIG_DEPRECATED(collect_all_fds, create_engine_path);
    CONFIG_OBJ(storage_target, StorageTarget::Config);
  };

  class CreateConfig : public ConfigBase<CreateConfig> {
    CONFIG_ITEM(target_ids, std::vector<flat::TargetId::UnderlyingType>{});
    CONFIG_ITEM(allow_disk_without_uuid, false);
    CONFIG_ITEM(allow_existing_targets, false);
    CONFIG_DEPRECATED(physical_file_count, chunk_size_list, only_chunk_engine);
  };

  StorageTargets(const Config &config, AtomicallyTargetMap &targetMap)
      : config_(config),
        targetMap_(targetMap) {}

  Result<Void> init(CPUExecutorGroup &executor);

  // create a batch of storage targets.
  Result<Void> create(const CreateConfig &createConfig);

  // create new storage target.
  Result<Void> create(const CreateTargetReq &req);

  // open a batch of storage targets.
  Result<Void> load(CPUExecutorGroup &executor);

  // load a target.
  Result<Void> loadTarget(const Path &targetPath);

  // get space info.
  Result<std::vector<SpaceInfo>> spaceInfos(bool force);

  // get target paths.
  auto &targetPaths() const { return targetPaths_; }

  // get disk info (manufacturer, firmware, etc.) of each target path.
  auto &diskInfos() const { return diskInfos_; }

  auto &diskMediaTypes() const { return diskMediaTypes_; }

  // chunk engines.
  auto &engines() const { return engines_; }

  // remove target.
  Result<Void> removeTarget(const Target &target);

 private:
  std::shared_ptr<StorageTarget> makeTarget(uint32_t diskIndex);
  Result<Void> createTarget(uint32_t diskIndex, PhysicalConfig &config, bool allowExisting);
  void initTargetEngineId(PhysicalConfig &config);

  friend struct test::StorageTargetsHelper;
  ConstructLog<"storage::StorageTargets"> constructLog_;
  const Config &config_;
  AtomicallyTargetMap &targetMap_;

  std::vector<Path> targetPaths_;
  std::vector<SysResource::DiskInfo> diskInfos_;  // one per target path.
  std::vector<SysResource::DiskMediaType> diskMediaTypes_;
  std::map<Path, uint32_t> pathToDiskIndex_;
  std::vector<rust::Box<chunk_engine::Engine>> engines_;
  // Destroy/unregister callbacks (waiting for in-flight collection) before destroying their engines.
  std::vector<std::unique_ptr<ChunkEngine::RocksDBRecorders>> engineRecorders_;

  CoLockManager<> targetLocks_;
  RelativeTime spaceInfoUpdatedTime_;
  std::vector<SpaceInfo> cachedSpaceInfos_;

  folly::Synchronized<robin_hood::unordered_map<PrefixId, Path>, std::mutex> prefixIds_{};
  std::unique_ptr<ConfigCallbackGuard> onConfigUpdated_;
};

}  // namespace hf3fs::storage
