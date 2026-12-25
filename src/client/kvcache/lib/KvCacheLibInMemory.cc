#include "client/kvcache/lib/KvCacheLibInMemory.h"

#include <algorithm>
#include <chrono>
#include <folly/futures/Future.h>

#include "client/kvcache/lib/IoBufHandle.h"
#include "common/utils/StatusCode.h"

// #include "fmt/core.h"
// #include "fmt/format.h"

namespace hf3fs::kvcache::lib {

// ============================================================================
// KvCacheLibClient::createInMemory
// ============================================================================

std::shared_ptr<KvCacheLibClient> KvCacheLibClient::createInMemory(int numaNodeCount) {
  return std::make_shared<KvCacheLibInMemoryClient>(numaNodeCount);
}

namespace {

Status shutDownStatus() {
  return Status{.code_ = static_cast<int32_t>(StorageClientCode::kNotInitialized),
                .message = "KvCacheLib client is shut down"};
}

/// Table handle: the client plus a table name.
class KvCacheLibInMemoryTable final : public KvCacheLibTable {
 public:
  KvCacheLibInMemoryTable(std::shared_ptr<KvCacheLibInMemoryClient> client, std::string name)
      : client_(std::move(client)),
        name_(std::move(name)) {}

  const std::string &name() const override { return name_; }

  std::vector<Result<ReadResponse>> check(const BlobKey *keys, size_t count, uint64_t /*timeout_us*/) override {
    return client_->check(name_, keys, count);
  }
  std::vector<Result<ReadResponse>> read(ReadRequest *reqs, size_t count, const ReadOptions &options) override {
    return client_->read(name_, reqs, count, options);
  }
  std::vector<Status> write(WriteRequest *reqs, size_t count, uint64_t /*timeout_us*/) override {
    return client_->write(name_, reqs, count);
  }
  std::vector<Status> remove(const BlobKey *keys, size_t count, uint64_t /*timeout_us*/) override {
    return client_->remove(name_, keys, count);
  }

