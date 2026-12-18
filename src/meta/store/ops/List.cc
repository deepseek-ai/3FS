#include <algorithm>
#include <fcntl.h>
#include <folly/logging/xlog.h>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "common/kv/ITransaction.h"
#include "common/monitor/Recorder.h"
#include "common/monitor/Sample.h"
#include "common/utils/Coroutine.h"
#include "common/utils/Result.h"
#include "fbs/meta/Common.h"
#include "meta/components/MetaCache.h"
#include "meta/store/DirEntry.h"
#include "meta/store/Inode.h"
#include "meta/store/MetaStore.h"
#include "meta/store/Operation.h"
#include "meta/store/Utils.h"

namespace hf3fs::meta::server {

namespace {
monitor::DistributionRecorder listDist("meta_server:list_entries");
}  // namespace

/** MetaStore::list */
class ListOp : public ReadOnlyOperation<ListRsp> {
 public:
  ListOp(MetaStore &meta, const ListReq &req)
      : ReadOnlyOperation<ListRsp>(meta),
        req_(req) {}

  OPERATION_TAGS(req_);

  CoTryTask<ListRsp> run(IReadOnlyTransaction &txn) override {
    auto result = co_await runImpl(txn);
    if (result)
      listDist.addSample(result->entries.size(), {{monitor::TagKey::kUid, folly::to<std::string>(req_.user.uid)}});
    co_return result;
  }

 protected:
  CoTryTask<ListRsp> runImpl(IReadOnlyTransaction &txn) {
    XLOGF(DBG, "ListOp: {}", req_);

    CHECK_REQUEST(req_);

    auto result = co_await directory(txn);
    CO_RETURN_ON_ERROR(result);

    auto &inode = result.value();
    if (!inode.isDirectory()) {
      co_return makeError(MetaCode::kNotDirectory);
    }
    if (!inode.acl.checkPermission(req_.user, AccessType::READ)) {
      co_return makeError(MetaCode::kNoPermission);
    }

    // With status, Special inodes are dropped for clients that can't decode them. A page that
    // comes back entirely hidden has to be skipped, and one must never be handed out as
    // empty+more -- the FUSE client takes entries.back().name to build the next cursor
    // (AsyncFuse.cc appendMetaDirPage).
    const bool hideSpecial = req_.status && !(req_.clientFeatures & uint8_t(ClientFeature::SpecialInode));
    const auto limit = DirEntryList::alignLimit(req_.limit > 0 ? req_.limit : config().list_default_limit(),
                                                config().meta_cache().list_page_size());
    auto skipped = std::string();
    auto prev = std::string_view(req_.prev);
    while (true) {
      auto list = co_await page(txn, inode.id, prev, limit);
      CO_RETURN_ON_ERROR(list);

      // Drop the hidden entries in place, keeping inodes aligned with entries.
      size_t kept = 0;
      for (size_t i = 0; i < list->entries.size(); i++) {
        if (hideSpecial && list->inodes[i].isSpecial()) {
          continue;
        }
        if (kept != i) {
          list->entries[kept] = std::move(list->entries[i]);
          if (req_.status) {
            list->inodes[kept] = std::move(list->inodes[i]);
          }
        }
        kept++;
      }

      // A shorter page is fine, no need to scan on just to fill it back up to `limit`.
      if (kept > 0 || !list->more || list->entries.empty()) {
        // an empty page never carries more
        list->more = kept > 0 && list->more;
        list->entries.resize(kept);
        if (req_.status) {
          list->inodes.resize(kept);
        }
        co_return ListRsp(std::move(*list));
      }

      // the whole page was dropped, resume right after it
      skipped = std::move(list->entries.back().name);
      prev = skipped;
    }
  }

  // The directory to list, resolved from req_.path.
  virtual CoTryTask<Inode> directory(IReadOnlyTransaction &txn) {
    co_return co_await resolve(txn, req_.user).inode(req_.path, AtFlags(AT_SYMLINK_FOLLOW), true /* checkRefCnt */);
  }

  // The entries of `parent` after `prev`, with their inodes when req_.status.
  virtual CoTryTask<DirEntryList> page(IReadOnlyTransaction &txn,
                                       InodeId parent,
                                       std::string_view prev,
                                       int32_t limit) {
    co_return co_await DirEntryList::snapshotLoad(txn,
                                                  parent,
                                                  prev,
                                                  limit,
                                                  req_.status,
                                                  config().batch_stat_concurrent(),
                                                  true /* fillPage */);
  }

