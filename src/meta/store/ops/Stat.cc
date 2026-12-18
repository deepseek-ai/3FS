#include <algorithm>
#include <array>
#include <fcntl.h>
#include <folly/Likely.h>
#include <folly/logging/xlog.h>
#include <iterator>
#include <memory>
#include <optional>
#include <type_traits>

#include "common/monitor/Recorder.h"
#include "common/utils/Coroutine.h"
#include "common/utils/Result.h"
#include "common/utils/StatusCode.h"
#include "fbs/meta/Common.h"
#include "fbs/meta/Service.h"
#include "fbs/meta/Utils.h"
#include "meta/components/MetaCache.h"
#include "meta/store/Inode.h"
#include "meta/store/MetaStore.h"
#include "meta/store/Operation.h"

namespace hf3fs::meta::server {

namespace {
// Publish once per successful batch attempt, after all chunks finish, so failed
// attempts do not count partially accumulated response items.
struct BatchStatMetrics {
  monitor::CountRecorder items{"meta_server.batch_stat_items"};
  monitor::CountRecorder files{"meta_server.batch_stat_file"};
  monitor::CountRecorder dirs{"meta_server.batch_stat_dir"};
  monitor::CountRecorder symlinks{"meta_server.batch_stat_symlink"};
  monitor::CountRecorder missing{"meta_server.batch_stat_missing"};
  monitor::CountRecorder errors{"meta_server.batch_stat_error"};
};
BatchStatMetrics batchStatMetrics;

// The loaders differ, but visibility, response assembly and metrics do not.
template <bool ByPath>
class BatchStatResults {
 public:
  using Value = std::conditional_t<ByPath, Result<meta::Inode>, std::optional<meta::Inode>>;
  using Input = std::conditional_t<ByPath, Result<Inode>, Result<std::optional<Inode>>>;

  explicit BatchStatResults(size_t count) { inodes.reserve(count); }

  Result<Void> append(Input result) {
    if (result.hasError() && (!ByPath || !ErrorHandling::success(result))) {
      XLOGF(INFO, "batch stat error {}", result.error());
      RETURN_ERROR(result);
    }
    if constexpr (ByPath) {
      inodes.push_back(std::move(result));
    } else {
      // BatchStatReq addresses inodes by id and bypasses PathResolveOp.
      inodes.push_back(std::move(*result));
    }
    const auto &item = inodes.back();
    const meta::Inode *inode;
    if constexpr (ByPath) {
      if (item.hasError()) {
        if (item.error().code() == MetaCode::kNotFound)
          ++missing;
        else
          ++errors;
        return Void{};
      }
      inode = &*item;
    } else {
      if (!item) {
        ++missing;
        return Void{};
      }
      inode = &*item;
    }
    switch (inode->getType()) {
      case InodeType::File:
        ++files;
        break;
      case InodeType::Directory:
        ++dirs;
        break;
      case InodeType::Symlink:
        ++symlinks;
        break;
      case InodeType::Special:
        break;
    }
    return Void{};
  }

  std::vector<Value> finish() {
    auto &metrics = batchStatMetrics;
    metrics.items.addSample(inodes.size());
    if (files) metrics.files.addSample(files);
    if (dirs) metrics.dirs.addSample(dirs);
    if (symlinks) metrics.symlinks.addSample(symlinks);
    if (missing) metrics.missing.addSample(missing);
    if (errors) metrics.errors.addSample(errors);
    return std::move(inodes);
  }

