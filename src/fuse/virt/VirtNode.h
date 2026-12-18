#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <sys/stat.h>
#include <sys/types.h>
#include <utility>
#include <vector>

#include "common/utils/Coroutine.h"
#include "common/utils/Result.h"
#include "common/utils/UtcTime.h"
#include "fbs/meta/Schema.h"

namespace hf3fs::storage::client {
class IOBuffer;
}  // namespace hf3fs::storage::client

namespace hf3fs::fuse {
struct DirHandle;

// The process behind a request, as the kernel reports it in the daemon's pid
// and user namespaces, before any root user mapping.
struct VirtCaller {
  pid_t tgid = 0;  // 0 when the caller is not visible in the daemon's pid namespace
  pid_t tid = 0;
  uid_t uid = 0;
};

// A virtual inode, stated exactly as the kernel will be told - nothing more.
// Virtual entries never fabricate a meta::Inode, so no invented fields
// (layouts, link counts, parent ids) exist to leak into code paths that
// treat them as real inodes.
struct VirtAttrs {
  meta::InodeId id;
  mode_t mode = 0;  // type bits + permissions (S_IFDIR / S_IFLNK / S_IFREG | perm)
  uid_t uid = 0;
  gid_t gid = 0;
  std::string target;   // symlink target, empty otherwise; also a symlink's st_size
  uint64_t length = 0;  // S_IFREG only: st_size
  // S_IFREG only: reported as st_blksize - a blob entry states its directory
  // layout's chunkSize. 0 = unstated: st_blksize stays 0. st_blocks is always
  // the length in 512-byte units, like a regular file without physicalSize.
  uint32_t chunkSize = 0;
  // reported as atime/mtime/ctime alike; zero = "no timestamp", shown as the
  // fixed time the virtual tree has always shown
  UtcTime mtime{};
  // per-reply timeout overrides for entry replies; nullopt = the global
  // config (the pre-existing behavior of every node)
  std::optional<double> entryTimeout{};
  std::optional<double> attrTimeout{};

  bool isDirectory() const { return S_ISDIR(mode); }
  bool isSymlink() const { return S_ISLNK(mode); }
  bool isFile() const { return S_ISREG(mode); }
};

VirtAttrs makeVirtDir(meta::InodeId id, uint32_t perm);
VirtAttrs makeVirtSymlink(meta::InodeId id, std::string target, uint32_t perm, uint32_t uid = 0, uint32_t gid = 0);

// Both readdir flavors take names, ids and types from this snapshot.
// READDIRPLUS obtains current attributes separately through getChildrenAttrs().
struct VirtEntry {
  std::string name;
  VirtAttrs attrs;
};
// a listing snapshot. a node may hand out a snapshot that owns per-entry
// state (e.g. lookup references, see the accounting contract below) via a
// custom deleter; consumers just hold the pointer for as long as they page it
using VirtEntries = std::shared_ptr<std::vector<VirtEntry>>;

// A batch of current attributes, in request order. A missing inode has no
// attributes and owns no credit. With retain=true, each successful item owns
// one lookup credit (including repeated ids), acquired with its state lookup.
// With retain=false the batch owns no lookup references.
// Until a successful reply transfers all credits to the kernel, destruction
// returns them: batch errors, packing failures and failed replies cannot leak.
class VirtAttrBatch {
 public:
  using Items = std::vector<std::optional<VirtAttrs>>;
  using Releaser = std::function<void(std::span<const std::optional<VirtAttrs>>)>;

  explicit VirtAttrBatch(size_t count, Releaser releaser = {})
      : attrs(count),
        releaser_(std::move(releaser)) {}
  VirtAttrBatch(const VirtAttrBatch &) = delete;
  VirtAttrBatch &operator=(const VirtAttrBatch &) = delete;
  VirtAttrBatch(VirtAttrBatch &&other) noexcept
      : attrs(std::move(other.attrs)),
        releaser_(std::exchange(other.releaser_, {})) {}
  VirtAttrBatch &operator=(VirtAttrBatch &&other) noexcept {
    if (this != &other) {
      release();
      attrs = std::move(other.attrs);
      releaser_ = std::exchange(other.releaser_, {});
    }
    return *this;
  }
  ~VirtAttrBatch() { release(); }

  void transferToKernel() { releaser_ = {}; }

  Items attrs;

