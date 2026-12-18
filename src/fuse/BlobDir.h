#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <folly/Hash.h>
#include <folly/Synchronized.h>
#include <folly/container/EvictingCacheMap.h>
#include <folly/experimental/coro/Baton.h>
#include <folly/experimental/coro/Mutex.h>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "client/blobdir/BlobDirectory.h"
#include "client/blobdir/PutSession.h"
#include "common/utils/Result.h"
#include "common/utils/UtcTime.h"
#include "fbs/meta/Schema.h"
#include "fuse/virt/VirtNode.h"

namespace hf3fs::fuse {

// CLOCK_BOOTTIME as a duration since boot: the clock for every blob liveness
// judgement (put age cap, directory freshness window) - it keeps
// running across suspend, which CLOCK_MONOTONIC / steady_clock do not
std::chrono::nanoseconds boottimeNow();

// Unsealed put sessions, counted independently of the directory cache.
void countBlobSessions(int64_t delta);

// Own the real addressing/ACL snapshot independently of the normal inode
// cache. Lookup and opendir each hold one credit; forget/releasedir return it.
// Requests take a shared snapshot so reclamation cannot invalidate in-flight IO.
class BlobPortalTable {
 public:
  explicit BlobPortalTable(meta::InodeId::VirtTag tag)
      : tag_(tag) {}
  meta::InodeId vino(meta::InodeId dir) const {
    meta::InodeId::virtCheck(!dir.isVirt(), "blob portal needs a real directory id");
    return meta::InodeId::makeVirt(tag_, dir.u64());
  }
  std::shared_ptr<const meta::Inode> bind(const meta::Inode &dir);
  std::shared_ptr<const meta::Inode> get(meta::InodeId ino, bool retain = false);
  void release(meta::InodeId ino, uint64_t n);
  // Only real meta observations update ACLs; bind must not replay an old snapshot.
  bool updateAcl(const meta::Inode &dir, SteadyTime requestedAt);

 private:
  const meta::InodeId::VirtTag tag_;
  struct Entry {
    std::shared_ptr<const meta::Inode> inode;
    uint64_t refs = 0;
    SteadyTime aclUpdatedAt{};
  };
  folly::Synchronized<std::unordered_map<meta::InodeId, Entry>, std::mutex> dirs_;
};

// A private delete session addresses a real {directory, name}, independent of
// the portal's lifetime. Its attributes describe the CREATE-time snapshot.
struct BlobDeleteEntry {
  meta::InodeId vino;
  meta::Inode dir;
  std::string name;

  VirtAttrs attrs() const;
};

class BlobDeleteSessionTable {
 public:
  // CREATE owns one lookup and one open credit; no parent credit is needed.
  std::shared_ptr<const BlobDeleteEntry> bind(const meta::Inode &dir, std::string_view name);
  std::shared_ptr<const BlobDeleteEntry> get(meta::InodeId ino);
  void release(meta::InodeId ino, uint64_t n);

 private:
  struct Binding {
    std::shared_ptr<const BlobDeleteEntry> entry;
    uint64_t refs = 2;
  };
  struct State {
    uint64_t next = 1;
    std::unordered_map<meta::InodeId, Binding> entries;
  };
  folly::Synchronized<State, std::mutex> state_;
};

struct BlobDeleteFileHandle : VirtFileHandle {
  std::shared_ptr<const BlobDeleteEntry> entry;
  flat::UserInfo ui;
  // Serializes commits, including their completion notification. No data buffers
  // are acquired, so holding this mutex across deletion cannot block put staging.
  folly::coro::Mutex mtx;
  std::optional<Result<Void>> result;
};

// One put session owned by a write-open handle; dup/fork reuse that
// handle. Commit authority follows the session owner model: the lock_owner of
// the first write owns the session. Any fsync commits; the owner's flush commits
// in AUTO mode and aborts in MANUAL. AUTO zero-write flush publishes an empty
// generation without sealing the handle; the first write starts a replacement.
// Release never commits.
struct BlobPutContext {
  enum class Origin { Create, ReplaceOpen, AtomicPut };
  explicit BlobPutContext(blobdir::BlobDirectory::PutSession session,
                          Origin origin = Origin::Create,
                          bool enableCommitMarker = false)
      : session(std::move(session)),
        origin(origin),
        enableCommitMarker(enableCommitMarker),
        manualCommit(origin == Origin::AtomicPut) {}