 private:
  std::vector<Value> inodes;
  int64_t files = 0, dirs = 0, symlinks = 0, missing = 0, errors = 0;
};

monitor::CountRecorder statFile("meta_server.stat_file");
monitor::CountRecorder statDir("meta_server.stat_dir");
monitor::CountRecorder statSymlink("meta_server.stat_symlink");

void recordStat(const meta::Inode &inode) {
  switch (inode.getType()) {
    case InodeType::File:
      statFile.addSample(1);
      break;
    case InodeType::Directory:
      statDir.addSample(1);
      break;
    case InodeType::Symlink:
      statSymlink.addSample(1);
      break;
    case InodeType::Special:
      break;
  }
}

// Visibility rules shared by every way of reaching an inode without path
// resolution.
Result<StatRsp> visible(std::optional<Inode> inode, bool checkRefCnt) {
  if (!inode) return makeError(MetaCode::kNotFound);
  if (checkRefCnt && inode->nlink == 0) return makeError(MetaCode::kNotFound);
  return StatRsp(std::move(*inode));
}

// Request shapes of the stat RPC, classified independently of the execution
// path so cached and uncached runs of the same request report the same shape.
// A lookup is one ordinary directory entry addressed by (parent, name), a
// getattr addresses one inode (no path, or an empty path with AT_EMPTY_PATH),
// and everything else needs general path resolution.
enum class StatShape { Getattr, Lookup, Path };

StatShape statShape(const StatReq &req) {
  const auto &at = req.path;
  if (!at.path.has_value()) return StatShape::Getattr;
  const auto &path = *at.path;
  if (path.empty()) return req.flags.contains(AT_EMPTY_PATH) ? StatShape::Getattr : StatShape::Path;
  std::string_view name = path.native();
  if (name == "." || name == ".." || name.find('/') != std::string_view::npos) return StatShape::Path;
  return StatShape::Lookup;
}

// The operation name is the request shape alone, so the cached and uncached
// implementations of one request report the same instance.
std::string_view statName(StatShape shape) {
  switch (shape) {
    case StatShape::Getattr:
      return "stat_getattr";
    case StatShape::Lookup:
      return "stat_lookup";
    case StatShape::Path:
      return "stat_path";
  }
  return "stat";
}
}  // namespace

/** MetaStore::stat */
class StatOp : public ReadOnlyOperation<StatRsp> {
 public:
  StatOp(MetaStore &meta, const StatReq &req)
      : ReadOnlyOperation<StatRsp>(meta),
        req_(req),
        shape_(statShape(req)) {}

  std::string_view name() const override { return statName(shape_); }
  flat::Uid user() const override { return req_.user.uid; }

  CoTryTask<StatRsp> run(IReadOnlyTransaction &txn) override {
    XLOGF(DBG, "StatOp::run, req {}", req_);

    CHECK_REQUEST(req_);

    auto stat = co_await resolve(txn, req_.user).inode(req_.path, req_.flags, checkRefCnt());
    CO_RETURN_ON_ERROR(stat);
    recordStat(*stat);
    co_return StatRsp(std::move(*stat));
  }

 protected:
  bool checkRefCnt() const { return !config().allow_stat_deleted_inodes(); }

  const StatReq &req_;
  const StatShape shape_;
};

// StatOp over the meta cache. Answers directly when the request needs no path
// resolution at all: an inode addressed by id, or one directory entry addressed
// by (parent, name). Any other shape, and any ambiguity the cache cannot settle,
// runs the ordinary StatOp on the same transaction.
class CachedStatOp : public StatOp {
 public:
  CachedStatOp(MetaStore &meta, MetaCache &cache, const StatReq &req)
      : StatOp(meta, req),
        cache_(cache) {}

  // No outcome for a full-path stat, which the cache never answers, or when
  // the driver finished before any attempt ran (for example a timeout).
  // "client" means the client's copy was current and nothing was loaded.
  std::string_view outcome() const override {
    if (shape_ == StatShape::Path || !ran_) return {};
    if (!cacheHit_) return "miss";
    return notModified_ ? "client" : "hit";
  }

  CoTryTask<StatRsp> run(IReadOnlyTransaction &txn) override {
    XLOGF(DBG, "CachedStatOp::run, req {}", req_);
    ran_ = true;
    // The ordinary path also reports an invalid request.
    if (req_.valid().hasError() || !cache_.readReady()) {
      cacheHit_ = false;
      co_return co_await StatOp::run(txn);
    }

    auto cached = co_await fast(txn);
    CO_RETURN_ON_ERROR(cached);
    if (*cached) {
      notModified_ = (**cached).stat.id == InodeId::unchanged();
      if (!notModified_) recordStat((**cached).stat);
      co_return std::move(**cached);
    }
    cacheHit_ = false;
    co_return co_await slow(txn);
  }

 private:
  // The ordinary resolution of a getattr or lookup reads every key on the
  // transaction's snapshot, which then labels the reply for conditional stats.
  CoTryTask<StatRsp> slow(IReadOnlyTransaction &txn) {
    auto rsp = co_await StatOp::run(txn);
    CO_RETURN_ON_ERROR(rsp);
    if (shape_ == StatShape::Path || req_.flags.followLastSymlink()) co_return rsp;
    auto version = co_await txn.getReadVersion();
    if (version && *version > 0) {
      rsp->version = this->meta_.labelOf(rsp->stat, *version);
      // An entry copy is useful only with its inode's, and follows its label.
      if (shape_ == StatShape::Lookup && rsp->version) rsp->entryVersion = *version;
    }
    co_return rsp;
  }

