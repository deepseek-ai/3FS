#pragma once

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <folly/IPAddress.h>
#include <folly/Synchronized.h>
#include <folly/logging/xlog.h>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "common/utils/ConfigBase.h"
#include "common/utils/Duration.h"
#include "common/utils/Toml.hpp"

namespace hf3fs::meta::server {

struct RootAccessConfig : ConfigBase<RootAccessConfig> {
  CONFIG_HOT_UPDATED_ITEM(enable, std::vector<std::string>{"recursive_rm"}, [](const auto &operations) {
    return std::all_of(operations.begin(), operations.end(), [](const auto &op) {
      return op == "rm" || op == "recursive_rm";
    });
  });
  CONFIG_HOT_UPDATED_ITEM(allow_ips, std::vector<std::string>{}, validIps);
  // Union loopback and the Meta servers' own service addresses into the
  // whitelist. Refreshed with reload_interval; no manual IP list needed.
  CONFIG_HOT_UPDATED_ITEM(allow_meta_ips, true);
  // Optional TOML file holding an `allow_ips` array, unioned with allow_ips. The
  // path and reload period are fixed at startup; only the file contents reload.
  CONFIG_ITEM(allow_ips_file, std::string{});
  CONFIG_ITEM(reload_interval, 30_s, [](Duration value) { return value >= 1_ms; });

 public:
  static bool validIps(const std::vector<std::string> &ips) {
    try {
      for (const auto &ip : ips) {
        auto network = folly::IPAddress::createNetwork(ip);
        if (!network.first.isV4()) return false;
      }
      return true;
    } catch (const std::exception &) {
      return false;
    }
  }

  // Register before initialization, then invoke under the same lock as updates.
  // This prevents initialization from overwriting a newer callback snapshot.
  std::unique_ptr<ConfigCallbackGuard> addCallbackAndInvoke(auto &&callback) const {
    auto guard = addCallbackGuard(std::forward<decltype(callback)>(callback));
    auto lock = std::unique_lock(mutex_);
    guard->callCallback();
    return guard;
  }
};

class RootAccessPolicy {
 public:
  struct Snapshot {
    Snapshot(const std::vector<std::string> &operations,
             const std::vector<std::string> &inlineIps,
             const std::vector<std::string> &fileIps,
             const std::vector<std::string> &metaIps) {
      for (const auto &operation : operations) {
        remove |= operation == "rm";
        recursiveRemove |= operation == "recursive_rm";
      }
      auto add = [this](const std::vector<std::string> &ips) {
        for (const auto &entry : ips) {
          networks.push_back(folly::IPAddress::createNetwork(entry));
        }
      };
      add(inlineIps);
      add(fileIps);
      add(metaIps);
    }

    // rm includes recursive removal and move-to-trash.
    bool enabled(bool recursive) const { return remove || (recursive && recursiveRemove); }

    bool allows(std::string_view peer) const {
      try {
        folly::IPAddress ip{std::string(peer)};
        if (!ip.isV4() || ip.isZero()) return false;
        for (const auto &[network, mask] : networks) {
          if (ip.inSubnet(network, mask)) return true;
        }
      } catch (const std::exception &) {
        // Missing / malformed peer addresses fail closed.
      }
      return false;
    }

   private:
    bool remove = false;
    bool recursiveRemove = false;
    std::vector<std::pair<folly::IPAddress, uint8_t>> networks;
  };

  using MetaIpsProvider = std::function<std::vector<std::string>()>;

  explicit RootAccessPolicy(const RootAccessConfig &config, MetaIpsProvider metaIps = {})
      : file_(config.allow_ips_file()),
        reloadInterval_(config.reload_interval()),
        metaIpsProvider_(std::move(metaIps)),
        guard_(config.addCallbackAndInvoke([this, &config] {
          // Runs under the config tree lock: only copy inline values and publish.
          std::lock_guard lock(mutex_);
          operations_ = config.enable();
          inlineIps_ = config.allow_ips();
          const bool allowMetaIps = config.allow_meta_ips();
          if (!allowMetaIps) {
            metaIps_.clear();  // Disabling takes effect immediately.
          } else if (!allowMetaIps_) {
            reloadNow_ = true;  // Re-enabling refreshes without waiting a full interval.
            wakeup_.notify_all();
          }
          allowMetaIps_ = allowMetaIps;
          publish();
        })) {}

  ~RootAccessPolicy() {
    {
      std::lock_guard lock(mutex_);
      stopping_ = true;
    }
    wakeup_.notify_all();
    if (worker_.joinable()) worker_.join();
  }

