#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

#include "fbs/meta/Schema.h"
#include "fbs/meta/ValueCache.h"

namespace hf3fs::meta::client {

// Client-side copies for conditional stat requests: inodes exactly as a Meta
// server returned them, and single-name lookups, each with the version that
// labeled the reply. Copies never answer a call by themselves; every stat
// still asks a server, which answers "not modified" for a copy that is still
// current. Correctness therefore never depends on invalidating this cache, and
// it may be shared by all users of a client: the server checks the caller.
//
// Copies are kept serialized in the ValueCache Meta also uses: one contiguous
// value per copy, decoded only when the server confirms it. Inodes are stored
// raw, before any client-side adjustment (such as lazy EOF resolution),
// because "not modified" refers to the server's value; their ids are the keys.
class StatVersionCache {
 public:
  // 0 bytes disables the cache; shards is rounded up to a power of two.
  StatVersionCache(size_t capacityBytes, size_t shards, ValueCache::Eviction eviction = ValueCache::Eviction::LRU);
  void setS3Fifo(const ValueCache::S3FifoOptions &options) { values_.setS3Fifo(options); }

  bool enabled() const { return enabled_; }

  // The copy of an inode; decode it only once the server says it is current.
  ValueCache::Handle inode(InodeId id);
  static Result<Inode> decode(InodeId id, const ValueCache::Entry &copy);
  // Keeps the newer of two copies of one inode. An unlabeled reply (version
  // 0: an older Meta, or one not validating copies) drops the copy instead,
  // which the reply has superseded.
  void putInode(const Inode &inode, uint64_t version);
  // Drops a copy whose inode is gone; it could never be current again.
  void eraseInode(InodeId id);

  struct Entry {
    InodeId id;
    uint64_t version = 0;
  };
  std::optional<Entry> entry(InodeId parent, std::string_view name);
  // As putInode(), for a single-name lookup.
  void putEntry(InodeId parent, std::string_view name, InodeId id, uint64_t version);
  void eraseEntry(InodeId parent, std::string_view name);

  // Drops up to maxCopies copies in eviction order; returns how many.
  size_t release(size_t maxCopies) { return values_.evict(maxCopies); }

 private:
  const bool enabled_;
  ValueCache values_;
};

}  // namespace hf3fs::meta::client