  // A visible inode, labeled with the version it was loaded at.
  Result<StatRsp> answer(std::optional<Inode> inode, uint64_t version) {
    auto rsp = visible(std::move(inode), checkRefCnt());
    RETURN_ON_ERROR(rsp);
    rsp->version = this->meta_.labelOf(rsp->stat, version);
    return rsp;
  }

  static StatRsp notModified(uint64_t version, uint64_t entryVersion) {
    StatRsp rsp;
    rsp.stat.id = InodeId::unchanged();
    rsp.version = version;
    rsp.entryVersion = entryVersion;
    return rsp;
  }

  // An error is a definitive answer; an empty optional means "not answerable
  // from the cache shape", so the normal resolution runs instead.
  //
  // Conditional stats judge the client's copies first, with one directory read
  // that never touches the local LRU; a current copy is answered without any
  // inode. Only a stale copy reads the local cache, validated as usual, and
  // then FDB.
  CoTryTask<std::optional<StatRsp>> fast(IReadOnlyTransaction &txn) {
    // FUSE lookup supplies one ordinary name. Leave every path expression to
    // PathResolveOp, including Boost's special root names such as "//host".
    if (req_.flags.followLastSymlink() || shape_ == StatShape::Path) co_return std::nullopt;
    const auto &at = req_.path;
    if (shape_ == StatShape::Getattr) {
      if (req_.cachedVersion) {
        const String key = Inode::packKey(at.parent);
        const auto current = co_await cache_.clientCopies({&key, 1}, {&req_.cachedVersion, 1});
        if (current[0]) {
          MetaCache::countClientCopies({&key, 1}, access());
          co_return notModified(req_.cachedVersion, 0);
        }
      }
      auto inode = co_await cache_.inode(txn, at.parent, access());
      cacheHit_ &= inode && inode->hit;
      CO_RETURN_ON_ERROR(inode);
      co_return answer(std::move(inode->value), inode->version);
    }

    const auto &name = at.path->native();

    // The caller may already have checked EXEC; this optional check is for
    // deployments whose callers do not.
    const bool checkParent = config().stat_check_parent();
    if (checkParent) {
      auto parentAcl = aclCache().get(at.parent, config().acl_cache_time());
      if (!parentAcl) {
        auto inode = co_await cache_.inode(txn, at.parent, access());
        cacheHit_ &= inode && inode->hit;
        CO_RETURN_ON_ERROR(inode);
        if (!inode->value || !inode->value->isDirectory()) co_return std::nullopt;
        parentAcl = inode->value->acl;
      }
      if (!parentAcl->checkPermission(req_.user, AccessType::EXEC)) co_return std::nullopt;
    }

    // The client's entry names `cachedInodeId`; both copies are judged in one
    // directory read. A current entry needs no entry read at all.
    bool entryCurrent = false;
    const auto cachedId = req_.cachedInodeId;
    // An invalid name is left to dirEntry() to reject.
    const bool conditional = req_.cachedEntryVersion && req_.cachedVersion && DirEntry::validateName(name).hasValue();
    if (conditional) {
      const std::array<String, 2> keys{DirEntry::packKey(at.parent, name), Inode::packKey(cachedId)};
      const std::array<uint64_t, 2> versions{req_.cachedEntryVersion, req_.cachedVersion};
      const auto current = co_await cache_.clientCopies(keys, versions);
      // Without its entry, a current inode copy answers nothing.
      entryCurrent = current[0];
      const bool unchanged = entryCurrent && current[1];
      if (entryCurrent) MetaCache::countClientCopies({keys.data(), unchanged ? 2ul : 1ul}, access());
      if (unchanged) co_return notModified(req_.cachedVersion, req_.cachedEntryVersion);
    }

    // A current entry still leads to the client's inode; otherwise read it.
    std::optional<DirEntry> entry;
    uint64_t entryVersion = req_.cachedEntryVersion;
    if (!entryCurrent) {
      auto loaded = co_await cache_.dirEntry(txn, at.parent, name, access());
      cacheHit_ &= loaded && loaded->hit;
      CO_RETURN_ON_ERROR(loaded);
      entryVersion = loaded->version;
      if (!loaded->value) {
        // Skipping the parent's access check must not turn a non-directory
        // parent into ENOENT. Only a negative lookup needs this extra read;
        // positive entries already establish the parent's directory shape.
        if (!checkParent) {
          auto parent = co_await cache_.inode(txn, at.parent, access());
          cacheHit_ &= parent && parent->hit;
          CO_RETURN_ON_ERROR(parent);
          if (parent->value && !parent->value->isDirectory()) co_return makeError(MetaCode::kNotDirectory);
        }
        co_return makeError(MetaCode::kNotFound);
      }
      entry = std::move(loaded->value);
    }
    // "Not modified" needs both copies current: a reloaded entry, even one
    // still naming the client's inode, carries a new version and the inode.
    const auto id = entry ? entry->id : cachedId;

    auto inode = co_await cache_.inode(txn, id, access());
    cacheHit_ &= inode && inode->hit;
    CO_RETURN_ON_ERROR(inode);
    // The entry and the inode are not one snapshot. An inode that is gone or
    // unlinked by now does not mean the name went away: a rename onto the name
    // replaces its inode while the name exists throughout, so kNotFound or an
    // unlinked inode could be an answer that was never true. The slow path
    // reads both on one snapshot, and also diagnoses a type that disagrees
    // with the entry.
    if (!inode->value || inode->value->nlink == 0) co_return std::nullopt;
    if (entry && inode->value->getType() != entry->type) co_return std::nullopt;
    auto rsp = answer(std::move(inode->value), inode->version);
    CO_RETURN_ON_ERROR(rsp);
    if (rsp->version) rsp->entryVersion = entryVersion;
    co_return std::move(*rsp);
  }

