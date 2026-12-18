#pragma once

#include <cstddef>
#include <string_view>

#include "GcWorkerTypes.h"
#include "common/utils/RobinHoodUtils.h"

namespace hf3fs::gc_worker::server {

/// Non-owning index used only while merging replica metadata. Indexed entries
/// must stay at the same addresses, and their physical table/key must not change
/// until the index is destroyed. Other metadata may be updated through find().
class GcBlobIndex {
 public:
  struct Lookup {
    std::string_view table;
    std::string_view key;
  };

  explicit GcBlobIndex(size_t expectedSize) { entries_.reserve(expectedSize); }

  void insert(BlobEntry *entry) {
    auto [it, inserted] = entries_.insert(entry);
    if (!inserted && *it != entry) {
      // Keep the last entry for a duplicate physical key, as the old index did.
      entries_.erase(it);
      entries_.insert(entry);
    }
  }

  BlobEntry *find(Lookup key) const {
    auto it = entries_.find(key);
    return it == entries_.end() ? nullptr : *it;
  }

  size_t size() const { return entries_.size(); }

 private:
  static Lookup lookup(const BlobEntry *entry) { return {entry->physicalTable, entry->blobKey.key}; }

  struct Hash {
    using is_transparent = void;

    size_t operator()(Lookup key) const { return robinhoodCombineHash(key.table, key.key); }
    size_t operator()(const BlobEntry *entry) const { return (*this)(lookup(entry)); }
  };

  struct Equal {
    using is_transparent = void;

    bool operator()(Lookup lhs, Lookup rhs) const { return lhs.table == rhs.table && lhs.key == rhs.key; }
    bool operator()(const BlobEntry *lhs, const BlobEntry *rhs) const { return (*this)(lookup(lhs), lookup(rhs)); }
    bool operator()(const BlobEntry *lhs, Lookup rhs) const { return (*this)(lookup(lhs), rhs); }
    bool operator()(Lookup lhs, const BlobEntry *rhs) const { return (*this)(lhs, lookup(rhs)); }
  };

  // Only an entry pointer is stored per bucket; table and key bytes stay in the
  // blob list. At large blob counts, 90% occupancy avoids doubling 2^25 buckets.
  robin_hood::unordered_flat_set<BlobEntry *, Hash, Equal, 90> entries_;
};

}  // namespace hf3fs::gc_worker::server
