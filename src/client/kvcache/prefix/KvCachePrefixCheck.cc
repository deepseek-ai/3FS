#include "KvCachePrefixCheck.h"

#include <folly/ScopeGuard.h>
#include <folly/logging/xlog.h>

#include "gc_worker/protocol/GcDeleteTraceReader.h"

namespace hf3fs::kvcache {

using Checker = KvCachePrefixCheck;
using Index = KvCachePrefixIndex;

Result<std::unique_ptr<Checker>> Checker::open(KvCacheClient &client, std::string table, Options options) {
  RETURN_ON_ERROR(client.getTableConfig(table));
  // CHECK is a routing query. Only full reads should update access timestamps.
  auto read = [&client, table](Batch reqs, bool metaOnly, Timeout timeout) {
    return client.read(table, reqs, metaOnly, timeout, /*skipUpdateAccessTs=*/metaOnly);
  };
  return open(std::move(read), std::move(table), std::move(options));
}

Result<std::unique_ptr<Checker>> Checker::open(ReadFn read, std::string table, Options options) {
  RETURN_ON_ERROR(validateTableName(table));
  if (!read || !options.maxBlocks || options.pollInterval.count() <= 0 || options.missTtl.count() < 0) {
    return makeError(StatusCode::kInvalidArg, "invalid prefix CHECK options");
  }
  std::error_code ec;
  if (!options.traceDir.empty() && !std::filesystem::is_directory(options.traceDir, ec)) {
    return makeError(StatusCode::kInvalidArg, "expected a GC trace directory");
  }
  auto result = std::unique_ptr<Checker>(new Checker(std::move(read), std::move(table), std::move(options)));
  if (!result->options_.traceDir.empty()) {
    result->watcher_ = std::jthread([self = result.get()](std::stop_token stop) { self->watch(stop); });
  }
  return result;
}

Checker::KvCachePrefixCheck(ReadFn read, std::string table, Options options)
    : read_(std::move(read)),
      table_(std::move(table)),
      options_(std::move(options)) {}

Checker::~KvCachePrefixCheck() = default;

Checker::Id Checker::id(const KvBlobReadReq &req) const {
  return blobKeyToChunkId(makePhysicalKey(table_, req.key.key));
}

void Checker::rememberMiss(const Id &key) {
  if (options_.missTtl.count() == 0) return;
  if (missing_.size() >= options_.maxBlocks) missing_.clear();
  missing_[key] = Clock::now() + options_.missTtl;
}

void Checker::fence(const Id &key, const storage::ETag &etag) {
  auto it = pending_.find(key);
  if (it == pending_.end()) return;
  // Multiple generations removed during one lookup are ambiguous. Let the
  // next CHECK retry instead of retaining an unbounded event history.
  if (!it->second.deleted.empty() && it->second.deleted != etag)
    pending_.erase(it);
  else
    it->second.deleted = etag;
}

CoTryTask<size_t> Checker::check(Batch path, Timeout timeout) {
  if (path.empty()) co_return size_t{0};
  if (path.size() > options_.maxBlocks) co_return makeError(StatusCode::kInvalidArg, "prefix exceeds index capacity");
  const auto &root = path.front().key.key;
  for (size_t i = 0; i < path.size(); ++i) {
    const auto &key = path[i].key;
    if (key.depth != i || key.root != root || key.key.empty() || key.etag) {
      co_return makeError(StatusCode::kInvalidArg, "expected one unconditional root-to-leaf path");
    }
  }

  auto match = [&] { return index_.match(path.size(), [&](size_t i) { return id(path[i]); }); };
  uint64_t ticket;
  std::vector<Id> keys;
  {
    std::lock_guard lock(mutex_);
    auto n = match();
    if (n == path.size()) co_return n;
    auto miss = missing_.find(id(path[n]));
    if (miss != missing_.end() && Clock::now() < miss->second) co_return n;
    ticket = ++nextTicket_;
    keys.reserve(path.size());
    for (const auto &req : path) {
      keys.push_back(id(req));
      pending_.insert_or_assign(keys.back(), Pending{ticket, {}});
    }
  }
  SCOPE_EXIT {
    std::lock_guard lock(mutex_);
    for (const auto &key : keys) {
      auto it = pending_.find(key);
      if (it != pending_.end() && it->second.ticket == ticket) pending_.erase(it);
    }
  };

  // On a cold path use the same batched metadata CHECK as the native client.
  // Never hold a directory lock across I/O.
  auto results = co_await read_(path, true, timeout);
  if (results.size() != path.size()) co_return makeError(StatusCode::kIOError, "incomplete metadata batch");
  std::lock_guard lock(mutex_);
  for (size_t i = 0; i < keys.size(); ++i) {
    auto it = pending_.find(keys[i]);
    if (it == pending_.end() || it->second.ticket != ticket) co_return match();
    const auto &deleted = it->second.deleted;
    if (!deleted.empty() && results[i] && *results[i] && (*results[i])->meta.etag == deleted) co_return match();
  }
  if (index_.size() + path.size() > options_.maxBlocks) {
    index_ = {};
  }
  std::optional<Index::Block> parent;
  for (size_t i = 0; i < results.size(); ++i) {
    const auto &result = results[i];
    if (!result) co_return makeError(result.error());
    const auto &key = keys[i];
    auto prior = index_.version(key);
    if (prior && (!*result || (*result)->meta.etag != *prior)) {
      index_.invalidate(key, *prior);
    }
    if (!*result) {
      rememberMiss(key);
      co_return i;
    }
    const auto &meta = (*result)->meta;
    if (meta.root != root || meta.depth != i ||
        (!meta.parentKey.empty() && (!i || meta.parentKey != path[i - 1].key.key))) {
      co_return makeError(StatusCode::kInvalidArg, "metadata does not describe this prefix");
    }
    missing_.erase(key);
    Index::Block block{key, meta.etag};
    if (!index_.publish(block, parent ? &*parent : nullptr)) {
      co_return makeError(StatusCode::kInvalidArg, "missing version or inconsistent prefix");
    }
    parent = std::move(block);
  }
  co_return path.size();
}

CoTryTask<size_t> Checker::read(Batch path, Timeout timeout) {
  auto start = Clock::now();
  auto estimate = co_await check(path, timeout);
  CO_RETURN_ON_ERROR(estimate);
  if (!*estimate) co_return size_t{0};
  std::vector<Index::Block> plan;
  {
    std::lock_guard lock(mutex_);
    plan = index_.plan(*estimate, [&](size_t i) { return id(path[i]); });
  }
  if (plan.empty()) co_return size_t{0};
  if (timeout && *timeout) {
    uint64_t elapsed = std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start).count();
    if (elapsed >= *timeout) co_return makeError(StorageClientCode::kTimeout, "prefix read deadline");
    *timeout -= elapsed;
  }
  auto results = co_await read_(path.first(plan.size()), false, timeout);
  std::lock_guard lock(mutex_);
  auto n = index_.confirm(plan, results);
  if (n < plan.size() && n < results.size()) {
    if (!results[n]) {
      if (!n) co_return makeError(results[n].error());
    } else if (!*results[n] || (*results[n])->meta.etag != plan[n].etag) {
      fence(plan[n].id, plan[n].etag);
      if (!*results[n] && !index_.version(plan[n].id)) rememberMiss(plan[n].id);
    }
  }
  co_return n;
}