  MetaCache::Access access() const {
    return {shape_ == StatShape::Getattr ? MetaCache::Caller::Getattr : MetaCache::Caller::Lookup, req_.user.uid};
  }

  MetaCache &cache_;
  // Every attempt so far was answered by the cache path from validated local
  // entries. Never reset: a transaction retry reruns this operation, and an
  // earlier attempt's FDB reads stay part of the request even if a concurrent
  // request filled the cache during the backoff.
  bool cacheHit_ = true;
  bool notModified_ = false;
  bool ran_ = false;
};

template <typename Req, typename Rsp>
class BatchStatOp : public ReadOnlyOperation<Rsp> {
 public:
  BatchStatOp(MetaStore &meta, const Req &req)
      : ReadOnlyOperation<Rsp>(meta),
        req_(req) {}

  OPERATION_TAGS(req_);

  auto &vector() {
    if constexpr (std::is_same_v<Req, BatchStatReq>) {
      return req_.inodeIds;
    } else {
      return req_.paths;
    }
  }

  CoTryTask<Inode> resolve(IReadOnlyTransaction &txn, const PathAt &path) {
    co_return co_await ReadOnlyOperation<Rsp>::resolve(txn, req_.user)
        .inode(path, req_.flags, !this->config().allow_stat_deleted_inodes() /* checkRefCnt */);
  }

  CoTryTask<Rsp> run(IReadOnlyTransaction &txn) override {
    XLOGF(DBG, "BatchStatOp::run, req {}", req_);
    CHECK_REQUEST(req_);

    static constexpr auto byPath = !std::is_same_v<Req, BatchStatReq>;
    using TaskResultType = std::conditional_t<byPath, Result<Inode>, Result<std::optional<Inode>>>;

    size_t concurrent =
        std::max(1u, !byPath ? this->config().batch_stat_concurrent() : this->config().batch_stat_by_path_concurrent());

    BatchStatResults<byPath> response(vector().size());
    auto load = [&](const auto &item) -> CoTask<TaskResultType> {
      if constexpr (!byPath) {
        return Inode::snapshotLoad(txn, item);
      } else {
        return resolve(txn, item);
      }
    };
    auto iter = vector().begin();
    while (iter != vector().end()) {
      if (concurrent == 1 || std::next(iter) == vector().end()) {
        CO_RETURN_ON_ERROR(response.append(co_await load(*iter++)));
        continue;
      }
      std::vector<CoTask<TaskResultType>> tasks;
      tasks.reserve(std::min(concurrent, static_cast<size_t>(vector().end() - iter)));
      while (iter != vector().end() && tasks.size() < concurrent) {
        tasks.push_back(load(*iter++));
      }
      auto results = co_await folly::coro::collectAllRange(std::move(tasks));
      for (auto &result : results) {
        CO_RETURN_ON_ERROR(response.append(std::move(result)));
      }
    }

    co_return Rsp(response.finish());
  }