  // Serializes read/write/flush/fsync/release and guards the fields below. Not
  // held across data commit/abort: the runner flips `finalizing` under the lock and
  // finishes with the lock released. This is load-bearing for
  // deadlock freedom, not just latency — readers/writers take this lock while holding
  // a leased buffer of the fuse RDMA pool, and the commit waits on that same
  // pool for its staging; a commit waiting for the pool while holding the lock
  // closes a buffer → mtx → buffer cycle (BlobFileNode.cc). The zero-write AUTO
  // commit holds this lock instead: it never leases a staging buffer, so writes
  // can safely wait and continue after the empty generation is published.
  // The lock-free reads this permits are safe by the latch, not by luck: every
  // write to poison/owner/firstWriteBoottime happens under the lock and only
  // while `finalizing` is false (reads/writes reject finalizing first), so
  // once the runner has flipped `finalizing` those fields are frozen and
  // commitPut/abortAndSeal may read them and call `session` without the lock.
  folly::coro::Mutex mtx;
  blobdir::BlobDirectory::PutSession session;

  // Empty while writing. Engaged = sealed (committed, failed or abandoned),
  // holding the outcome: flushes replay it; fsync also rejects a successful
  // abort (close success must never masquerade as a successful publication).
  // Further writes get EPERM (a seal is final, cf. F_SEAL_WRITE).
  std::optional<Result<Void>> finalResult;
  const Origin origin;
  // Open-time snapshot, also used by the replacement after an empty publication.
  const bool enableCommitMarker;
  bool manualCommit = false;
  // An AUTO zero-write flush successfully completed its empty commit. With no
  // owner, session still holds that closed empty put; the first write replaces
  // it with a fresh replacement session. Published E survives a failed continuation.
  bool emptyPublished = false;
  bool aborted = false;
  // The finalization handoff: one flush/fsync becomes the runner, sets `finalizing`
  // and seals the session's fate with the lock released — writes observe it
  // and are rejected (they can only lose the race to the commit point), later
  // syncs wait on `finalDone` (posted once, at the seal) and replay the result.
  // Exactly one of {open, finalizing, sealed} holds; only the runner touches
  // `session` while finalizing. Release can also become an abort runner.
  bool finalizing = false;
  folly::coro::Baton finalDone;
  // the session owner: the lock_owner of the first write; nullopt = no write
  // yet. Non-owner writes are rejected, non-owner flushes are no-ops
  std::optional<uint64_t> owner;
  // CLOCK_BOOTTIME at the first write: the session age cap must keep
  // counting across suspend, which CLOCK_MONOTONIC does not
  std::chrono::nanoseconds firstWriteBoottime{0};
  // a failed write poisons the session: further writes are rejected with the
  // recorded error and the commit points seal failed with it
  std::optional<Status> poison;

  bool sealed() const { return finalResult.has_value(); }

  // Locks the session; mode is immutable after the first write or finalization.
  // Publishing E alone does not freeze the policy for the later replacement W.
  CoTryTask<void> setCommitMode(uint32_t mode);

