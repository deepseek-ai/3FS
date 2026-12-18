#pragma once

#include <atomic>
#include <cstdint>
#include <folly/hash/Hash.h>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "common/utils/Uuid.h"

namespace hf3fs::blobdir {

// The complete index etag identity. A generation's data chunks share its UUID; seq
// identifies a published revision within it: 0 for a UUID-only etag (formats 0/1),
// >= 1 for a versioned etag.
struct BlobVersion {
  Uuid uuid = Uuid::zero();
  uint64_t seq = 0;
  bool operator==(const BlobVersion &) const = default;

  struct Hash {
    size_t operator()(const BlobVersion &version) const { return folly::hash::hash_combine(version.uuid, version.seq); }
  };
};

// Shared by readers of the same logical name and version. Stale is terminal; publish it
// through ReadVersions::invalidate so an in-flight selection cannot miss it.
struct ReadVersion {
  explicit ReadVersion(BlobVersion id)
      : id(id) {}
  const BlobVersion id;
  std::atomic<bool> stale{false};

 private:
  friend class ReadVersions;
  using Pins = std::vector<std::shared_ptr<ReadVersion>>;
  struct Registry {
    std::mutex mutex;
    std::unordered_map<BlobVersion, std::weak_ptr<ReadVersion>, BlobVersion::Hash> versions;
    std::vector<std::weak_ptr<Pins>> selecting;
  };
  std::shared_ptr<Registry> registry_;
};

class ReadVersions {
 public:
  // Opaque lifetime token: invalidations published during this selection are
  // retained until it registers its chosen version or abandons initialization.
  std::shared_ptr<void> select() {
    auto pins = std::make_shared<ReadVersion::Pins>();
    std::lock_guard lock(registry_->mutex);
    std::erase_if(registry_->selecting, [](const auto &pending) { return pending.expired(); });
    registry_->selecting.push_back(pins);
    return pins;
  }

  std::shared_ptr<ReadVersion> get(const BlobVersion &id) {
    std::lock_guard lock(registry_->mutex);
    std::erase_if(registry_->versions, [](const auto &entry) { return entry.second.expired(); });
    auto &entry = registry_->versions[id];
    auto version = entry.lock();
    if (!version) {
      version = std::make_shared<ReadVersion>(id);
      version->registry_ = registry_;
      entry = version;
    }
    return version;
  }

  // Called only after a data read's index diagnosis confirms replacement or deletion
  // of this exact version. Registration and publication share the same mutex.
  static void invalidate(const std::shared_ptr<ReadVersion> &version) {
    if (const auto &registry = version->registry_) {
      std::lock_guard lock(registry->mutex);
      if (version->stale.load(std::memory_order_acquire)) return;
      std::erase_if(registry->selecting, [&](const auto &pending) {
        auto pins = pending.lock();
        if (!pins) return true;
        pins->push_back(version);
        return false;
      });
      version->stale.store(true, std::memory_order_release);
    } else {
      version->stale.store(true, std::memory_order_release);
    }
  }

 private:
  const std::shared_ptr<ReadVersion::Registry> registry_ = std::make_shared<ReadVersion::Registry>();
};

}  // namespace hf3fs::blobdir
