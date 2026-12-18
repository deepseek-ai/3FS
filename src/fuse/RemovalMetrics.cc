#include "fuse/RemovalMetrics.h"

#include <string>

#include "common/monitor/MetricTags.h"
#include "fuse/AsyncFuse.h"

namespace hf3fs::fuse {

RemovalGuard recordRemoval(std::string_view kind, uint32_t uid) {
  static auto &d = AsyncFuse::getFuseClientsInstance();
  static const auto mountName = d.fuseRemountPref.value_or(d.fuseMountpoint).native();
  static monitor::OperationRecorder recorder("fuse.removal",
                                             monitor::TagSet{{monitor::TagKey::kMountName, mountName}},
                                             /*recordErrorCode=*/true);
  return recorder.record(
      monitor::TagSet{{monitor::TagKey::kInstance, std::string(kind)}, {monitor::TagKey::kUid, std::to_string(uid)}});
}

}  // namespace hf3fs::fuse
