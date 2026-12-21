#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

// Relative includes, so the headers also work side by side in the release's flat include/.
#include "KvCacheExport.h"
#include "SmallBytesKey.h"

namespace hf3fs::kvcache::lib {

/// Initialize the program once.
HF3FS_KVCACHE_API void init();

// ---- Blob Key ----
struct BlobKey {
  /// For kvcache, this is a variable-length key (16B inline, heap for larger).
  SmallBytesKey key;
  /// 1. For block, it should have the parent, and if it's the root block, just leave
  ///    it empty.
  /// 2. For state, we don't keep any parent state.
  ///
  /// If exists, it would generally a 16B hashing.
  SmallBytesKey root;
  /// This depth is computed and set by engine.
  ///
  /// Currently, depth is necessary both for read and write.
  /// (root, depth) would be used to decide the chain of the key.
  uint32_t depth = 0;
};

// ---- Blob Meta ----
struct BlobMeta {
  uint64_t createTime = 0;
  std::optional<std::string> parentKey;
  /// User-defined attributes as a flat list of (key, value) pairs with UNIQUE keys (guaranteed by
  /// the writer — kvcache stores them as-is, it never deduplicates). Kept as a plain vector so the
  /// caller can scan a blob's tags directly and so it can be moved out of the response without any
  /// copying. Callers that need map-like lookup over a few known keys should do a single linear
  /// scan; the tag set is small by design.
  std::vector<std::pair<std::string, std::string>> userAttrs;

  BlobMeta copyWithoutAttrs() const {
    return BlobMeta{
        .createTime = createTime,
        .parentKey = parentKey,
    };
  }
};

/// Opaque registered buffer. Use register_io_buf() for host memory or register_cuda_buf()
/// for NVIDIA device memory. All sub_slice() handles retain the underlying registration.
struct IoBufHandle;

// ---- NUMA Configuration ----
struct NumaConfig {
  /// Per-NUMA-node CPU core lists, indexed by physical NUMA node ID.
  /// e.g. numa_cpu_cores[0] = {0,1,...,23}, numa_cpu_cores[1] = {24,...,47}.
  /// When `bind_cpu_cores` is true (default false, cold config) and at least one node lists explicit CPU cores,
  /// non-empty slots pin KvNuma executor threads to those cores, while empty slots act as inactive placeholders
  /// (no threads spawned, skipped by round-robin ops, rejected if targeted by a buffered request), preserving
  /// physical NUMA node indexing (e.g. [node0_cores, {}, node2_cores, {}]).
  /// When `bind_cpu_cores` is false or all entries are empty, all nodes fall back to numa_run_on_node(i).
  std::vector<std::vector<int>> numa_cpu_cores;
};

// ---- Runtime config from mgmtd ----
/// Type of the runtime config that createFromMgmtd() takes from mgmtd, and of its client session. Each application
/// has its own type, so configs, versions and sessions (`list-clients`) are kept apart.
enum class RuntimeConfigType : uint8_t {
  KVCACHE,
  VECACHE,
};

// ---- Read Mode & Options ----
/// Cache access-tracking mode for read().
enum class ReadMode : uint8_t {
  /// Normal online cache read: updates blob access timestamp and access count.
  NORMAL = 0,
  /// Read data without updating blob access timestamp or access count (e.g. offline data generation).
  WITHOUT_TOUCH = 1,
};

struct ReadOptions {
  /// Timeout in microseconds. 0 means no timeout (use default).
  uint64_t timeout_us = 0;
  /// Cache access-tracking mode for this read batch.
  ReadMode mode = ReadMode::NORMAL;