 private:
  const Req &req_;
};

// BatchStatOp by inode id over the meta cache: ids need no resolution, so the
// whole request is one bulk load, misses included.
class CachedBatchStatOp : public ReadOnlyOperation<BatchStatRsp> {
 public:
  CachedBatchStatOp(MetaStore &meta, MetaCache &cache, const BatchStatReq &req)
      : ReadOnlyOperation<BatchStatRsp>(meta),
        cache_(cache),
        req_(req) {}

  OPERATION_TAGS(req_);

  CoTryTask<BatchStatRsp> run(IReadOnlyTransaction &txn) override {
    XLOGF(DBG, "CachedBatchStatOp::run, req {}", req_);
    CHECK_REQUEST(req_);

    // Judge the client's copies first: one directory read and no local LRU
    // access. Only the others are loaded.
    const auto &ids = req_.inodeIds;
    std::vector<bool> current(ids.size(), false);
    if (req_.cachedVersions.size() == ids.size()) {
      std::vector<String> keys;
      std::vector<uint64_t> versions;
      std::vector<size_t> judged;
      for (size_t index = 0; index < ids.size(); ++index) {
        if (!req_.cachedVersions[index]) continue;
        keys.push_back(Inode::packKey(ids[index]));
        versions.push_back(req_.cachedVersions[index]);
        judged.push_back(index);
      }
      if (!keys.empty()) {
        const auto verdicts = co_await cache_.clientCopies(keys, versions);
        std::vector<String> used;
        for (size_t position = 0; position < judged.size(); ++position) {
          current[judged[position]] = verdicts[position];
          if (verdicts[position]) used.push_back(std::move(keys[position]));
        }
        MetaCache::countClientCopies(used, access());
      }
    }
    std::vector<InodeId> loadIds;
    for (size_t index = 0; index < ids.size(); ++index)
      if (!current[index]) loadIds.push_back(ids[index]);
    auto loaded = co_await cache_.inodes(txn, loadIds, std::max(1u, config().batch_stat_concurrent()), access());

    BatchStatResults<false> response(loaded.size());
    std::vector<uint64_t> versions;
    versions.reserve(loaded.size());
    for (auto &inode : loaded) {
      // append() reports a failed item.
      versions.push_back(inode ? inode->version : 0);
      auto value = inode ? Result<std::optional<Inode>>(std::move(inode->value)) : makeError(std::move(inode).error());
      CO_RETURN_ON_ERROR(response.append(std::move(value)));
    }
    auto inodes = response.finish();
    BatchStatRsp rsp;
    rsp.inodes.resize(ids.size());
    rsp.versions.resize(ids.size());
    for (size_t index = 0, position = 0; index < ids.size(); ++index) {
      if (current[index]) {
        rsp.versions[index] = req_.cachedVersions[index];
        continue;
      }
      auto &inode = inodes[position];
      if (inode) rsp.versions[index] = meta_.labelOf(*inode, versions[position]);
      rsp.inodes[index] = std::move(inode);
      ++position;
    }
    co_return rsp;
  }

 private:
  // Each item counts once in meta_cache.inode_access: `client` when its copy
  // was current, otherwise the outcome of its local lookup.
  MetaCache::Access access() const { return {MetaCache::Caller::BatchStat, req_.user.uid}; }

  MetaCache &cache_;
  const BatchStatReq &req_;
};

MetaStore::OpPtr<StatRsp> MetaStore::stat(const StatReq &req) {
  if (auto *cache = readCache()) return std::make_unique<CachedStatOp>(*this, *cache, req);
  return std::make_unique<StatOp>(*this, req);
}

MetaStore::OpPtr<BatchStatRsp> MetaStore::batchStat(const BatchStatReq &req) {
  if (auto *cache = readCache()) return std::make_unique<CachedBatchStatOp>(*this, *cache, req);
  return std::make_unique<BatchStatOp<BatchStatReq, BatchStatRsp>>(*this, req);
}

MetaStore::OpPtr<BatchStatByPathRsp> MetaStore::batchStatByPath(const BatchStatByPathReq &req) {
  return std::make_unique<BatchStatOp<BatchStatByPathReq, BatchStatByPathRsp>>(*this, req);
}

}  // namespace hf3fs::meta::server