  const ListReq &req_;
};

// ListOp over the meta cache: the directory inode when it is addressed by id,
// every page of entries, and with status the inodes behind them. What the
// cache cannot settle is read from FDB on the same transaction.
class CachedListOp : public ListOp {
 public:
  CachedListOp(MetaStore &meta, MetaCache &cache, const ListReq &req)
      : ListOp(meta, req),
        cache_(cache) {}

  // "hit" when every read of every attempt was answered from validated cache
  // entries; a path-addressed directory is resolved from FDB, hence "miss".
  // No outcome when no attempt ran (for example a timeout).
  std::string_view outcome() const override {
    if (!ran_) return {};
    return cacheHit_ ? "hit" : "miss";
  }

  CoTryTask<ListRsp> run(IReadOnlyTransaction &txn) override {
    ran_ = true;
    if (cache_.readReady()) co_return co_await ListOp::run(txn);
    // A separate base object makes directory() and page() read FDB too.
    cacheHit_ = false;
    ListOp fallback(meta_, req_);
    co_return co_await fallback.run(txn);
  }

 protected:
  CoTryTask<Inode> directory(IReadOnlyTransaction &txn) override {
    const auto &at = req_.path;
    if (at.path.has_value()) {
      cacheHit_ = false;
      co_return co_await ListOp::directory(txn);
    }
    // Same rules as PathResolveOp::inode for an inode addressed by id: bare
    // kNotFound for a missing or unlinked inode.
    auto loaded = co_await cache_.inode(txn, at.parent, access(MetaCache::Caller::List));
    cacheHit_ &= loaded && loaded->hit;
    CO_RETURN_ON_ERROR(loaded);
    auto &inode = loaded->value;
    if (!inode || inode->nlink == 0) co_return makeError(MetaCode::kNotFound);
    co_return std::move(*inode);
  }

  CoTryTask<DirEntryList> page(IReadOnlyTransaction &txn,
                               InodeId parent,
                               std::string_view prev,
                               int32_t limit) override {
    auto cached = co_await cache_.list(txn, parent, prev, limit, access(MetaCache::Caller::List));
    cacheHit_ &= cached && cached->hit;
    CO_RETURN_ON_ERROR(cached);
    if (!req_.status) co_return DirEntryList{std::move(cached->entries), {}, cached->more};

    std::vector<InodeId> ids;
    ids.reserve(cached->entries.size());
    for (const auto &entry : cached->entries) ids.push_back(entry.id);
    auto loaded = co_await cache_.inodes(txn,
                                         ids,
                                         std::max(1u, config().batch_stat_concurrent()),
                                         access(MetaCache::Caller::ListStatus));

    // An audit mismatch anywhere in the batch retries the operation, so check
    // every item before a page fallback can end the request.
    for (const auto &item : loaded) {
      cacheHit_ &= item && item->hit;
      CO_RETURN_ON_ERROR(item);
    }
    std::vector<Inode> inodes;
    inodes.reserve(loaded.size());
    for (size_t i = 0; i < loaded.size(); ++i) {
      auto &inode = loaded[i]->value;
      // The page and the inodes are not one snapshot: an entry whose inode is
      // gone or has changed type is most likely a name that just went away.
      // Reading the page from FDB settles it and keeps the usual diagnostics
      // for a real inconsistency.
      if (!inode || inode->getType() != cached->entries[i].type) {
        cacheHit_ = false;
        co_return co_await ListOp::page(txn, parent, prev, limit);
      }
      inodes.push_back(std::move(*inode));
    }
    co_return DirEntryList{std::move(cached->entries), std::move(inodes), cached->more};
  }

 private:
  MetaCache::Access access(MetaCache::Caller caller) const { return {caller, req_.user.uid}; }

  MetaCache &cache_;
  // Never reset: a retry's earlier FDB reads stay part of the request.
  bool cacheHit_ = true;
  bool ran_ = false;
};

MetaStore::OpPtr<ListRsp> MetaStore::list(const ListReq &req) {
  if (auto *cache = readCache()) return std::make_unique<CachedListOp>(*this, *cache, req);
  return std::make_unique<ListOp>(*this, req);
}

}  // namespace hf3fs::meta::server