 private:
  void release() {
    if (releaser_) {
      releaser_(attrs);
    }
  }
  Releaser releaser_;
};

// Per-open state of a virtual file, minted by open/create and owned by the
// fuse FileHandle. What lives behind it is the serving node's business; the
// fuse handlers only carry it between the node's data-plane hooks and copy
// the open flags below into the kernel reply.
struct VirtFileHandle {
  virtual ~VirtFileHandle() = default;
  bool directIo = true;
  bool keepCache = false;
  bool parallelDirectWrites = false;
};

// The operation interface of virtual inodes.
//
// A VirtNode serves a *category* of inodes and is the sole authority for
// them. There are two dispatch layers, each with its own id addressing:
//  - tag dispatch: a virtual inode id encodes its serving node in its tag
//    nibble (the layout lives in fbs/meta/Common.h, the dispatch in
//    virtNodeOf in fuse/virt/VirtTree.cc), and every question about such an
//    id - including the dirs the node is exposed as (payload 0 of its tag) -
//    is answered by the node's own getattr;
//  - content dispatch: a *real* meta
//    inode may be claimed by content (virtNodeOfInode), in which case the
//    claiming node serves the directory's content operations (lookup / list /
//    create / unlink) addressed by the real parent id, while
//    the directory's own identity operations stay on the normal meta path.
// A node may serve several directories (content dispatch does), so the
// directory-content operations all carry the parent id.
//
// What a node stores to answer is its own business: an authority table
// (IovTable, UserConfig, RmRfNode's one-shots), a constant (the version
// symlink), or nothing but code. Ids may appear in the directory tree at
// several places or nowhere at all (rm-rf's one-shot reply symlinks). Parent
// directories keep only dentries - (name, id) pairs (see StaticVirtDir) -
// and ask the serving node for attributes. Nothing about virtual inodes
// lives outside the nodes - in particular not in FuseClients::inodes, which
// holds real meta inodes only.
//
// LOOKUP REFERENCE ACCOUNTING (nodes keeping per-entry state only; a no-op
// for stateless nodes). The credit side is built into the hook semantics, in
// line with the add_entry pre-credit convention of the real-inode path:
//  - lookup / create: success = the kernel will hold one lookup reference of
//    the returned id (fuse_reply_entry / fuse_reply_create each count one);
//    the node pre-credits it before returning. Failed LOOKUP/CREATE delivery
//    returns the credit via the child's forget hook; CREATE also releases its
//    undelivered handle. Other entry-reply paths retain their existing accounting.
//  - list: the snapshot itself holds one reference per entry, returned by
//    the snapshot's destructor (custom deleter). The snapshot lives on the
//    DirHandle, so the references pin every listed binding until the handle
//    is released - including snapshots discarded by losing the
//    ensureVirtEntries compare-exchange race.
//  - getChildrenAttrs / readdirplus: after selecting a page that fits, the handler
//    calls the listing node's getChildrenAttrs(retain=true). Each success owns
//    one extra credit in a VirtAttrBatch; missing/invalid entries own none
//    and are emitted with nodeid 0. A successful reply transfers the credits
//    to the kernel, otherwise batch destruction returns them. Nonzero ids
//    retain attribute caching but use entry_timeout 0, so names must be
//    revalidated. No separate handler-side retain is needed.
//  - forget(ino, n) settles n credits. A binding whose credits hit zero (and
//    with no open file handle) may be dropped; forgets and snapshot
//    destructions arrive in any order without underflow (a delivered entry
//    holds >= 2 credits, each side returns its own).
//
// Every operation is a coroutine returning a Result, so implementations are
// free to do RPCs - but nodes never see the fuse request or send replies,
// the fuse handlers own all of that. The one fuse-adjacent thing a node may
// do is invalidate kernel caches (notify_inval_*) for dentries it knows
// went stale. Everything not overridden keeps the default "not supported"
// behavior.
class VirtNode {
 public:
  virtual ~VirtNode() = default;

  // defaults: kNotFound (-> ENOENT)
  virtual CoTryTask<VirtAttrs> lookup(meta::InodeId parent, const std::string &name, const meta::UserInfo &ui);
  // the attributes of `ino`, regenerated per request or from the node's own
  // state; symlink targets ride along in VirtAttrs::target, so there is no
  // separate readlink. defaults: kNotFound
  virtual CoTryTask<VirtAttrs> getattr(meta::InodeId ino, const meta::UserInfo &ui);
  // Current attributes for ids from this node's list(), in input order.
  // Child-node routing belongs to the listing node, not the fuse handler.
  // retain is explicit: false leaves
  // reference counts unchanged; true owns one credit per success (above).
  // The default calls getattr per id, for nodes serving their own listed
  // children without per-entry reference state. Other directories override;
  // stateful listings acquire attributes and credits under the same lock.
  // kNotFound is a missing item; other failures fail the batch. Never bind
  // an unknown id or rediscover a missing inode from an old list snapshot.
  virtual CoTryTask<VirtAttrBatch> getChildrenAttrs(std::span<const meta::InodeId> inos,
                                                    const meta::UserInfo &ui,
                                                    bool retain);
  // List the directory `ino` served by this node. Must not return "." or
  // ".."; the fuse handlers consume every listed entry without special cases.
  // Defaults: empty listing.
  virtual CoTryTask<VirtEntries> list(meta::InodeId ino, const meta::UserInfo &ui);