  // Only call under mtx after sealed(), or after awaiting finalDone (immutable).
  Result<Void> syncResult(bool isFsync) const {
    if (isFsync && aborted && !finalResult->hasError()) {
      return makeError(MetaCode::kNoPermission, "blob put aborted at close");
    }
    return *finalResult;
  }
};

// One logical name. Mutable metadata is protected by BlobDirTable's mutex;
// readers of the normal inode share the version registry; private writes do not.
struct BlobNameEntry {
  const meta::InodeId dirId;
  const meta::Layout layout;  // the index layout
  const std::string name;
  folly::Synchronized<meta::Acl, std::mutex> dirAcl;
  // The directory's data layout for new puts (BlobDirectory::putDataLayout), refreshed
  // with dirAcl on every bind. A stale value is safe: data layouts are append-only.
  folly::Synchronized<std::optional<meta::Layout>, std::mutex> putDataLayout;
  const std::shared_ptr<blobdir::ReadVersions> versions = std::make_shared<blobdir::ReadVersions>();
  struct AttrCache {
    std::optional<blobdir::BlobDirectory::BlobAttr> attr;  // null = absent
    // Remember the first nonzero fallback mtime for (putUuid, seq), even for a reply
    // racing cache invalidation. A new version replaces this observation, and a
    // persisted mtime takes precedence over a fallback for the same version.
    blobdir::BlobVersion observedVersion;
    UtcTime observedTimestamp{};
    bool observedPersistedMtime = false;
    std::shared_ptr<blobdir::ReadVersion> version;
    uint64_t revision = 0;
    bool needsRefresh = true;
  } cache;
  std::optional<meta::InodeId> normalVino;
  size_t bindingCount = 0;

  BlobNameEntry(meta::InodeId dir, meta::Layout layout, std::string name, meta::Acl acl)
      : dirId(dir),
        layout(std::move(layout)),
        name(std::move(name)),
        dirAcl(acl) {}
};

// Stable kernel identity, also held directly by open handles. Publication is the
// sole representation of private-write lifecycle; it never describes read stale.
struct BlobInode {
  enum class Publication { Normal, Pending, Published, Revoked };
  const meta::InodeId vino;
  const std::shared_ptr<BlobNameEntry> entry;
  BlobInode(meta::InodeId vino,
            std::shared_ptr<BlobNameEntry> entry,
            Publication publication = Publication::Normal,
            blobdir::BlobDirectory::BlobAttr attr = {0, Uuid::zero(), {}, {}})
      : vino(vino),
        entry(std::move(entry)),
        publication_(publication),
        privateAttr_(attr) {}

 private:
  friend class BlobDirTable;
  Publication publication_;
  blobdir::BlobDirectory::BlobAttr privateAttr_;
  uint64_t refs_ = 1;
  uint32_t openHandles_ = 0;
};

// A small value copy for attribute replies. No heap allocation or inode ownership.
struct BlobAttrs {
  std::optional<blobdir::BlobDirectory::BlobAttr> attr;
  BlobInode::Publication publication;
  bool needsRefresh;
};

struct BlobVirtFileHandle : VirtFileHandle {
  const std::shared_ptr<BlobInode> inode;
  const std::unique_ptr<BlobPutContext> put;
  const flat::UserInfo ui;
  const std::unique_ptr<blobdir::BlobDirectory::ReadSession> reader;
  std::shared_ptr<blobdir::ReadVersion> putReadVersion;

  BlobVirtFileHandle(std::shared_ptr<BlobInode> inode,
                     std::unique_ptr<BlobPutContext> put,
                     flat::UserInfo ui,
                     std::unique_ptr<blobdir::BlobDirectory::ReadSession> reader = {})
      : inode(std::move(inode)),
        put(std::move(put)),
        ui(std::move(ui)),
        reader(std::move(reader)) {
    directIo = true;
    keepCache = false;
    parallelDirectWrites = false;
  }
};

// Kernel credits and open handles own bindings. Normal bindings survive name
// deletion and version changes, and are reclaimed only when both counts are zero.
class BlobDirTable {
 public:
  using BlobAttr = blobdir::BlobDirectory::BlobAttr;
  explicit BlobDirTable(size_t liveDirCapacity = 64 * 1024, std::function<void(meta::InodeId)> notify = {})
      : notify_(std::move(notify)),
        liveDirs_(
            folly::EvictingCacheMap<meta::InodeId, std::chrono::nanoseconds>(std::max(liveDirCapacity, size_t{1}))) {}