  static constexpr ReadOptions withTimeout(uint64_t timeout_us) {
    return ReadOptions{.timeout_us = timeout_us, .mode = ReadMode::NORMAL};
  }
  static constexpr ReadOptions withoutTouch(uint64_t timeout_us) {
    return ReadOptions{.timeout_us = timeout_us, .mode = ReadMode::WITHOUT_TOUCH};
  }
};

// ---- Read Request / Response ----
struct ReadRequest {
  BlobKey key;
  /// Data buffer. May be nullptr when reading a zero-length blob (which has no data to read into);
  /// required otherwise (a null buf for a non-empty blob gets kInvalidArg).
  /// NUMA mode: a request without a buffer carries no NUMA affinity — it is exempt from the batch
  /// NUMA validation, and a batch consisting only of such requests runs on a round-robin executor.
  std::shared_ptr<IoBufHandle> buf;
  /// Data length in bytes. The RDMA implementation ignores it (the actual length comes from the
  /// blob's MetaChunk); the in-memory implementation uses it as the copy upper bound, so callers
  /// should still set it to the number of bytes they expect to read.
  /// For EC(k,m), host buffers require ceil(length/k)*(k+m) bytes. CUDA slices need only length.
  uint64_t dataLength = 0;
};

struct ReadResponse {
  BlobMeta meta;
  uint64_t dataLength = 0;
};

// ---- Write Request ----
struct WriteRequest {
  BlobKey key;
  /// Data buffer. May be nullptr when dataLength == 0 — a zero-length blob is stored as MetaChunk
  /// only (no data chunk); required otherwise (a null buf with dataLength > 0 gets kInvalidArg).
  /// NUMA mode: a request without a buffer carries no NUMA affinity — it is exempt from the batch
  /// NUMA validation, and a batch consisting only of such requests runs on a round-robin executor.
  std::shared_ptr<IoBufHandle> buf;
  /// Actual data length in bytes. 0 writes a zero-length blob (metadata only, no data chunk).
  /// For EC(k,m), host buffers require ceil(length/k)*(k+m) bytes. CUDA slices need only length.
  uint64_t dataLength = 0;
  std::optional<BlobKey> parentKey;
  /// User-defined attributes as a flat list of (key, value) pairs with UNIQUE keys. The caller
  /// guarantees uniqueness — the list is stored and copied as-is, never validated or deduplicated.
  /// write() only COPIES this list into the internal request (it does not take ownership or move it
  /// out), so the same WriteRequest — including its tags — can be reused or retried after a failed
  /// write().
  std::vector<std::pair<std::string, std::string>> userAttrs;
};

struct Status {
  static Status ok() { return Status{}; }
  bool isOK() const { return code_ == 0; }
  bool hasError() const { return code_ != 0; }
  int32_t code() const { return code_; }
  std::string describe() const { return message; }

  /// For uniform use with ASSERT_OK / ASSERT_ERROR macros (same interface as Result<T>).
  explicit operator bool() const { return isOK(); }
  const Status &error() const { return *this; }

  int32_t code_ = 0;
  std::string message;
};

HF3FS_KVCACHE_API std::string describeErrorCode(int32_t code);

// ---- Result<T> ----
// A lightweight Result type for the public API, avoiding dependency on internal Result.h.
// For void-returning operations (write/remove), Status is used directly.
template <typename T>
class Result {
 public:
  /* implicit */ Result(T value)
      : value_(std::move(value)) {}
  /* implicit */ Result(Status error)
      : error_(std::move(error)) {}

  bool hasValue() const { return value_.has_value(); }
  bool hasError() const { return !value_.has_value(); }

  T &value() { return *value_; }
  const T &value() const { return *value_; }

  Status &error() { return error_; }
  const Status &error() const { return error_; }

  explicit operator bool() const { return hasValue(); }

  T &operator*() { return *value_; }
  const T &operator*() const { return *value_; }
  T *operator->() { return &*value_; }
  const T *operator->() const { return &*value_; }

 private:
  std::optional<T> value_;
  Status error_;
};

class KvCacheLibTable;

// ---- Main Client (abstract interface) ----
class HF3FS_KVCACHE_API KvCacheLibClient {
 public:
  virtual ~KvCacheLibClient() = default;