Result<size_t> Checker::poll() {
  namespace fs = std::filesystem;
  std::lock_guard guard(pollMutex_);
  if (options_.traceDir.empty()) return size_t{0};
  size_t invalidated = 0;
  std::error_code ec;
  decltype(processed_) current;
  fs::recursive_directory_iterator it(options_.traceDir, ec), end;
  for (; !ec && it != end; it.increment(ec)) {
    const auto &file = it->path();
    if (file.extension() != ".parquet" || !file.filename().string().starts_with("GcWorkerEventTrace.")) continue;
    std::error_code err;
    if (!fs::is_regular_file(it->symlink_status(err)) || err) continue;
    const auto modified = it->last_write_time(err);
    if (err) continue;
    Stamp stamp{modified, it->file_size(err)};
    if (err) continue;
    if (auto prev = processed_.find(file); prev == processed_.end() || prev->second != stamp) {
      // StructuredTraceLog assigns the final name at open. An unfinished
      // footer must not advance the cursor or block other files.
      auto events = gc_worker::server::readGcDeleteTrace(Path{file.string()});
      if (!events) {
        XLOGF_EVERY_MS(WARN, 60000, "Will retry GC trace {}: {}", file.string(), events.error());
        continue;
      }
      for (const auto &event : *events) {
        std::lock_guard lock(mutex_);
        // Also fence metadata calls for a block that was not yet published.
        fence(event.blobId, event.etag);
        if (index_.invalidate(event.blobId, event.etag)) {
          rememberMiss(event.blobId);
          ++invalidated;
        }
      }
    }
    current.emplace(file, stamp);
  }
  if (ec) return makeError(StatusCode::kIOError, ec.message());
  processed_ = std::move(current);
  return invalidated;
}

void Checker::watch(std::stop_token stop) {
  std::mutex sleep;
  std::unique_lock lock(sleep);
  while (!stop.stop_requested()) {
    auto result = poll();
    if (!result) XLOGF_EVERY_MS(WARN, 60000, "GC trace scan failed: {}", result.error());
    wake_.wait_for(lock, stop, options_.pollInterval, [] { return false; });
  }
}

}  // namespace hf3fs::kvcache