 private:
  std::shared_ptr<KvCacheLibInMemoryClient> client_;
  std::string name_;
};

}  // namespace

Result<std::shared_ptr<KvCacheLibTable>> KvCacheLibInMemoryClient::open_table(const std::string &name) {
  return std::shared_ptr<KvCacheLibTable>(std::make_shared<KvCacheLibInMemoryTable>(shared_from_this(), name));
}

std::shared_ptr<KvCacheLibInMemoryClient::StoreMapType> KvCacheLibInMemoryClient::storeOf(const std::string &table) {
  auto stores = stores_.wlock();
  auto &store = (*stores)[table];
  if (!store) store = std::make_shared<StoreMapType>();
  return store;
}

// ============================================================================
// check
// ============================================================================

std::vector<Result<ReadResponse>> KvCacheLibInMemoryClient::check(const std::string &table,
                                                                  const BlobKey *keys,
                                                                  size_t count) {
  if (stopped_.load()) return std::vector<Result<ReadResponse>>(count, shutDownStatus());
  auto storePtr = storeOf(table);
  auto &store = *storePtr;
  std::vector<Result<ReadResponse>> results;
  results.reserve(count);
  for (size_t i = 0; i < count; ++i) {
    auto &k = keys[i];
    auto it = store.find(k);
    if (it == store.end()) {
      results.push_back(
          Status{.code_ = static_cast<int32_t>(StorageClientCode::kChunkNotFound), .message = "blob not found"});
      continue;
    }
    auto &blob = it->second;
    ReadResponse resp;
    resp.meta = blob.meta;
    resp.dataLength = blob.data.size();
    results.push_back(std::move(resp));
  }
  return results;
}

// ============================================================================
// read
// ============================================================================

std::vector<Result<ReadResponse>> KvCacheLibInMemoryClient::read(const std::string &table,
                                                                 ReadRequest *reqs,
                                                                 size_t count,
                                                                 const ReadOptions & /*options*/) {
  if (stopped_.load()) {
    return std::vector<Result<ReadResponse>>(count, shutDownStatus());
  }
  auto storePtr = storeOf(table);
  auto &store = *storePtr;
  std::vector<Result<ReadResponse>> results;
  results.reserve(count);

  struct CopyTask {
    void *dst;
    const uint8_t *src;
    size_t copyLen;
    size_t resultIdx;
    const StoredBlob *blob;
  };
  std::vector<CopyTask> copyTasks;
  copyTasks.reserve(count);

  // Hold iterators alive to pin ConcurrentHashMap nodes (hazard pointers).
  std::vector<StoreMapType::const_iterator> pinnedIters;
  pinnedIters.reserve(count);

  for (size_t i = 0; i < count; ++i) {
    auto &req = reqs[i];
    if (req.buf && req.buf->rdmaBuf.isCuda()) {
      results.push_back(Status{.code_ = StatusCode::kNotSupported, .message = "InMemory cannot access CUDA memory"});
      continue;
    }
    auto it = store.find(req.key);
    if (it == store.end()) {
      results.push_back(
          Status{.code_ = static_cast<int32_t>(StorageClientCode::kChunkNotFound), .message = "blob not found"});
      continue;
    }
    auto &blob = it->second;
    auto copyLen = std::min(req.dataLength, static_cast<uint64_t>(blob.data.size()));
    // buf may be absent only when there is nothing to copy (zero-length blob or dataLength == 0);
    // otherwise reject instead of memcpy'ing into a null dst — the RDMA implementation returns
    // kInvalidArg for the same contract violation.
    if (!req.buf && copyLen > 0) {
      results.push_back(Status{.code_ = static_cast<int32_t>(StatusCode::kInvalidArg),
                               .message = "read buffer is null but blob data is non-empty"});
      continue;
    }

    results.push_back(ReadResponse{});  // placeholder, filled by task
    copyTasks.push_back({req.buf ? req.buf->ptr() : nullptr, blob.data.data(), copyLen, results.size() - 1, &blob});
    pinnedIters.push_back(std::move(it));
  }

  // Phase 2: parallel memcpy + meta copy via thread pool
  if (!copyTasks.empty()) {
    auto executor = folly::getKeepAliveToken(&copyPool_.pickNextFree());
    std::vector<folly::SemiFuture<folly::Unit>> futures;
    futures.reserve(copyTasks.size());
    for (auto &task : copyTasks) {
      auto *resp = &results[task.resultIdx].value();
      futures.push_back(
          folly::via(executor, [dst = task.dst, src = task.src, len = task.copyLen, blob = task.blob, resp]() {
            if (len > 0) {
              std::memcpy(dst, src, len);
            }
            resp->meta = blob->meta.copyWithoutAttrs();
            resp->dataLength = blob->data.size();
          }).semi());
    }
    folly::collectAll(std::move(futures)).get();
  }

  return results;
}

// ============================================================================
// write
// ============================================================================

std::vector<Status> KvCacheLibInMemoryClient::write(const std::string &table, WriteRequest *reqs, size_t count) {
  if (stopped_.load()) return std::vector<Status>(count, shutDownStatus());
  auto storePtr = storeOf(table);
  auto &store = *storePtr;
  std::vector<Status> results(count, Status::ok());

  // Prepare lightweight task descriptors on the main thread.
  struct WriteTask {
    BlobKey storeKey;
    BlobMeta meta;
    const void *src;
    uint64_t dataLength;
    size_t resultIdx;
  };
  std::vector<WriteTask> tasks;
  tasks.reserve(count);

  for (size_t i = 0; i < count; ++i) {
    auto &req = reqs[i];
    if (req.buf && req.buf->rdmaBuf.isCuda()) {
      results[i] = Status{.code_ = StatusCode::kNotSupported, .message = "InMemory cannot access CUDA memory"};
      continue;
    }
    // buf may be absent only for a zero-length write; otherwise reject instead of letting the
    // copy task memcpy from nullptr — KvBlobUpdate::validate rejects the same on the RDMA path.
    if (!req.buf && req.dataLength > 0) {
      results[i] = Status{.code_ = static_cast<int32_t>(StatusCode::kInvalidArg),
                          .message = "write buffer is null but dataLength > 0"};
      continue;
    }
    auto now =
        std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::system_clock::now().time_since_epoch())
            .count();

    WriteTask task;
    task.storeKey = req.key;
    task.meta.createTime = static_cast<uint64_t>(now);
    // Copy (not move) req.userAttrs so the caller's WriteRequest stays usable after write() (a
    // failed item can be retried with the same request). Caller guarantees unique tag keys.
    task.meta.userAttrs = req.userAttrs;
    if (req.parentKey) {
      task.meta.parentKey =
          std::string(reinterpret_cast<const char *>(req.parentKey->key.data()), req.parentKey->key.size());
    }
    // buf may be absent for a zero-length write; dataLength is 0 in that case.
    task.src = req.buf ? req.buf->ptr() : nullptr;
    task.dataLength = req.dataLength;
    task.resultIdx = i;
    tasks.push_back(std::move(task));
  }

  // Dispatch alloc + memcpy + insert to the thread pool.
  if (!tasks.empty()) {
    auto executor = folly::getKeepAliveToken(&copyPool_.pickNextFree());
    std::vector<folly::SemiFuture<folly::Unit>> futures;
    futures.reserve(tasks.size());

    for (auto &task : tasks) {
      futures.push_back(folly::via(executor, [&store, &task]() {
                          StoredBlob blob;
                          blob.data = NumaBuffer::alloc(task.dataLength, -1);
                          if (task.dataLength > 0) {
                            std::memcpy(blob.data.data(), task.src, task.dataLength);
                          }
                          blob.meta = task.meta;
                          store.insert_or_assign(task.storeKey, std::move(blob));
                        }).semi());
    }
    folly::collectAll(std::move(futures)).get();
  }

  return results;
}

// ============================================================================
// remove
// ============================================================================

std::vector<Status> KvCacheLibInMemoryClient::remove(const std::string &table, const BlobKey *keys, size_t count) {
  if (stopped_.load()) return std::vector<Status>(count, shutDownStatus());
  auto storePtr = storeOf(table);
  auto &store = *storePtr;
  std::vector<Status> results;
  results.reserve(count);
  for (size_t i = 0; i < count; ++i) {
    auto erased = store.erase(keys[i]);
    if (erased > 0) {
      results.push_back(Status::ok());
    } else {
      results.push_back(
          Status{.code_ = static_cast<int32_t>(StorageClientCode::kChunkNotFound), .message = "blob not found"});
    }
  }
  return results;
}

// ============================================================================
// shutdown
// ============================================================================

void KvCacheLibInMemoryClient::shutdown() {
  if (stopped_.exchange(true)) return;
  stores_.wlock()->clear();
  copyPool_.join();
}

}  // namespace hf3fs::kvcache::lib