  // ---- Buffer management methods, should be called after create ----

  /// Registering user's buffer to a rdma buffer
  ///
  /// Note: this requires the IBManager to be initialized before this function is called.
  /// NOTE: Takes raw pointer + size instead of std::span for ABI stability (see IO operations note).
  /// @param numa_node  NUMA node the buffer is allocated on (-1 if unspecified).
  std::shared_ptr<IoBufHandle> register_io_buf(uint8_t *data, size_t size, int numa_node) const;
  /// Register a host-page aligned NVIDIA device pool in its current CUDA context.
  /// The caller owns the allocation and context until the last slice is released.
  /// Finish producer work before write(); enqueue consumers only after a successful read().
  /// NUMA selects the CPU executor, not the HCA. Unsupported builds return an error.
  Result<std::shared_ptr<IoBufHandle>> register_cuda_buf(void *device_ptr, size_t size, int numa_node = -1) const;
  /// Returns nullptr if the requested range is outside this view.
  std::shared_ptr<IoBufHandle> sub_slice(const IoBufHandle &handle, uint64_t offset, uint64_t length) const;

  // ---- Factory methods ----

  /// Create a real client whose runtime config is managed by mgmtd (blocking).
  ///
  /// The local launcher file (see KvCacheLauncherConfig) holds what is needed to reach mgmtd and is read once.
  /// The `configType` config published in mgmtd (see KvCacheRuntimeConfig) is fetched by bootstrap clients built
  /// from the launcher file and applied before the long-lived clients are created from it; later versions arrive
  /// through client session renewals and are applied as hot updates, including its [client] and [mgmtd].
  /// Fails if no valid config is published.
  ///
  /// Internally initializes the full infrastructure stack in order:
  ///   1. Load the launcher config, init logging
  ///   2. Start IBManager (RDMA device setup)
  ///   3. Start Monitor (optional, non-fatal if fails)
  ///   4. Bootstrap net::Client and MgmtdClient from the launcher config: fetch universal tags and the runtime
  ///      config, then stop them
  ///   5. Start net::Client and MgmtdClient from the runtime config (routing info, client session)
  ///   6. Start KvCacheClient (creates StorageClientTxn, registers routing listener)
  ///   7. Create NUMA executors if requested
  ///
  /// All components are owned by the returned client (and kept alive by its tables), and torn down in reverse
  /// order on shutdown().
  ///
  /// @param launcherPath  Path to the launcher TOML file.
  /// @param configType    Runtime config to use, also the type of the client session.
  /// @param numaConfig    Per-NUMA executors; when `bind_cpu_cores` is true (default false, cold config) and at least
  ///                      one node lists CPU cores, non-empty slots bind to those cores and empty slots are inactive
  ///                      placeholders; otherwise all nodes fall back to numa_run_on_node(). std::nullopt for none.
  static Result<std::shared_ptr<KvCacheLibClient>> createFromMgmtd(const std::string &launcherPath,
                                                                   RuntimeConfigType configType,
                                                                   const std::optional<NumaConfig> &numaConfig);

  /// Create a real client from one local TOML config file (blocking).
  ///
  /// Deprecated, for debugging only: use createFromMgmtd(). The file is polled for hot updates, and the client
  /// session is a CLIENT one, so mgmtd neither delivers its config nor shows this instance's config version.
  /// @param configPath  Path to TOML config file (see KvCacheLibConfig.h for schema).
  /// @param numaConfig  See createFromMgmtd().
  [[deprecated("For debugging only, use createFromMgmtd()")]] static Result<std::shared_ptr<KvCacheLibClient>> create(
      const std::string &configPath,
      const std::optional<NumaConfig> &numaConfig);

  /// Create an in-memory client for testing. No IB/net/mgmtd needed; tables of any name can be opened.
  /// @param numaNodeCount  Number of NUMA nodes to simulate.
  static std::shared_ptr<KvCacheLibClient> createInMemory(int numaNodeCount);

