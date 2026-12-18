#include "storage/worker/AllocateWorker.h"

#include <folly/synchronization/Baton.h>
#include <memory>

#include "common/utils/Duration.h"
#include "common/utils/Result.h"
#include "fbs/mgmtd/MgmtdTypes.h"
#include "storage/service/Components.h"
#include "storage/store/ChunkEngine.h"

namespace hf3fs::storage {

AllocateWorker::AllocateWorker(const Config &config, Components &components)
    : config_(config),
      components_(components),
      executors_(std::make_pair(12u, 12u), std::make_shared<folly::NamedThreadFactory>("Allocate")) {}

Result<Void> AllocateWorker::start() {
  executors_.add([this] { loop(false); });
  executors_.add([this] { loop(true); });
  started_ = true;
  return Void{};
}

Result<Void> AllocateWorker::stopAndJoin() {
  stopping_ = true;
  cond_.notify_one();
  for (int i = 0; started_ && stopped_ != 2; ++i) {
    XLOGF_IF(INFO, i % 5 == 0, "Waiting for AllocateWorker@{}::loop stop...", fmt::ptr(this));
    std::this_thread::sleep_for(100_ms);
  }
  executors_.join();
  return Void{};
}

void AllocateWorker::loop(bool isCompact /* = false */) {
  bool hasWork = false;
  while (!stopping_) {
    if (!hasWork) {
      auto lock = std::unique_lock(mutex_);
      if (cond_.wait_for(lock, 100_ms, [&] { return stopping_.load(); })) {
        break;
      }
    }
    hasWork = false;

    auto minRemainGroups = config_.min_remain_groups();
    auto maxRemainGroups = config_.max_remain_groups();
    auto minRemainUltraGroups = config_.min_remain_ultra_groups();
    auto maxRemainUltraGroups = config_.max_remain_ultra_groups();
    auto &engines = components_.storageTargets.engines();

    if (isCompact) {
      if (engines.empty()) {
        continue;
      }

      std::atomic<uint32_t> remaining{static_cast<uint32_t>(engines.size() * 2)};
      std::atomic<size_t> totalFinished{0};
      folly::Baton<> baton;

      const auto maxReservedBytes = config_.max_reserved_bytes();
      const auto maxReservedUltraBytes = config_.max_reserved_ultra_bytes();
      const auto &diskInfos = components_.storageTargets.diskInfos();
      for (size_t diskIndex = 0; diskIndex < engines.size(); ++diskIndex) {
        for (bool ultraGroup : {false, true}) {
          auto threshold = ultraGroup ? maxReservedUltraBytes : maxReservedBytes;
          executors_.add([&, diskIndex, ultraGroup, threshold] {
            auto finished = ChunkEngine::compactGroups(*engines[diskIndex],
                                                       threshold,
                                                       ultraGroup,
                                                       diskIndex,
                                                       diskInfos[diskIndex].manufacturer);
            if (finished > 0) {
              totalFinished.fetch_add(finished, std::memory_order_relaxed);
            }
            if (remaining.fetch_sub(1, std::memory_order_acq_rel) == 1) {
              baton.post();
            }
          });
        }
      }

      baton.wait();
      hasWork = totalFinished.load(std::memory_order_relaxed) > 0;
    } else {
      for (auto &engine : engines) {
        if (stopping_) {
          break;
        }
        engine->allocate_groups(minRemainGroups, maxRemainGroups, 128);
        engine->allocate_ultra_groups(minRemainUltraGroups, maxRemainUltraGroups, 32);
      }
    }
  }

  XLOGF(INFO, "AllocateWorker@{}::loop(isCompact={}) stopped", fmt::ptr(this), isCompact);
  ++stopped_;
}

}  // namespace hf3fs::storage