  // Capture before lookup/list/commit IO, even when a name has no local binding.
  uint64_t observation();
  // The inode and reply attributes are captured under the same lock.
  std::pair<std::shared_ptr<BlobInode>, BlobAttrs> bindObserved(meta::InodeId dir,
                                                                const meta::Layout &layout,
                                                                std::string_view name,
                                                                const BlobAttr &attr,
                                                                const meta::Acl &dirAcl,
                                                                uint64_t observedAt,
                                                                const std::optional<meta::Layout> &putDataLayout = {});
  std::shared_ptr<BlobInode> bindProvisional(meta::InodeId dir,
                                             const meta::Layout &layout,
                                             std::string_view name,
                                             const Uuid &putUuid,
                                             const meta::Acl &dirAcl,
                                             const std::optional<meta::Layout> &putDataLayout = {});
  std::shared_ptr<BlobInode> get(meta::InodeId vino);
  // A successful query can answer a conflicted normal inode without publishing
  // its observation into the shared cache. Such replies have needsRefresh=true.
  BlobAttrs attrs(const BlobInode &inode, const std::optional<BlobAttr> &observed = std::nullopt);
  blobdir::BlobDirectory::ReadHint readHint(const BlobNameEntry &entry);
  void observe(meta::InodeId dir, std::string_view name, const std::optional<BlobAttr> &attr, uint64_t observedAt);

  VirtAttrBatch getChildrenAttrs(std::span<const meta::InodeId> vinos, bool retain);
  void release(meta::InodeId vino, uint64_t n);
  void openHandle(meta::InodeId vino);
  void closeHandle(meta::InodeId vino);
  void revokePrivate(const BlobInode &inode);
  void unbindName(meta::InodeId dir, std::string_view name, const Uuid &removedGeneration, uint64_t observedAt);
  void commitPublished(const BlobInode &inode, BlobAttr attr, uint64_t startedAt);
  void commitSuperseded(const BlobInode &inode, const Uuid &observedBefore);

  bool dirFresh(meta::InodeId dir, std::chrono::nanoseconds maxAge);
  bool confirmDir(const meta::Inode &inode, std::chrono::nanoseconds requestedAt);
  void invalidateDir(meta::InodeId dir);

 private:
  struct Key {
    meta::InodeId dir;
    std::string name;
    bool operator==(const Key &o) const { return dir == o.dir && name == o.name; }
  };
  struct KeyHash {
    size_t operator()(const Key &k) const { return folly::hash::hash_combine(k.dir, std::hash<std::string>{}(k.name)); }
  };
  using Publication = BlobInode::Publication;
  struct State {
    uint64_t revision = 0;
    std::unordered_map<meta::InodeId, std::shared_ptr<BlobInode>> byVino;
    std::unordered_map<Key, std::shared_ptr<BlobNameEntry>, KeyHash> names;
  };
  std::shared_ptr<BlobNameEntry> nameLocked(State &s,
                                            meta::InodeId dir,
                                            const meta::Layout &layout,
                                            std::string_view name,
                                            const meta::Acl &acl,
                                            const std::optional<meta::Layout> &putDataLayout);
  static BlobAttrs attrsLocked(const BlobInode &inode);
  static std::optional<meta::InodeId> observeLocked(State &s,
                                                    BlobNameEntry &entry,
                                                    const std::optional<BlobAttr> &attr,
                                                    uint64_t observedAt);
  static void unbindLocked(State &s, std::unordered_map<meta::InodeId, std::shared_ptr<BlobInode>>::iterator it);
  meta::InodeId mintVino() { return meta::InodeId::blobEntry(nextSeq_.fetch_add(1, std::memory_order_relaxed)); }
  void notify(std::optional<meta::InodeId> ino) const;
  const std::function<void(meta::InodeId)> notify_;
  std::atomic<uint64_t> nextSeq_{1};
  folly::Synchronized<State, std::mutex> state_;
  folly::Synchronized<folly::EvictingCacheMap<meta::InodeId, std::chrono::nanoseconds>, std::mutex> liveDirs_;
};

// Synthesize permissions from the parent ACL and content attributes from the caller's snapshot.
VirtAttrs blobEntryAttrs(const BlobInode &inode, const blobdir::BlobDirectory::BlobAttr &attr);

}  // namespace hf3fs::fuse