  RootAccessPolicy(const RootAccessPolicy &) = delete;
  RootAccessPolicy &operator=(const RootAccessPolicy &) = delete;

  // Called once before exposing the RPC service. A configured file must load
  // successfully, even if the policy is currently disabled.
  Result<Void> start() {
    if (worker_.joinable()) {
      return makeError(StatusCode::kInvalidArg, "Root access whitelist reload already started");
    }
    if (file_.empty() && !metaIpsProvider_) return Void{};
    RETURN_ON_ERROR(reload());
    worker_ = std::thread([this] {
      std::unique_lock lock(mutex_);
      while (true) {
        wakeup_.wait_for(lock, reloadInterval_, [this] { return stopping_ || reloadNow_; });
        if (stopping_) break;
        reloadNow_ = false;
        lock.unlock();
        auto result = reload();
        if (!result) {
          XLOGF_EVERY_MS(ERR,
                         60000,
                         "Root access whitelist reload failed, keeping the last loaded list: {}",
                         result.error());
        }
        lock.lock();
      }
    });
    return Void{};
  }

  // Reads allow_ips_file and refreshes the Meta IPs, publishing if either
  // changed. A file failure keeps the last loaded file list but still refreshes
  // the Meta IPs. The path is fixed at startup, so the file IO needs no lock.
  // Called by start() and then only by the reload thread.
  Result<Void> reload() {
    std::vector<std::string> fileIps;
    auto fileResult = file_.empty() ? Result<Void>(Void{}) : loadFile(file_, fileIps);
    auto metaIps = metaIpsProvider_ ? metaIpsProvider_() : std::vector<std::string>{};
    std::lock_guard lock(mutex_);
    bool changed = false;
    if (fileResult && fileIps != fileIps_) {
      fileIps_ = std::move(fileIps);
      changed = true;
    }
    if (!allowMetaIps_) metaIps.clear();
    if (metaIps != metaIps_) {
      metaIps_ = std::move(metaIps);
      changed = true;
    }
    if (changed) {
      publish();
      XLOGF(INFO, "Root access whitelist reloaded: file {} entries, meta {} entries", fileIps_.size(), metaIps_.size());
    }
    return fileResult;
  }

  std::shared_ptr<const Snapshot> snapshot() const { return *snapshot_.rlock(); }

 private:
  static Result<Void> loadFile(const std::string &file, std::vector<std::string> &ips) {
    try {
      auto table = toml::parse_file(file);
      // The file only carries the whitelist; reject typos such as `allow_ip`.
      for (const auto &entry : table) {
        if (entry.first.str() != "allow_ips") {
          return makeError(StatusCode::kInvalidConfig,
                           fmt::format("Root access whitelist: unknown key '{}' in {}", entry.first.str(), file));
        }
      }
      auto *array = table["allow_ips"].as_array();
      if (!array) {
        return makeError(StatusCode::kInvalidConfig, "Root access whitelist: allow_ips must be an array in " + file);
      }
      for (const auto &entry : *array) {
        auto value = entry.value<std::string>();
        if (!value) {
          return makeError(StatusCode::kInvalidConfig,
                           "Root access whitelist: allow_ips entries must be strings in " + file);
        }
        ips.push_back(*value);
      }
      if (!RootAccessConfig::validIps(ips)) {
        return makeError(StatusCode::kInvalidConfig, "Root access whitelist: invalid IPv4/CIDR in " + file);
      }
      return Void{};
    } catch (const std::exception &e) {
      return makeError(StatusCode::kInvalidConfig,
                       fmt::format("Root access whitelist: parse {} failed: {}", file, e.what()));
    }
  }

  void publish() { *snapshot_.wlock() = std::make_shared<const Snapshot>(operations_, inlineIps_, fileIps_, metaIps_); }

  const std::string file_;
  const Duration reloadInterval_;
  const MetaIpsProvider metaIpsProvider_;
  std::mutex mutex_;
  std::condition_variable wakeup_;
  bool stopping_ = false;
  bool allowMetaIps_ = true;
  bool reloadNow_ = false;
  std::thread worker_;
  std::vector<std::string> operations_;
  std::vector<std::string> inlineIps_;
  std::vector<std::string> fileIps_;
  std::vector<std::string> metaIps_;
  folly::Synchronized<std::shared_ptr<const Snapshot>> snapshot_;
  // Declared last: destroyed first, unregistering the callback before the state above.
  std::unique_ptr<ConfigCallbackGuard> guard_;
};

}  // namespace hf3fs::meta::server
