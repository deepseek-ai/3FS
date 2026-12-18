#pragma once

#include <fmt/format.h>
#include <folly/logging/xlog.h>
#include <memory>
#include <mutex>
#include <stdexcept>

#include "common/net/ib/IBDevice.h"

namespace hf3fs::blob_kv::internal {

// One lease per Runtime, released after its network resources are stopped.
// A host that pre-starts IB retains ownership and must outlive all leases.
class IbRuntime {
 public:
  explicit IbRuntime(const net::IBConfig &config) {
    auto &s = state();
    std::lock_guard lock(s.mutex);
    XLOGF_IF(WARN,
             net::IBManager::initialized() && net::IBManager::instance().config().toString() != config.toString(),
             "BlobKV IB configuration differs from the active runtime; keeping the active config");
    runtime_ = s.runtime.lock();
    if (!runtime_) {
      const bool ownsIb = !net::IBManager::initialized();
      auto runtime = std::shared_ptr<net::IBManager>(&net::IBManager::instance(), [ownsIb](net::IBManager *) {
        if (ownsIb) net::IBManager::stop();
      });
      if (ownsIb) {
        auto result = net::IBManager::start(config);
        if (!result) {
          throw std::runtime_error(fmt::format("Failed to start IBManager: {}", result.error()));
        }
      }
      runtime_ = std::move(runtime);
      s.runtime = runtime_;
    }
  }

  ~IbRuntime() {
    auto &s = state();
    std::lock_guard lock(s.mutex);
    // Serialize the last release with acquisition of the next runtime.
    runtime_.reset();
  }

  IbRuntime(const IbRuntime &) = delete;
  IbRuntime &operator=(const IbRuntime &) = delete;

 private:
  struct State {
    std::mutex mutex;
    std::weak_ptr<net::IBManager> runtime;
  };

  static State &state() {
    static State state;
    return state;
  }

  std::shared_ptr<net::IBManager> runtime_;
};

}  // namespace hf3fs::blob_kv::internal
