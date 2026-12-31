#pragma once

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <folly/Synchronized.h>
#include <folly/concurrency/ConcurrentHashMap.h>
#include <folly/hash/Hash.h>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "client/kvcache/lib/KvCacheLib.h"
#include "common/utils/CPUExecutorGroup.h"

namespace hf3fs::kvcache::lib {

// ============================================================================
// NumaBuffer — move-only buffer (malloc/free)
// ============================================================================

class NumaBuffer {
 public:
  NumaBuffer() = default;

  static NumaBuffer alloc(size_t sz, int /*numa_node*/) {
    NumaBuffer buf;
    buf.size_ = sz;
    if (sz > 0) {
      buf.ptr_ = static_cast<uint8_t *>(std::malloc(sz));
    }
    return buf;
  }

  ~NumaBuffer() { release(); }

  NumaBuffer(NumaBuffer &&o) noexcept
      : ptr_(o.ptr_),
        size_(o.size_) {
    o.ptr_ = nullptr;
    o.size_ = 0;
  }

  NumaBuffer &operator=(NumaBuffer &&o) noexcept {
    if (this != &o) {
      release();
      ptr_ = o.ptr_;
      size_ = o.size_;
      o.ptr_ = nullptr;
      o.size_ = 0;
    }
    return *this;
  }

  NumaBuffer(const NumaBuffer &) = delete;
  NumaBuffer &operator=(const NumaBuffer &) = delete;

  const uint8_t *data() const { return ptr_; }
  uint8_t *data() { return ptr_; }
  size_t size() const { return size_; }

 private:
  void release() {
    if (ptr_) {
      std::free(ptr_);
      ptr_ = nullptr;
      size_ = 0;
    }
  }

  uint8_t *ptr_ = nullptr;
  size_t size_ = 0;
};

// ============================================================================
// KvCacheLibInMemoryClient
// ============================================================================

class KvCacheLibInMemoryClient final : public KvCacheLibClient,
                                       public std::enable_shared_from_this<KvCacheLibInMemoryClient> {
 public:
  /// GROUP_WAITING_8 requires a positive multiple of 8 threads. Use complete groups that fit
  /// within the available CPUs, with at least one group. hardware_concurrency() may return 0.
  static constexpr uint32_t copyPoolThreadCount(uint32_t hardwareConcurrency) {
    constexpr uint32_t kGroupSize = 8;
    return std::max(kGroupSize, hardwareConcurrency / kGroupSize * kGroupSize);
  }

  explicit KvCacheLibInMemoryClient(int /*numaNodeCount*/)
      : copyPool_(copyPoolThreadCount(std::thread::hardware_concurrency()),
                  "InMemCopy",
                  CPUExecutorGroup::ExecutorStrategy::GROUP_WAITING_8) {}

  ~KvCacheLibInMemoryClient() override = default;

  /// Any table can be opened; tables of the same name share their data.
  Result<std::shared_ptr<KvCacheLibTable>> open_table(const std::string &name) override;

  std::string app_config() const override { return {}; }

  void shutdown() override;

  // ---- IO operations of the tables (operate on the in-memory store of one table) ----

  std::vector<Result<ReadResponse>> check(const std::string &table, const BlobKey *keys, size_t count);
  std::vector<Result<ReadResponse>> read(const std::string &table,
                                         ReadRequest *reqs,
                                         size_t count,
                                         const ReadOptions &options);
  std::vector<Status> write(const std::string &table, WriteRequest *reqs, size_t count);
  std::vector<Status> remove(const std::string &table, const BlobKey *keys, size_t count);

 private:
  CPUExecutorGroup copyPool_;
  // Set by shutdown(), like the real client.
  std::atomic<bool> stopped_{false};

  struct StoredBlob {
    NumaBuffer data;
    BlobMeta meta;
  };

  struct SmallBytesKeyHash {
    size_t operator()(const SmallBytesKey &key) const {
      return folly::hasher<std::string_view>{}(
          std::string_view(reinterpret_cast<const char *>(key.data()), key.size()));
    }
  };

  struct BlobKeyHash {
    size_t operator()(const BlobKey &key) const {
      return folly::hash::hash_combine(SmallBytesKeyHash{}(key.key), SmallBytesKeyHash{}(key.root), key.depth);
    }
  };

  struct BlobKeyEqual {
    bool operator()(const BlobKey &lhs, const BlobKey &rhs) const {
      return lhs.depth == rhs.depth && lhs.key == rhs.key && lhs.root == rhs.root;
    }
  };

  using StoreMapType = folly::ConcurrentHashMap<BlobKey, StoredBlob, BlobKeyHash, BlobKeyEqual>;

  /// The store of a table, created on first use.
  std::shared_ptr<StoreMapType> storeOf(const std::string &table);

  folly::Synchronized<std::map<std::string, std::shared_ptr<StoreMapType>>> stores_;
};

}  // namespace hf3fs::kvcache::lib