  // create an entry via symlink, returning the attrs the entry reply should
  // carry. defaults: kNoPermission (-> EPERM)
  virtual CoTryTask<VirtAttrs> symlink(meta::InodeId parent,
                                       const std::string &link,
                                       const std::string &name,
                                       const meta::UserInfo &ui,
                                       const VirtCaller &caller);
  // defaults: kNoPermission (-> EPERM)
  virtual CoTryTask<void> unlink(meta::InodeId parent, const std::string &name, const meta::UserInfo &ui);
  virtual CoTryTask<void> renameInto(meta::InodeId srcParent,
                                     const std::string &srcName,
                                     const std::string &dstName,
                                     const meta::UserInfo &ui);

  // partial setattr support (content-dispatched files may accept some
  // classes, see the blob node). defaults: kNoPermission
  virtual CoTryTask<VirtAttrs> setattr(meta::InodeId ino, const struct stat &attr, int toSet, const meta::UserInfo &ui);

  /* the data plane. open/create capture everything a later read/write/sync
     needs (including the caller's UserInfo) inside the returned handle;
     read/write follow the storage client convention that `data` points into
     `buffer`'s registered memory, the handlers own the buffer lease. */

  // open the virtual file `ino`. defaults: kNoPermission
  virtual CoTryTask<std::unique_ptr<VirtFileHandle>> open(meta::InodeId ino, int flags, const meta::UserInfo &ui);
  // create + open `name` under the claimed directory `parent` (content
  // dispatch). pre-credits one lookup reference of the returned id (see the
  // accounting contract above). defaults: kNoPermission
  virtual CoTryTask<std::pair<VirtAttrs, std::unique_ptr<VirtFileHandle>>> create(meta::InodeId parent,
                                                                                  const std::string &name,
                                                                                  mode_t mode,
                                                                                  int flags,
                                                                                  const meta::UserInfo &ui);
  // read/write [off, off+len) through the open handle; return bytes done.
  // `lockOwner` is the kernel's per-open-file-table identity riding the WRITE
  // request (FUSE_WRITE_LOCKOWNER). defaults: kNoPermission
  virtual CoTryTask<uint64_t> read(VirtFileHandle &fh,
                                   uint64_t off,
                                   uint8_t *data,
                                   uint64_t len,
                                   storage::client::IOBuffer *buffer);
  virtual CoTryTask<uint64_t> write(VirtFileHandle &fh,
                                    uint64_t off,
                                    const uint8_t *data,
                                    uint64_t len,
                                    storage::client::IOBuffer *buffer,
                                    uint64_t lockOwner);
  // flush (isFsync = false, lockOwner from the FLUSH request) and fsync
  // (isFsync = true; FUSE_FSYNC carries no lock owner, callers pass 0)
  // share this hook. The shared status-code mapping converts kNotImplemented to
  // EOPNOTSUPP, avoiding connection-wide fsync disabling. Default: kNoPermission.
  virtual CoTryTask<void> sync(VirtFileHandle &fh, bool isFsync, uint64_t lockOwner);
  // Input-only handle controls. The handler owns FUSE replies; nodes validate
  // their command/payload and keep all per-open policy here. Default: ENOTSUP.
  virtual CoTryTask<void> ioctl(VirtFileHandle &fh, unsigned int cmd, std::span<const char> input);
  // The callback owns a kernel poll subscription; retain it until notification or release.
  virtual CoTryTask<unsigned> poll(VirtFileHandle &fh, std::function<int()> notify);
  // last close of the open handle; never an error. defaults: no-op
  virtual CoTask<void> release(meta::InodeId ino, VirtFileHandle &fh);

  // the kernel returned `n` lookup references of `ino` and won't use the id
  // again until it is looked up anew; only nodes keeping per-entry state need
  // to care (rm-rf's one-shot symlinks, the blob binding table). defaults: no-op
  virtual CoTask<void> forget(meta::InodeId ino, uint64_t n);

  // the rm-rf dir: its entries are one-shot command results rather than real
  // dentries, so after replying the handler tells the kernel to drop the
  // entry again
  virtual bool isRmRf() const { return false; }

  // dir handle hooks, defaults: no-op (iovs uses them for owner bookkeeping)
  virtual CoTask<void> opendir(DirHandle &dh);
  virtual CoTask<void> releasedir(DirHandle &dh);
};
}  // namespace hf3fs::fuse