  // ---- Tables and config ----

  /// Open a table for IO; a client may have any number of tables. Fails if the table is not in the current table
  /// configs (kvcache.table_configs).
  virtual Result<std::shared_ptr<KvCacheLibTable>> open_table(const std::string &name) = 0;

  /// The top-level [app] table of the runtime config in effect, as TOML with its keys at the top level
  /// (`[app.server]` becomes `[server]`); any structure is allowed. KvCacheLib does not interpret it: the
  /// application parses and validates it. A published version is applied as a whole, so [app] changes only
  /// together with the rest of the config and cannot be updated on its own; callers poll it and compare parsed values
  /// (the text is re-serialized, so it carries no formatting or comments). [app] follows the config the version's
  /// validation accepted; KvCacheClient may still keep its previous table snapshot (see README), so a table named in
  /// [app] may not open yet. Empty if the config has no [app], and for clients from create() or createInMemory().
  /// Thread-safe.
  virtual std::string app_config() const = 0;

  /// Shutdown and release all resources (also called by destructor). Must not run concurrently with registration or IO
  /// of its tables; IO started afterwards fails with kNotInitialized. Tears down in reverse order: KvCacheClient ->
  /// MgmtdClient -> net::Client -> IBManager -> Monitor.
  virtual void shutdown() = 0;
};

// ---- Table (abstract interface) ----
/// IO on one table, from KvCacheLibClient::open_table(). Holds only the client and the name, so it follows hot
/// updates of the table configs. Thread-safe.
class HF3FS_KVCACHE_API KvCacheLibTable {
 public:
  virtual ~KvCacheLibTable() = default;

  virtual const std::string &name() const = 0;

  // ---- IO operations ----
  // Virtual methods take (pointer, count) instead of std::span for shared-library ABI stability.

  /// Check blob metadata without reading data (blocking).
  /// @param timeout_us  Timeout in microseconds. 0 means no timeout (use default).
  ///
  /// Note: not found will return ChunkNotFound status.
  virtual std::vector<Result<ReadResponse>> check(const BlobKey *keys, size_t count, uint64_t timeout_us) = 0;

  /// Batch read (blocking). ReadRequest::buf must be set unless the blob is zero-length;
  /// ReadRequest::dataLength is ignored by the RDMA implementation and used as the copy upper
  /// bound by the in-memory one (see ReadRequest).
  /// @param options  Per-call execution options (timeout and ReadMode).
  ///
  /// Note: not found will return ChunkNotFound status.
  virtual std::vector<Result<ReadResponse>> read(ReadRequest *reqs, size_t count, const ReadOptions &options) = 0;

  /// Batch write (blocking).
  /// @param timeout_us  Timeout in microseconds. 0 means no timeout (use default).
  virtual std::vector<Status> write(WriteRequest *reqs, size_t count, uint64_t timeout_us) = 0;

  /// Batch remove (blocking).
  /// @param timeout_us  Timeout in microseconds. 0 means no timeout (use default).
  virtual std::vector<Status> remove(const BlobKey *keys, size_t count, uint64_t timeout_us) = 0;

  std::vector<Result<ReadResponse>> check(std::span<const BlobKey> keys, uint64_t timeout_us) {
    return check(keys.data(), keys.size(), timeout_us);
  }
  std::vector<Result<ReadResponse>> read(std::span<ReadRequest> reqs, const ReadOptions &options) {
    return read(reqs.data(), reqs.size(), options);
  }
  std::vector<Status> write(std::span<WriteRequest> reqs, uint64_t timeout_us) {
    return write(reqs.data(), reqs.size(), timeout_us);
  }
  std::vector<Status> remove(std::span<const BlobKey> keys, uint64_t timeout_us) {
    return remove(keys.data(), keys.size(), timeout_us);
  }
};

}  // namespace hf3fs::kvcache::lib
