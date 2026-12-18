#include "fuse/BlobDir.h"

#include <folly/ScopeGuard.h>
#include <folly/logging/xlog.h>

#include "common/monitor/Recorder.h"
#include "common/utils/StatusCode.h"
#include "lib/api/fuse.h"

namespace hf3fs::fuse {

VirtAttrs BlobDeleteEntry::attrs() const {
  VirtAttrs attrs;
  attrs.id = vino;
  attrs.uid = dir.acl.uid.toUnderType();
  attrs.gid = dir.acl.gid.toUnderType();
  auto perm = dir.acl.perm.toUnderType();
  // Private session permissions mirror directory WRITE | EXEC at CREATE.
  attrs.mode = S_IFREG | (perm & (perm << 1) & 0222);
  attrs.entryTimeout = 0.0;
  return attrs;
}

std::shared_ptr<const BlobDeleteEntry> BlobDeleteSessionTable::bind(const meta::Inode &dir, std::string_view name) {
  auto locked = state_.lock();
  auto vino = meta::InodeId::blobDeleteEntry(locked->next++);
  auto entry = std::make_shared<const BlobDeleteEntry>(BlobDeleteEntry{vino, dir, std::string(name)});
  locked->entries.emplace(vino, Binding{entry});
  return entry;
}

std::shared_ptr<const BlobDeleteEntry> BlobDeleteSessionTable::get(meta::InodeId ino) {
  auto locked = state_.lock();
  auto it = locked->entries.find(ino);
  return it == locked->entries.end() ? nullptr : it->second.entry;
}

void BlobDeleteSessionTable::release(meta::InodeId ino, uint64_t n) {
  auto locked = state_.lock();
  auto it = locked->entries.find(ino);
  if (it != locked->entries.end()) {
    auto &refs = it->second.refs;
    if (refs < n) {
      XLOGF(DFATAL, "blob delete session release({}, {}) underflows refs {}", ino, n, refs);
      refs = 0;
    } else {
      refs -= n;
    }
    if (refs == 0) {
      locked->entries.erase(it);
    }
  }
}

std::shared_ptr<const meta::Inode> BlobPortalTable::bind(const meta::Inode &dir) {
  auto locked = dirs_.lock();
  auto &entry = (*locked)[vino(dir.id)];
  if (!entry.inode) {
    entry.inode = std::make_shared<const meta::Inode>(dir);
  }
  ++entry.refs;
  return entry.inode;
}

std::shared_ptr<const meta::Inode> BlobPortalTable::get(meta::InodeId ino, bool retain) {
  auto locked = dirs_.lock();
  auto it = locked->find(ino);
  if (it == locked->end()) {
    return nullptr;
  }
  if (retain) {
    ++it->second.refs;
  }
  return it->second.inode;
}

void BlobPortalTable::release(meta::InodeId ino, uint64_t n) {
  auto locked = dirs_.lock();
  auto it = locked->find(ino);
  if (it != locked->end()) {
    auto &refs = it->second.refs;
    if (refs < n) {
      XLOGF(DFATAL, "blob portal release({}, {}) underflows refs {}", ino, n, refs);
      refs = 0;
    } else {
      refs -= n;
    }
    if (refs == 0) {
      locked->erase(it);
    }
  }
}

bool BlobPortalTable::updateAcl(const meta::Inode &dir, SteadyTime requestedAt) {
  auto locked = dirs_.lock();
  auto it = locked->find(vino(dir.id));
  if (it == locked->end() || it->second.aclUpdatedAt > requestedAt) {
    return false;
  }
  it->second.aclUpdatedAt = requestedAt;
  if (it->second.inode->acl == dir.acl) {
    return false;
  }
  it->second.inode = std::make_shared<const meta::Inode>(dir);
  return true;
}

CoTryTask<void> BlobPutContext::setCommitMode(uint32_t mode) {
  using lib::fuse::BlobCommitMode;
  if (mode != static_cast<uint32_t>(BlobCommitMode::Auto) && mode != static_cast<uint32_t>(BlobCommitMode::Manual)) {
    co_return makeError(StatusCode::kInvalidArg, "invalid blob commit mode");
  }
  auto lock = co_await mtx.co_scoped_lock();
  if (origin == Origin::AtomicPut && mode == static_cast<uint32_t>(BlobCommitMode::Auto)) {
    co_return makeError(MetaCode::kNoPermission, "atomic put requires explicit fsync/fdatasync");
  }
  if (owner.has_value() || finalizing || sealed()) {
    co_return makeError(MetaCode::kNoPermission, "blob commit mode must be selected before writing or syncing");
  }
  manualCommit = mode == static_cast<uint32_t>(BlobCommitMode::Manual);
  co_return Void{};
}

using BlobAttr = blobdir::BlobDirectory::BlobAttr;

namespace {
// Legacy indexes report replica-local times. Pin their first nonzero observation for the
// complete version, including racing replies. A time stored in the index always wins.
void resolveMtime(BlobNameEntry::AttrCache &cache, BlobAttr &attr) {
  const auto version = attr.version();
  if (!attr.hasPersistedMtime && cache.attr && cache.attr->version() == version && cache.attr->timestamp != UtcTime{}) {
    attr.timestamp = cache.attr->timestamp;
    attr.hasPersistedMtime = cache.attr->hasPersistedMtime;
    return;
  }
  if (attr.hasPersistedMtime || cache.observedVersion != version || cache.observedTimestamp == UtcTime{}) {
    cache.observedVersion = version;
    cache.observedTimestamp = attr.timestamp;
    cache.observedPersistedMtime = attr.hasPersistedMtime;
  }
  attr.timestamp = cache.observedTimestamp;
  attr.hasPersistedMtime = cache.observedPersistedMtime;
}

// bindings alive, sampled at every bind/unbind (callers hold the table lock);
// resetWhenCollect=false: gauges hold their value between mutations
void recordBindings(size_t n) {
  static monitor::ValueRecorder blobBindings("fuse.blob.bindings", std::nullopt, /*resetWhenCollect=*/false);
  blobBindings.set(n);
}

}  // namespace

std::chrono::nanoseconds boottimeNow() { return BootClock::now().time_since_epoch(); }

void countBlobSessions(int64_t delta) {
  static monitor::CountRecorder sessions("fuse.blob.sessions", std::nullopt, /*resetWhenCollect=*/false);
  sessions.addSample(delta);
}

uint64_t BlobDirTable::observation() { return state_.lock()->revision; }

std::shared_ptr<BlobNameEntry> BlobDirTable::nameLocked(State &s,
                                                        meta::InodeId dir,
                                                        const meta::Layout &layout,
                                                        std::string_view name,
                                                        const meta::Acl &acl,
                                                        const std::optional<meta::Layout> &putDataLayout) {
  auto &entry = s.names[Key{dir, std::string(name)}];
  if (!entry) entry = std::make_shared<BlobNameEntry>(dir, layout, std::string(name), acl);
  *entry->dirAcl.lock() = acl;
  *entry->putDataLayout.lock() = putDataLayout;
  return entry;
}

BlobAttrs BlobDirTable::attrsLocked(const BlobInode &inode) {
  if (inode.publication_ == Publication::Normal) {
    const auto &cache = inode.entry->cache;
    return {cache.attr, inode.publication_, cache.needsRefresh};
  }
  // A private fd describes only its own write session, including after unlink.
  return {inode.publication_ == Publication::Revoked ? std::nullopt : std::make_optional(inode.privateAttr_),
          inode.publication_,
          false};
}

void BlobDirTable::notify(std::optional<meta::InodeId> ino) const {
  // Keep notifications during LOOKUP/GETATTR too: Linux can accept an older
  // reply first and then discard a newer reply, including its timeout=0.
  // Invalidation prevents that older reply from leaving a valid cached attr.
  if (notify_ && ino) notify_(*ino);
}

std::optional<meta::InodeId> BlobDirTable::observeLocked(State &s,
                                                         BlobNameEntry &entry,
                                                         const std::optional<BlobAttr> &attr,
                                                         uint64_t observedAt) {
  auto &cache = entry.cache;
  const bool same =
      attr && cache.attr ? cache.attr->version() == attr->version() : attr.has_value() == cache.attr.has_value();
  if (cache.revision > observedAt) {
    if (same && attr && (attr->hasPersistedMtime || cache.attr->timestamp == UtcTime{})) {
      auto observed = *attr;
      resolveMtime(cache, observed);
      const bool timeChanged = cache.attr->timestamp != observed.timestamp;
      cache.attr->timestamp = observed.timestamp;
      cache.attr->hasPersistedMtime = observed.hasPersistedMtime;
      if (timeChanged) return entry.normalVino;
    }
    if (same) return {};  // an old query cannot acknowledge a newer invalidation
    cache.needsRefresh = true;
    cache.revision = ++s.revision;
    return entry.normalVino;
  }
  auto updated = attr;
  if (updated) resolveMtime(cache, *updated);
  const bool changed = !same || cache.needsRefresh || (updated && cache.attr->timestamp != updated->timestamp);
  cache.attr = std::move(updated);
  cache.version = attr ? entry.versions->get(attr->version()) : nullptr;
  cache.needsRefresh = false;
  cache.revision = ++s.revision;
  return changed ? entry.normalVino : std::nullopt;
}

std::pair<std::shared_ptr<BlobInode>, BlobAttrs> BlobDirTable::bindObserved(
    meta::InodeId dir,
    const meta::Layout &layout,
    std::string_view name,
    const BlobAttr &attr,
    const meta::Acl &dirAcl,
    uint64_t observedAt,
    const std::optional<meta::Layout> &putDataLayout) {
  std::optional<meta::InodeId> changed;
  auto notification = folly::makeGuard([&] { notify(changed); });  // lock is released first
  auto locked = state_.lock();
  auto entry = nameLocked(*locked, dir, layout, name, dirAcl, putDataLayout);
  changed = observeLocked(*locked, *entry, attr, observedAt);
  std::shared_ptr<BlobInode> inode;
  if (entry->normalVino) {
    inode = locked->byVino.at(*entry->normalVino);
    ++inode->refs_;
  } else {
    inode = std::make_shared<BlobInode>(mintVino(), entry);
    entry->normalVino = inode->vino;
    ++entry->bindingCount;
    locked->byVino.emplace(inode->vino, inode);
    recordBindings(locked->byVino.size());
  }
  auto attrs = attrsLocked(*inode);
  // A conflicting negative observation must not hide this successful lookup/list.
  // Preserve the shared cache; needsRefresh makes the reply expire immediately.
  if (!attrs.attr && attrs.needsRefresh) {
    attrs.attr = attr;
    resolveMtime(entry->cache, *attrs.attr);
  }
  return {std::move(inode), std::move(attrs)};
}

void BlobDirTable::observe(meta::InodeId dir,
                           std::string_view name,
                           const std::optional<BlobAttr> &attr,
                           uint64_t observedAt) {
  std::optional<meta::InodeId> changed;
  auto notification = folly::makeGuard([&] { notify(changed); });
  auto locked = state_.lock();
  auto it = locked->names.find(Key{dir, std::string(name)});
  if (it != locked->names.end()) changed = observeLocked(*locked, *it->second, attr, observedAt);
}

std::shared_ptr<BlobInode> BlobDirTable::bindProvisional(meta::InodeId dir,
                                                         const meta::Layout &layout,
                                                         std::string_view name,
                                                         const Uuid &putUuid,
                                                         const meta::Acl &dirAcl,
                                                         const std::optional<meta::Layout> &putDataLayout) {
  auto locked = state_.lock();
  auto entry = nameLocked(*locked, dir, layout, name, dirAcl, putDataLayout);
  auto inode = std::make_shared<BlobInode>(mintVino(), entry, Publication::Pending, BlobAttr{0, putUuid, {}, {}});
  ++entry->bindingCount;
  locked->byVino.emplace(inode->vino, inode);
  recordBindings(locked->byVino.size());
  return inode;
}

std::shared_ptr<BlobInode> BlobDirTable::get(meta::InodeId vino) {
  auto locked = state_.lock();
  auto it = locked->byVino.find(vino);
  return it == locked->byVino.end() ? nullptr : it->second;
}

BlobAttrs BlobDirTable::attrs(const BlobInode &inode, const std::optional<BlobAttr> &observed) {
  auto locked = state_.lock();
  auto attrs = attrsLocked(inode);
  if (attrs.publication == Publication::Normal && attrs.needsRefresh && observed) {
    attrs.attr = observed;
    resolveMtime(inode.entry->cache, *attrs.attr);
  }
  return attrs;
}

blobdir::BlobDirectory::ReadHint BlobDirTable::readHint(const BlobNameEntry &entry) {
  auto locked = state_.lock();
  return {entry.cache.attr, entry.cache.needsRefresh};
}

VirtAttrBatch BlobDirTable::getChildrenAttrs(std::span<const meta::InodeId> vinos, bool retain) {
  VirtAttrBatch batch(vinos.size(), [this, retain](auto attrs) {
    if (!retain) return;
    for (const auto &attr : attrs)
      if (attr) release(attr->id, 1);
  });
  std::vector<std::pair<std::shared_ptr<BlobInode>, BlobAttrs>> snapshots(vinos.size());
  {
    auto locked = state_.lock();
    for (size_t i = 0; i < vinos.size(); ++i) {
      auto it = locked->byVino.find(vinos[i]);
      if (it == locked->byVino.end()) continue;
      auto inode = it->second;
      if (inode->publication_ != Publication::Normal || !inode->entry->cache.attr) continue;
      batch.attrs[i].emplace().id = vinos[i];
      if (retain) ++inode->refs_;
      snapshots[i] = {inode, attrsLocked(*inode)};
    }
  }
  for (size_t i = 0; i < snapshots.size(); ++i) {
    const auto &[inode, attrs] = snapshots[i];
    if (!inode) continue;
    batch.attrs[i] = blobEntryAttrs(*inode, *attrs.attr);
    if (attrs.needsRefresh) batch.attrs[i]->attrTimeout = 0;
  }
  return batch;
}

void BlobDirTable::release(meta::InodeId vino, uint64_t n) {
  auto locked = state_.lock();
  auto it = locked->byVino.find(vino);
  if (it == locked->byVino.end()) {
    XLOGF(DFATAL, "blob release({}, {}) on an unbound vino", vino, n);
    return;
  }
  auto &binding = *it->second;
  if (binding.refs_ < n) {
    XLOGF(DFATAL, "blob release({}, {}) underflows refs {}", vino, n, binding.refs_);
    binding.refs_ = 0;
  } else {
    binding.refs_ -= n;
  }
  if (!binding.refs_ && !binding.openHandles_) unbindLocked(*locked, it);
}

void BlobDirTable::openHandle(meta::InodeId vino) {
  auto locked = state_.lock();
  auto it = locked->byVino.find(vino);
  if (it == locked->byVino.end()) {
    XLOGF(DFATAL, "blob openHandle({}) on an unbound vino", vino);
    return;
  }
  ++it->second->openHandles_;
}

void BlobDirTable::closeHandle(meta::InodeId vino) {
  auto locked = state_.lock();
  auto it = locked->byVino.find(vino);
  if (it == locked->byVino.end()) return;
  auto &binding = *it->second;
  if (!binding.openHandles_) {
    XLOGF(DFATAL, "blob closeHandle({}) underflows", vino);
    return;
  }
  if (!--binding.openHandles_ && !binding.refs_) unbindLocked(*locked, it);
}

void BlobDirTable::revokePrivate(const BlobInode &inode) {
  auto locked = state_.lock();
  auto it = locked->byVino.find(inode.vino);
  if (it != locked->byVino.end() && it->second->publication_ == Publication::Pending)
    it->second->publication_ = Publication::Revoked;
}

void BlobDirTable::unbindName(meta::InodeId dir,
                              std::string_view name,
                              const Uuid &removedGeneration,
                              uint64_t observedAt) {
  std::optional<meta::InodeId> changed;
  auto notification = folly::makeGuard([&] { notify(changed); });
  auto locked = state_.lock();
  auto it = locked->names.find(Key{dir, std::string(name)});
  if (it == locked->names.end()) return;
  auto &entry = *it->second;
  if (entry.cache.revision > observedAt && entry.cache.attr &&
      entry.cache.attr->version() != blobdir::BlobVersion{removedGeneration}) {
    return;
  }
  changed = observeLocked(*locked, entry, {}, locked->revision);
}

void BlobDirTable::commitPublished(const BlobInode &inode, BlobAttr attr, uint64_t startedAt) {
  std::optional<meta::InodeId> changed, writer;
  auto notification = folly::makeGuard([&] {
    notify(changed);
    notify(writer);
  });
  auto locked = state_.lock();
  auto it = locked->byVino.find(inode.vino);
  if (it == locked->byVino.end()) return;
  auto &binding = *it->second;
  if (attr.timestamp == UtcTime{}) attr.timestamp = UtcClock::now();
  resolveMtime(binding.entry->cache, attr);
  changed = observeLocked(*locked, *binding.entry, attr, startedAt);
  if (binding.publication_ != Publication::Normal) {
    binding.publication_ = Publication::Published;
    binding.privateAttr_ = attr;
    writer = inode.vino;
  }
}

void BlobDirTable::commitSuperseded(const BlobInode &inode, const Uuid &observedBefore) {
  std::optional<meta::InodeId> changed;
  auto notification = folly::makeGuard([&] { notify(changed); });
  auto locked = state_.lock();
  auto it = locked->byVino.find(inode.vino);
  if (it == locked->byVino.end()) return;
  auto &binding = *it->second;
  if (binding.publication_ == Publication::Pending) binding.publication_ = Publication::Revoked;
  auto &cache = binding.entry->cache;
  if (!cache.attr || cache.attr->version() != blobdir::BlobVersion{observedBefore}) return;
  cache.needsRefresh = true;
  cache.revision = ++locked->revision;
  changed = binding.entry->normalVino;
}

void BlobDirTable::unbindLocked(State &s, std::unordered_map<meta::InodeId, std::shared_ptr<BlobInode>>::iterator it) {
  auto entry = it->second->entry;
  if (entry->normalVino == it->first) entry->normalVino.reset();
  s.byVino.erase(it);
  if (--entry->bindingCount == 0) s.names.erase(Key{entry->dirId, entry->name});
  recordBindings(s.byVino.size());
}

bool BlobDirTable::dirFresh(meta::InodeId dir, std::chrono::nanoseconds maxAge) {
  if (maxAge <= std::chrono::nanoseconds::zero()) {
    return false;
  }
  auto locked = liveDirs_.lock();
  auto it = locked->find(dir);
  if (it == locked->end()) {
    return false;
  }
  if (boottimeNow() - it->second > maxAge) {
    locked->erase(it);
    return false;
  }
  return true;
}

bool BlobDirTable::confirmDir(const meta::Inode &inode, std::chrono::nanoseconds requestedAt) {
  // Meta stat-by-id may successfully return an already deleted inode.
  if (!inode.isBlobDir() || inode.nlink == 0) {
    invalidateDir(inode.id);
    return false;
  }
  auto locked = liveDirs_.lock();
  auto it = locked->find(inode.id);
  if (it == locked->end()) {
    locked->set(inode.id, requestedAt);
  } else {
    // Concurrent stat replies may arrive in reverse order.
    it->second = std::max(it->second, requestedAt);
  }
  return true;
}

void BlobDirTable::invalidateDir(meta::InodeId dir) { liveDirs_.lock()->erase(dir); }

VirtAttrs blobEntryAttrs(const BlobInode &inode, const blobdir::BlobDirectory::BlobAttr &attr) {
  auto acl = *inode.entry->dirAcl.lock();
  VirtAttrs attrs;
  attrs.id = inode.vino;
  // 0444 plus the directory's write bits: replace/delete authority is the
  // directory Acl, enforced against this same snapshot - by the kernel on
  // default_permissions mounts, by checkBlobAcl otherwise; the
  // put-only "no in-place writes" rule is the open path's business, not the
  // mode's
  attrs.mode = S_IFREG | 0444 | (acl.perm.toUnderType() & 0222);
  attrs.uid = acl.uid.toUnderType();
  attrs.gid = acl.gid.toUnderType();
  attrs.length = attr.length;
  attrs.chunkSize = attr.dataLayoutOr(inode.entry->layout).chunkSize.u32();
  attrs.mtime = attr.timestamp;
  return attrs;
}

}  // namespace hf3fs::fuse
