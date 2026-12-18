#pragma once

#include <fmt/format.h>
#include <fmt/ranges.h>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "GcWorkerConfig.h"
#include "GcWorkerTypes.h"
#include "client/kvcache/KvCacheKey.h"

namespace hf3fs::gc_worker::server {

// ---------------------------------------------------------------------------
// Eviction rule abstraction
// ---------------------------------------------------------------------------

/// Interface for an eviction rule.  Rules are evaluated in unison:
/// a blob is retained only if ALL rules accept it, evicted if ANY rule rejects it.
class IGcRule {
 public:
  virtual ~IGcRule() = default;
  /// Returns false if a matching rule rejects the blob (e.g. expired or over budget).
  /// Returns true if the blob satisfies the rule OR the rule does not apply to it.
  virtual bool canRetain(const BlobEntry &entry) const = 0;
  /// Deduct the blob's size from this rule's budget (if applicable).
  virtual void applyRetain(const BlobEntry &entry) = 0;
  /// Human-readable label for logging (e.g. "table:[t1,t2]" or "root:abc").
  virtual std::string label() const = 0;
  virtual uint64_t budget() const = 0;
  virtual uint64_t remaining() const = 0;
};

/// Capacity budget and optional STATE idle-time limit scoped to table/user types.
class TableRule : public IGcRule {
 public:
  TableRule(robin_hood::unordered_set<std::string> tables,
            uint64_t budget,
            UserType filterUserType,
            Duration stateMaxIdleTime,
            UtcTime now,
            Duration secondaryTsValidDuration,
            bool matchUndefinedTables = false)
      : tables_(std::move(tables)),
        budget_(budget),
        remaining_(budget),
        filterUserType_(filterUserType),
        matchUndefinedTables_(matchUndefinedTables),
        stateAccessCutoff_(stateMaxIdleTime > 0_s ? std::optional(now - stateMaxIdleTime) : std::nullopt),
        now_(now),
        secondaryTsValidDuration_(secondaryTsValidDuration) {}

  bool canRetain(const BlobEntry &entry) const override {
    if (!matchesTable(entry)) return true;
    if (!userTypeMatchs(entry.userType)) return true;
    // Include valid secondary accesses using the same logic as GC ordering,
    // without applying eviction age boosts. Expiry is independent of capacity.
    if (stateAccessCutoff_ && entry.blobType == BlobType::STATE &&
        latestAccessTime(entry.accessTimestamp, now_, secondaryTsValidDuration_) < *stateAccessCutoff_) {
      return false;
    }
    return remaining_ >= entry.size;
  }

  void applyRetain(const BlobEntry &entry) override {
    if (matchesTable(entry) && userTypeMatchs(entry.userType)) {
      remaining_ -= entry.size;
    }
  }

  std::string label() const override {
    return fmt::format("table:[{}]{}", fmt::join(tables_, ","), matchUndefinedTables_ ? "+undefined" : "");
  }
  uint64_t budget() const override { return budget_; }
  uint64_t remaining() const override { return remaining_; }

 protected:
  // Explicit names match effective tables; undefined status comes from the physical table.
  bool matchesTable(const BlobEntry &entry) const {
    return tables_.count(entry.table) > 0 || (matchUndefinedTables_ && entry.isUndefinedTable);
  }

  // Check if the user type matches the filter of this rule.
  bool userTypeMatchs(UserType userType) const {
    switch (filterUserType_) {
      case UserType::ANY:
      case UserType::UNKNOWN:
        return true;
      case UserType::WEB:
        return userType == UserType::WEB;
      case UserType::API:
        return userType == UserType::API;
      default:
        return true;
    }
  }

 private:
  robin_hood::unordered_set<std::string> tables_;
  uint64_t budget_;
  uint64_t remaining_;
  UserType filterUserType_;
  bool matchUndefinedTables_;
  std::optional<UtcTime> stateAccessCutoff_;
  UtcTime now_;
  Duration secondaryTsValidDuration_;
};

/// Capacity-budget rule scoped to a single root key.
class RootRule : public IGcRule {
 public:
  RootRule(std::string root, uint64_t budget)
      : root_(std::move(root)),
        budget_(budget),
        remaining_(budget) {}

  bool canRetain(const BlobEntry &entry) const override {
    if (entry.blobKey.root != root_) return true;
    return remaining_ >= entry.size;
  }

  void applyRetain(const BlobEntry &entry) override {
    if (entry.blobKey.root == root_) {
      remaining_ -= entry.size;
    }
  }

  std::string label() const override { return fmt::format("root:{}", kvcache::displayKey(root_)); }
  uint64_t budget() const override { return budget_; }
  uint64_t remaining() const override { return remaining_; }

 private:
  std::string root_;
  uint64_t budget_;
  uint64_t remaining_;
};

class PriorityCalculator {
 public:
  PriorityCalculator(robin_hood::unordered_set<std::string> tables, std::vector<ReuseRuleConfig> configs)
      : tables_(std::move(tables)) {
    for (auto &config : configs) {
      rules_.push_back(ReuseRule{
          .user_type = config.user_type(),
          .blob_type = config.blob_type(),
          .evict_age_lower_bound = config.evict_age_lower_bound().asSec().count(),
          .depth_lower_bound = config.depth_lower_bound(),
          .access_count = config.access_count(),
      });
    }
  }

  struct ReuseRule {
    UserType user_type;
    BlobType blob_type;
    int64_t evict_age_lower_bound;
    uint64_t depth_lower_bound;
    uint64_t access_count;
  };

  uint32_t calculate(const BlobEntry &entry) const {
    if (!tables_.count(entry.table)) {
      return UINT32_MAX;
    }
    for (auto &rule : rules_) {
      if (entry.userType != UserType::UNKNOWN && rule.user_type != UserType::ANY &&
          !(rule.user_type == entry.userType)) {
        continue;
      }
      if (entry.blobType != BlobType::UNKNOWN && rule.blob_type != BlobType::ANY &&
          !(rule.blob_type == entry.blobType)) {
        continue;
      }
      if (!(entry.accessCount == rule.access_count && entry.evictAge >= rule.evict_age_lower_bound &&
            entry.depth >= rule.depth_lower_bound)) {
        continue;
      }
      return entry.accessCount;  // evicted first
    }
    return UINT32_MAX;
  }

  std::string label() const { return fmt::format("filter_never_reuse:[{}]", fmt::join(tables_, ",")); }

 private:
  robin_hood::unordered_set<std::string> tables_;
  std::vector<ReuseRule> rules_;
};

}  // namespace hf3fs::gc_worker::server
