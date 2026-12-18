#pragma once

#include <array>
#include <cstdint>
#include <fcntl.h>
#include <folly/logging/xlog.h>
#include <functional>
#include <optional>
#include <string>
#include <type_traits>
#include <vector>

#include "common/app/ClientId.h"
#include "common/app/NodeId.h"
#include "common/serde/Serde.h"
#include "common/serde/Service.h"
#include "common/utils/Result.h"
#include "common/utils/Status.h"
#include "common/utils/StrongType.h"
#include "common/utils/Uuid.h"
#include "fbs/core/user/User.h"
#include "fbs/meta/Common.h"
#include "fbs/meta/Schema.h"
#include "fbs/mgmtd/MgmtdTypes.h"

#define META_SERVICE_VERSION 1

#define CHECK_SESSION(session)             \
  do {                                     \
    if (!session.has_value()) {            \
      return INVALID(#session " not set"); \
    }                                      \
    if (!session->valid()) {               \
      return INVALID(#session " invalid"); \
    }                                      \
  } while (0)

// Bounds every time a request carries, so that meta's +1us and granularity arithmetic cannot overflow.
#define CHECK_TIME(time)                                                                         \
  do {                                                                                           \
    constexpr int64_t kMaxTimeUs = int64_t(1) << 62;                                             \
    if (time && (time->toMicroseconds() > kMaxTimeUs || time->toMicroseconds() < -kMaxTimeUs)) { \
      return INVALID(#time " out of range");                                                     \
    }                                                                                            \
  } while (0)

namespace hf3fs::meta {

// A capability tells Meta that the client understands some inode state, so Meta can
// reject or convert that state for clients lacking it. The writer credential predates
// capabilities and has none: legacy clients already use it to complete O_TRUNC.
enum class ClientFeature : uint8_t {
  ProgressiveStripeLayout = 1u << 0,
  // Understands File::Flags::kLazyEof. Legacy clients still read the anchor as length.
  LazyEof = 1u << 1,
  // Addresses blob data by BlobDirInfo::dataLayouts and per-blob data layouts. Legacy clients
  // check no blob format version and would address data by the index layout.
  BlobDirDataLayout = 1u << 2,
  // Decodes InodeData::Special. Legacy clients fail to decode a whole response holding one.
  SpecialInode = 1u << 3,
  // Reads blob index format >= 2 with a UUID and sequence in the storage ETag. Not checked
  // yet: before the first format-2 write, a directory-level flag will require it in
  // ReqBase::checkInodeFeatures, as BlobDirDataLayout does for dataLayouts.
  BlobDirVersionedETagRead = 1u << 4,
};
inline constexpr uint8_t kSupportedClientFeatures =
    uint8_t(ClientFeature::ProgressiveStripeLayout) | uint8_t(ClientFeature::LazyEof) |
    uint8_t(ClientFeature::BlobDirDataLayout) | uint8_t(ClientFeature::SpecialInode) |
    uint8_t(ClientFeature::BlobDirVersionedETagRead);

struct ReqBase {
  SERDE_STRUCT_FIELD(user, UserInfo{});
  SERDE_STRUCT_FIELD(client, ClientId::localZero());
  SERDE_STRUCT_FIELD(forward, flat::NodeId(0));
  SERDE_STRUCT_FIELD(uuid, Uuid::zero());
  // Untrusted address supplied in the request, retained for audit comparison.
  SERDE_STRUCT_FIELD(clientIp, std::string());
  // Client-understood layout/protocol features. Absent on legacy requests => zero.
  // Set explicitly at the client send boundary, never default to the server's capabilities.
  // Forwarding must preserve the original client's mask.
  SERDE_STRUCT_FIELD(clientFeatures, uint8_t(0));

 public:
  // Server-local socket peer, never serialized. Reset at every RPC ingress,
  // including requests claiming to be forwarded. Empty without a transport.
  std::string peerIp;

  // set client id in unittest
  static std::optional<ClientId> &currentClientId() {
    static std::optional<ClientId> clientId;
    return clientId;
  }

  ReqBase(UserInfo user = {}, Uuid uuid = Uuid::zero())
      : user(std::move(user)),
        uuid(uuid) {
    if (currentClientId()) {
      client = *currentClientId();
    }
  }

  Result<Void> checkLayoutFeatures(const Layout &layout) const {
    if (!layout.progressiveStripeDisabled() && (layout.stripeQuotaChunks || layout.stripeGrowthFactor) &&
        !(clientFeatures & uint8_t(ClientFeature::ProgressiveStripeLayout))) {
      return makeError(StatusCode::kNotSupported, "client lacks ProgressiveStripeLayout feature");
    }
    return Void{};
  }

  // Only file data layouts require mapping support. Directory layouts are templates;
  // returning or inheriting them must not block legacy namespace operations. Lazy
  // EOF is deliberately readable by legacy clients as an anchor. A blob directory
  // with data layouts is the exception: its layout addresses objects directly.
  Result<Void> checkInodeFeatures(const Inode &inode) const {
    if (inode.isFile()) {
      RETURN_ON_ERROR(checkLayoutFeatures(inode.asFile().layout));
      if (inode.asFile().secondaryLayout) RETURN_ON_ERROR(checkLayoutFeatures(*inode.asFile().secondaryLayout));
    }
    if (inode.isBlobDir() && !inode.asDirectory().blobDir->dataLayouts.empty() &&
        !(clientFeatures & uint8_t(ClientFeature::BlobDirDataLayout))) {
      return makeError(StatusCode::kNotSupported, "client lacks BlobDirDataLayout feature");
    }
    if (inode.isSpecial() && !(clientFeatures & uint8_t(ClientFeature::SpecialInode))) {
      return makeError(StatusCode::kNotSupported, "client lacks SpecialInode feature");
    }
    return Void{};
  }

  template <typename T>
  Result<Void> checkInodeFeatures(const std::optional<T> &inode) const {
    return inode ? checkInodeFeatures(*inode) : Result<Void>(Void{});
  }
  template <typename T>
  Result<Void> checkInodeFeatures(const Result<T> &inode) const {
    return inode ? checkInodeFeatures(*inode) : Result<Void>(Void{});
  }
  template <typename Rsp>
  Result<Void> checkResponseFeatures(const Rsp &rsp) const {
    if constexpr (requires { rsp.stat; }) RETURN_ON_ERROR(checkInodeFeatures(rsp.stat));
    if constexpr (requires { rsp.inodes; }) {
      for (const auto &inode : rsp.inodes) RETURN_ON_ERROR(checkInodeFeatures(inode));
    }
    return Void{};
  }

  // Prepares a response for this client before checkResponseFeatures. A legacy client
  // must not fail a whole batch stat because of one FIFO or socket: such inodes are
  // hidden item by item, and only accessing that name itself fails. Listings with
  // attributes drop them while paging (ListOp).
  template <typename Rsp>
  Result<Void> adaptResponseFeatures(Rsp &rsp) const {
    if (!(clientFeatures & uint8_t(ClientFeature::SpecialInode))) hideSpecialInodes(rsp);
    return checkResponseFeatures(rsp);
  }

  template <typename Rsp>
  static void hideSpecialInodes(Rsp &rsp) {
    if constexpr (requires { rsp.inodes; }) {
      for (size_t i = 0; i < rsp.inodes.size(); ++i) {
        auto &inode = rsp.inodes[i];
        if constexpr (std::is_same_v<std::decay_t<decltype(inode)>, std::optional<Inode>>) {
          if (inode && inode->isSpecial()) {
            // As if absent; a zero version never claims the client's cached copy is current.
            inode.reset();
            if constexpr (requires { rsp.versions; }) {
              if (i < rsp.versions.size()) rsp.versions[i] = 0;
            }
          }
        } else if constexpr (std::is_same_v<std::decay_t<decltype(inode)>, Result<Inode>>) {
          if (inode && inode->isSpecial()) {
            inode = makeError(StatusCode::kNotSupported, "client lacks SpecialInode feature");
          }
        }
      }
    }
  }

  Result<Void> checkUuid() const {
    if (client.uuid == Uuid::zero()) return INVALID("Invalid client uuid");
    if (uuid == Uuid::zero()) return INVALID("Invalid request uuid");
    return VALID;
  }
};
struct RspBase {
  SERDE_STRUCT_FIELD(dummy, Void{});
};

// authentication
struct AuthReq : ReqBase {
  SERDE_STRUCT_FIELD(dummy, Void{});

 public:
  AuthReq() = default;
  AuthReq(UserInfo user)
      : ReqBase(std::move(user)) {}
  Result<Void> valid() const { return VALID; }
};

struct AuthRsp : RspBase {
  SERDE_STRUCT_FIELD(user, UserInfo{});

 public:
  AuthRsp() = default;
  AuthRsp(UserInfo user)
      : user(std::move(user)) {}
};

// statFs
struct StatFsReq : ReqBase {
 public:
  StatFsReq() = default;
  StatFsReq(UserInfo user)
      : ReqBase(std::move(user)) {}
  Result<Void> valid() const { return VALID; }
};
struct StatFsRsp : RspBase {
  SERDE_STRUCT_FIELD(capacity, uint64_t(0));
  SERDE_STRUCT_FIELD(used, uint64_t(0));
  SERDE_STRUCT_FIELD(free, uint64_t(0));

 public:
  StatFsRsp() = default;
  StatFsRsp(uint64_t capacity, uint64_t used, uint64_t free)
      : capacity(capacity),
        used(used),
        free(free) {}
};

// stat
struct StatReq : ReqBase {
  SERDE_STRUCT_FIELD(path, PathAt());
  SERDE_STRUCT_FIELD(flags, AtFlags());
  // Conditional stat: versions of the copies the client already holds, as
  // returned by an earlier StatRsp (0 = none). `cachedVersion` labels the
  // inode: path.parent for a getattr, `cachedInodeId` for a single-name lookup,
  // whose directory entry is labeled by `cachedEntryVersion`. Servers that
  // cannot validate them, and other request shapes, ignore them.
  SERDE_STRUCT_FIELD(cachedVersion, uint64_t(0));
  SERDE_STRUCT_FIELD(cachedEntryVersion, uint64_t(0));
  SERDE_STRUCT_FIELD(cachedInodeId, InodeId(0));

 public:
  StatReq() = default;
  StatReq(UserInfo user, PathAt path, AtFlags flags)
      : ReqBase(std::move(user)),
        path(std::move(path)),
        flags(flags) {}
  Result<Void> valid() const { return flags.valid(); }
};
struct StatRsp : RspBase {
  // `stat.id == InodeId::unchanged()`: the client's copy of the inode named in
  // the request is current, so no inode is sent and `version` echoes the
  // request's cachedVersion.
  SERDE_STRUCT_FIELD(stat, Inode());
  // Versions labeling the returned inode and, for a lookup, the directory
  // entry that led to it; 0 means the reply must not be cached by version.
  SERDE_STRUCT_FIELD(version, uint64_t(0));
  SERDE_STRUCT_FIELD(entryVersion, uint64_t(0));

 public:
  StatRsp() = default;
  StatRsp(Inode stat)
      : stat(std::move(stat)) {}
};

// batchStat & batchStatByPath
struct BatchStatReq : ReqBase {
  SERDE_STRUCT_FIELD(inodeIds, std::vector<InodeId>());
  // Empty, or aligned with inodeIds: the version of each copy the client holds
  // (0 = none). See StatReq::cachedVersion.
  SERDE_STRUCT_FIELD(cachedVersions, std::vector<uint64_t>());

 public:
  BatchStatReq() = default;
  BatchStatReq(UserInfo user, std::vector<InodeId> inodeIds)
      : ReqBase(std::move(user)),
        inodeIds(std::move(inodeIds)) {}

  Result<Void> valid() const { return VALID; }
};

struct BatchStatRsp : RspBase {
  SERDE_STRUCT_FIELD(inodes, std::vector<std::optional<Inode>>());
  // Empty from servers without conditional stat; otherwise aligned with
  // inodes, labeling each returned inode (0 = none). An empty inodes[i] whose
  // version echoes the request's nonzero cachedVersions[i] means the client's
  // copy is current: one key has one value per version.
  SERDE_STRUCT_FIELD(versions, std::vector<uint64_t>());

 public:
  BatchStatRsp() = default;
  BatchStatRsp(std::vector<std::optional<Inode>> inodes)
      : inodes(std::move(inodes)) {}
};

struct BatchStatByPathReq : ReqBase {
  SERDE_STRUCT_FIELD(paths, std::vector<PathAt>());
  SERDE_STRUCT_FIELD(flags, AtFlags());

 public:
  BatchStatByPathReq() = default;
  BatchStatByPathReq(UserInfo user, std::vector<PathAt> paths, AtFlags flags)
      : ReqBase(std::move(user)),
        paths(std::move(paths)),
        flags(flags) {}

  Result<Void> valid() const { return flags.valid(); }
};

struct BatchStatByPathRsp : RspBase {
  SERDE_STRUCT_FIELD(inodes, std::vector<Result<Inode>>());

 public:
  BatchStatByPathRsp() = default;
  BatchStatByPathRsp(std::vector<Result<Inode>> inodes)
      : inodes(std::move(inodes)) {}
};

// create
struct CreateReq : ReqBase {
  SERDE_STRUCT_FIELD(path, PathAt());
  SERDE_STRUCT_FIELD(session, std::optional<SessionInfo>());
  SERDE_STRUCT_FIELD(flags, OpenFlags());
  SERDE_STRUCT_FIELD(perm, Permission());
  SERDE_STRUCT_FIELD(layout, std::optional<Layout>());
  // Legacy server-side truncate parameter. Keep the wire slot and constructor value
  // for old peers; current open/create handlers ignore it.
  SERDE_STRUCT_FIELD(removeChunksBatchSize, uint32_t(0));
  SERDE_STRUCT_FIELD(dynStripe, false);
  // Appended for compatibility: the client's clock for the times of a newly created file. Ignored
  // when the name already exists; old meta servers ignore it and use their own clock.
  SERDE_STRUCT_TYPED_FIELD(std::optional<UtcTime>, clientTime, std::nullopt);

 public:
  CreateReq() = default;
  CreateReq(UserInfo user,
            PathAt path,
            std::optional<SessionInfo> session,
            OpenFlags flags,
            Permission perm,
            std::optional<Layout> layout = std::nullopt,
            bool dynStripe = false,
            std::optional<UtcTime> clientTime = std::nullopt)
      : ReqBase(std::move(user), Uuid::random()),
        path(std::move(path)),
        session(session),
        flags(flags),
        perm(perm),
        layout(std::move(layout)),
        removeChunksBatchSize(32),
        dynStripe(dynStripe),
        clientTime(clientTime) {}

  Result<Void> valid() const {
    CHECK_TIME(clientTime);
    RETURN_ON_ERROR(path.validForCreate());
    RETURN_ON_ERROR(flags.valid());
    // A writable create may omit its session only where Meta allows sessionless writes.
    if (session && !session->valid()) return INVALID("session invalid");
    if (layout.has_value()) RETURN_ON_ERROR(layout->valid(true));
    return VALID;
  }
};
struct CreateRsp : RspBase {
  SERDE_STRUCT_FIELD(stat, Inode());
  SERDE_STRUCT_FIELD(needTruncate, false);
  // The writer credential granted to this O_TRUNC open, echoed to complete its truncate.
  SERDE_STRUCT_FIELD(exclusiveWriteToken, std::optional<Uuid>());
  // Versions labeling `stat` and, for a single-name request whose entry names
  // it directly, that directory entry; 0 = none. See StatRsp.
  SERDE_STRUCT_FIELD(version, uint64_t(0));
  SERDE_STRUCT_FIELD(entryVersion, uint64_t(0));

 public:
  CreateRsp() = default;
  CreateRsp(Inode stat, bool needTruncate, std::optional<Uuid> exclusiveWriteToken = std::nullopt)
      : stat(std::move(stat)),
        needTruncate(needTruncate),
        exclusiveWriteToken(exclusiveWriteToken) {}
};

// mkdirs
struct MkdirsReq : ReqBase {
  SERDE_STRUCT_FIELD(path, PathAt());
  SERDE_STRUCT_FIELD(perm, Permission());
  SERDE_STRUCT_FIELD(recursive, false);
  SERDE_STRUCT_FIELD(layout, std::optional<Layout>());
  // create the (leaf) directory as a blob directory. NOTE: old meta servers silently ignore this
  // field and create a regular directory. Upgrade all meta servers before enabling blob directories.
  SERDE_STRUCT_FIELD(blobDir, false);

 public:
  MkdirsReq() = default;
  MkdirsReq(UserInfo user,
            PathAt path,
            Permission perm,
            bool recursive,
            std::optional<Layout> layout = std::nullopt,
            bool blobDir = false)
      : ReqBase(std::move(user), Uuid::random()),
        path(std::move(path)),
        perm(perm),
        recursive(recursive),
        layout(std::move(layout)),
        blobDir(blobDir) {}
  Result<Void> valid() const {
    if (!path.path.has_value() || path.path->empty()) return INVALID("path not set");
    if (layout.has_value()) RETURN_ON_ERROR(layout->valid(true));
    return Void{};
  }
};

struct MkdirsRsp : RspBase {
  SERDE_STRUCT_FIELD(stat, Inode());

 public:
  MkdirsRsp() = default;
  MkdirsRsp(Inode stat)
      : stat(std::move(stat)) {}
};

// symlink
struct SymlinkReq : ReqBase {
  SERDE_STRUCT_FIELD(path, PathAt());
  SERDE_STRUCT_FIELD(target, Path());

 public:
  SymlinkReq() = default;
  SymlinkReq(UserInfo user, PathAt path, Path target)
      : ReqBase(std::move(user), Uuid::random()),
        path(std::move(path)),
        target(std::move(target)) {}
  Result<Void> valid() const { return path.validForCreate(); }
};
struct SymlinkRsp : RspBase {
  SERDE_STRUCT_FIELD(stat, Inode());

 public:
  SymlinkRsp() = default;
  SymlinkRsp(Inode stat)
      : stat(std::move(stat)) {}
};

// mknod: create a FIFO or Unix domain socket (see Special)
struct MknodReq : ReqBase {
  SERDE_STRUCT_FIELD(path, PathAt());
  SERDE_STRUCT_FIELD(perm, Permission());
  SERDE_STRUCT_FIELD(kind, Special::Kind::Fifo);

 public:
  MknodReq() = default;
  MknodReq(UserInfo user, PathAt path, Permission perm, Special::Kind kind)
      : ReqBase(std::move(user), Uuid::random()),
        path(std::move(path)),
        perm(perm),
        kind(kind) {}
  Result<Void> valid() const {
    RETURN_ON_ERROR(path.validForCreate());
    return Special{kind}.valid();
  }
};
struct MknodRsp : RspBase {
  SERDE_STRUCT_FIELD(stat, Inode());

 public:
  MknodRsp() = default;
  MknodRsp(Inode stat)
      : stat(std::move(stat)) {}
};

// hardlink
struct HardLinkReq : ReqBase {
  SERDE_STRUCT_FIELD(oldPath, PathAt());
  SERDE_STRUCT_FIELD(newPath, PathAt());
  SERDE_STRUCT_FIELD(flags, AtFlags());

 public:
  HardLinkReq() = default;
  HardLinkReq(UserInfo user, PathAt oldPath, PathAt newPath, AtFlags flags)
      : ReqBase(std::move(user), Uuid::random()),
        oldPath(std::move(oldPath)),
        newPath(std::move(newPath)),
        flags(flags) {}
  Result<Void> valid() const {
    RETURN_ON_ERROR(newPath.validForCreate());
    RETURN_ON_ERROR(flags.valid());
    return VALID;
  }
};
struct HardLinkRsp : RspBase {
  SERDE_STRUCT_FIELD(stat, Inode());

 public:
  HardLinkRsp() = default;
  HardLinkRsp(Inode stat)
      : stat(std::move(stat)) {}
};

// remove
struct RemoveReq : ReqBase {
  SERDE_STRUCT_FIELD(path, PathAt());
  SERDE_STRUCT_FIELD(atFlags, AtFlags());
  SERDE_STRUCT_FIELD(recursive, false);
  SERDE_STRUCT_FIELD(checkType, false);
  SERDE_STRUCT_FIELD(inodeId, std::optional<InodeId>());

 public:
  RemoveReq() = default;
  RemoveReq(UserInfo user,
            PathAt path,
            AtFlags flags,
            bool recursive,
            bool checkType = false,
            std::optional<InodeId> inodeId = std::nullopt)
      : ReqBase(std::move(user), Uuid::random()),
        path(std::move(path)),
        atFlags(flags),
        recursive(recursive),
        checkType(checkType),
        inodeId(inodeId) {}
  Result<Void> valid() const {
    if (path.path.has_value()) RETURN_ON_ERROR(path.validForCreate());
    if (recursive) RETURN_ON_ERROR(checkUuid());
    return VALID;
  }
};

struct RemoveRsp : RspBase {
  SERDE_STRUCT_FIELD(dummy, Void{});
};

// open
struct OpenReq : ReqBase {
  SERDE_STRUCT_FIELD(path, PathAt());
  SERDE_STRUCT_FIELD(session, std::optional<SessionInfo>());
  SERDE_STRUCT_FIELD(flags, OpenFlags());
  // Legacy server-side truncate parameter. Keep the wire slot and constructor value
  // for old peers; current open/create handlers ignore it.
  SERDE_STRUCT_FIELD(removeChunksBatchSize, uint32_t(0));
  SERDE_STRUCT_FIELD(dynStripe, false);

 public:
  OpenReq() = default;
  OpenReq(UserInfo user, PathAt path, std::optional<SessionInfo> session, OpenFlags flags, bool dynStripe = false)
      : ReqBase(std::move(user)),
        path(std::move(path)),
        session(session),
        flags(flags),
        removeChunksBatchSize(32),
        dynStripe(dynStripe) {}
  Result<Void> valid() const {
    RETURN_ON_ERROR(flags.valid());
    // A writable open may omit its session only where Meta allows sessionless writes.
    if (session && !session->valid()) return INVALID("session invalid");
    if (flags.accessType() == AccessType::READ && (flags.contains(O_TRUNC) || flags.contains(O_APPEND)))
      return INVALID("O_RDONLY with O_TRUNC or O_APPEND");
    return VALID;
  }
};
struct OpenRsp : RspBase {
  SERDE_STRUCT_FIELD(_unused, (uint32_t)0);
  SERDE_STRUCT_FIELD(stat, Inode());
  SERDE_STRUCT_FIELD(needTruncate, false);
  // See CreateRsp::exclusiveWriteToken.
  SERDE_STRUCT_FIELD(exclusiveWriteToken, std::optional<Uuid>());
  // See CreateRsp::version.
  SERDE_STRUCT_FIELD(version, uint64_t(0));
  SERDE_STRUCT_FIELD(entryVersion, uint64_t(0));

 public:
  OpenRsp() = default;
  OpenRsp(Inode stat, bool needTruncate, std::optional<Uuid> exclusiveWriteToken = std::nullopt)
      : stat(std::move(stat)),
        needTruncate(needTruncate),
        exclusiveWriteToken(exclusiveWriteToken) {}
};

// sync
struct SyncReq : ReqBase {
  SERDE_STRUCT_FIELD(inode, InodeId());
  SERDE_STRUCT_FIELD(updateLength, false);
  SERDE_STRUCT_FIELD(atime, std::optional<UtcTime>());
  SERDE_STRUCT_FIELD(mtime, std::optional<UtcTime>());
  SERDE_STRUCT_FIELD(truncated, false);
  SERDE_STRUCT_FIELD(lengthHint, std::optional<VersionedLength>());
  // Appended for compatibility. Unlike a write hint, this describes the target
  // of a completed storage truncate and the version observed before that work.
  SERDE_STRUCT_FIELD(truncateHint, std::optional<VersionedLength>());
  // The writer credential, File::exclusiveWriteToken. Legacy clients send it only
  // with a zero truncateHint, and legacy servers reject it elsewhere; other uses
  // need every Meta server to be upgraded. The zero UUID, allowed only on a truncate,
  // is the caller's own claim to be the only writer (Meta's `trust_zero_write_token`);
  // older servers reject it.
  SERDE_STRUCT_FIELD(exclusiveWriteToken, std::optional<Uuid>());
  // Appended for compatibility: utimens already accounts for these writes' mtime. Preserve it;
  // update ctime only if the committed length changes. No mtime sample or truncate may accompany
  // this flag. Old meta servers ignore it.
  SERDE_STRUCT_FIELD(timeNeutral, false);

  // Length is mandatory; timestamps may piggyback on an otherwise necessary batch write.
  SERDE_STRUCT_FIELD(dataSync, false);
  // Per-request permission to leave exact EOF in the last storage chunk. This is
  // the caller's policy, distinct from File::Flags::kLazyEof (actual server state).
  // Meta honors it while its `lazy_eof` option is on and the batch has a usable hint.
  SERDE_STRUCT_FIELD(allowLazyEof, false);

 public:
  SyncReq() = default;
  SyncReq(UserInfo user,
          InodeId inode,
          bool updateLength,
          std::optional<UtcTime> atime,
          std::optional<UtcTime> mtime,
          bool truncated = false,
          std::optional<VersionedLength> hint = std::nullopt)
      : ReqBase(std::move(user), Uuid::random()),
        inode(inode),
        updateLength(updateLength),
        atime(atime),
        mtime(mtime),
        truncated(truncated),
        lengthHint(hint) {}
  Result<Void> valid() const {
    CHECK_TIME(atime);
    CHECK_TIME(mtime);
    if (timeNeutral && (!updateLength || mtime || truncated)) {
      return INVALID("timeNeutral requires updateLength without mtime or truncate");
    }
    if (dataSync && (!updateLength || truncated)) return INVALID("dataSync requires length without truncate");
    if (allowLazyEof && !dataSync) return INVALID("allowLazyEof requires dataSync");
    if (allowLazyEof && !(clientFeatures & uint8_t(ClientFeature::LazyEof))) {
      return makeError(StatusCode::kNotSupported, "client lacks LazyEof feature");
    }
    if (truncated && !updateLength) return INVALID("truncate but not updateLength");
    if (truncateHint && !truncated) return INVALID("truncateHint without truncated");
    if (exclusiveWriteToken && *exclusiveWriteToken == Uuid::zero() && !truncated) {
      return INVALID("zero exclusiveWriteToken without truncate");
    }
    return VALID;
  }
};
struct SyncRsp : RspBase {
  SERDE_STRUCT_FIELD(_unused, (uint32_t)0);
  SERDE_STRUCT_FIELD(stat, Inode());
  // Old servers always process supplied times; missing fields retain that behavior.
  SERDE_STRUCT_FIELD(timesCommitted, true);
  // Version labeling `stat`, 0 = none. See StatRsp.
  SERDE_STRUCT_FIELD(version, uint64_t(0));

 public:
  SyncRsp() = default;
  SyncRsp(Inode stat, bool timesCommitted = true)
      : stat(std::move(stat)),
        timesCommitted(timesCommitted) {}
};

// close
struct CloseReq : ReqBase {
  SERDE_STRUCT_FIELD(inode, InodeId());
  SERDE_STRUCT_FIELD(session, std::optional<SessionInfo>());
  SERDE_STRUCT_FIELD(updateLength, false);
  SERDE_STRUCT_FIELD(atime, std::optional<UtcTime>());
  SERDE_STRUCT_FIELD(mtime, std::optional<UtcTime>());
  SERDE_STRUCT_FIELD(lengthHint, std::optional<VersionedLength>());
  // Appended for compatibility, see SyncReq::timeNeutral.
  SERDE_STRUCT_FIELD(timeNeutral, false);
  // Appended for compatibility: the writer credential, see SyncReq::exclusiveWriteToken.
  // Meta does not use it on close yet, and older servers drop it.
  SERDE_STRUCT_FIELD(exclusiveWriteToken, std::optional<Uuid>());
  // Releases a writable handle opened without a session, including its CloseWrite event.
  SERDE_STRUCT_FIELD(sessionlessWrite, false);

 public:
  bool pruneSession = false;

  CloseReq() = default;
  CloseReq(UserInfo user,
           InodeId inode,
           std::optional<SessionInfo> session,
           bool updateLength,
           std::optional<UtcTime> atime,
           std::optional<UtcTime> mtime)
      : ReqBase(std::move(user), Uuid::random()),
        inode(inode),
        session(session),
        updateLength(updateLength),
        atime(atime),
        mtime(mtime) {}
  Result<Void> valid() const {
    CHECK_TIME(atime);
    CHECK_TIME(mtime);
    if (timeNeutral && (!updateLength || mtime)) {
      return INVALID("timeNeutral requires updateLength without mtime");
    }
    if (exclusiveWriteToken && *exclusiveWriteToken == Uuid::zero()) return INVALID("zero exclusiveWriteToken");
    if (sessionlessWrite && session) return INVALID("sessionless write close cannot carry a session");
    if (!sessionlessWrite && (updateLength || mtime.has_value())) CHECK_SESSION(session);
    return VALID;
  }
};
struct CloseRsp : RspBase {
  SERDE_STRUCT_FIELD(_unused, (uint32_t)0);
  SERDE_STRUCT_FIELD(stat, Inode());
  // See SyncRsp::version.
  SERDE_STRUCT_FIELD(version, uint64_t(0));

 public:
  CloseRsp() = default;
  CloseRsp(Inode stat)
      : stat(std::move(stat)) {}
};

// rename
struct RenameReq : ReqBase {
  SERDE_STRUCT_FIELD(src, PathAt());
  SERDE_STRUCT_FIELD(dest, PathAt());
  SERDE_STRUCT_FIELD(moveToTrash, false);
  SERDE_STRUCT_FIELD(inodeId, std::optional<InodeId>());
  SERDE_STRUCT_FIELD(flags, uint16_t(0));

 public:
  RenameReq() = default;
  RenameReq(UserInfo user,
            PathAt src,
            PathAt dest,
            bool moveToTrash = false,
            std::optional<InodeId> inodeId = std::nullopt)
      : ReqBase(std::move(user), Uuid::random()),
        src(std::move(src)),
        dest(std::move(dest)),
        moveToTrash(moveToTrash),
        inodeId(inodeId) {}
  Result<Void> valid() const {
    RETURN_ON_ERROR(src.validForCreate());
    RETURN_ON_ERROR(dest.validForCreate());
    if (moveToTrash || flags == RENAME_EXCHANGE) RETURN_ON_ERROR(checkUuid());
    if (flags != 0 && flags != RENAME_EXCHANGE && flags != RENAME_NOREPLACE)
      return INVALID("only support RENAME_EXCHANGE | RENAME_NOREPLACE");
    if (flags != 0 && moveToTrash) return INVALID("flags can't be combined with moveToTrash");
    return VALID;
  }
};
struct RenameRsp : RspBase {
  SERDE_STRUCT_FIELD(dummy, Void{});
  SERDE_STRUCT_FIELD(stat, std::optional<Inode>());

 public:
  RenameRsp() = default;
  RenameRsp(Inode stat)
      : stat(std::move(stat)) {}
};

// list
struct ListReq : ReqBase {
  SERDE_STRUCT_FIELD(path, PathAt());
  SERDE_STRUCT_FIELD(prev, std::string());
  // A page-size hint: capped at 4096 before rounding up to cache block size.
  // Nonpositive values use the server default; EOF and filtering may return less.
  SERDE_STRUCT_FIELD(limit, (int32_t)-1);
  SERDE_STRUCT_FIELD(status, false);

 public:
  ListReq() = default;
  ListReq(UserInfo user, PathAt path, std::string prev = {}, int32_t limit = -1, bool status = false)
      : ReqBase(std::move(user)),
        path(std::move(path)),
        prev(std::move(prev)),
        limit(limit),
        status(status) {}
  Result<Void> valid() const { return VALID; }
};
struct ListRsp : RspBase {
  SERDE_STRUCT_FIELD(entries, std::vector<DirEntry>());
  SERDE_STRUCT_FIELD(inodes, std::vector<Inode>());
  SERDE_STRUCT_FIELD(more, false);

 public:
  ListRsp() = default;
  ListRsp(std::vector<DirEntry> entries, std::vector<Inode> inodes, bool more)
      : entries(std::move(entries)),
        inodes(std::move(inodes)),
        more(more) {}
};

// truncate
struct TruncateReq : ReqBase {
  SERDE_STRUCT_FIELD(inode, InodeId(0));
  SERDE_STRUCT_FIELD(length, uint64_t(0));
  SERDE_STRUCT_FIELD(removeChunksBatchSize, uint32_t(0));

 public:
  TruncateReq() = default;
  TruncateReq(UserInfo user, InodeId inode, uint64_t length, uint32_t removeChunksBatchSize)
      : ReqBase(std::move(user)),
        inode(inode),
        length(length),
        removeChunksBatchSize(removeChunksBatchSize) {}
  Result<Void> valid() const {
    if (removeChunksBatchSize == 0) return INVALID("removeChunksBatchSize == 0");
    return VALID;
  }
};
struct TruncateRsp : RspBase {
  SERDE_STRUCT_FIELD(chunksRemoved, uint32_t(0));
  SERDE_STRUCT_FIELD(stat, Inode());
  SERDE_STRUCT_FIELD(finished, true);

 public:
  TruncateRsp() = default;
  TruncateRsp(Inode stat)
      : TruncateRsp(std::move(stat), 0, true) {}
  TruncateRsp(Inode stat, uint32_t chunksRemoved, bool finished)
      : chunksRemoved(chunksRemoved),
        stat(std::move(stat)),
        finished(finished) {}
};

// getRealPath
struct GetRealPathReq : ReqBase {
  SERDE_STRUCT_FIELD(path, PathAt());
  SERDE_STRUCT_FIELD(absolute, false);

 public:
  GetRealPathReq() = default;
  GetRealPathReq(UserInfo user, PathAt path, bool absolute)
      : ReqBase(std::move(user)),
        path(std::move(path)),
        absolute(absolute) {}
  Result<Void> valid() const { return VALID; }
};
struct GetRealPathRsp : RspBase {
  SERDE_STRUCT_FIELD(path, Path());

 public:
  GetRealPathRsp() = default;
  GetRealPathRsp(Path path)
      : path(std::move(path)) {}
};

// setAttr
struct SetAttrReq : ReqBase {
  SERDE_STRUCT_FIELD(path, PathAt());
  SERDE_STRUCT_FIELD(flags, AtFlags());
  SERDE_STRUCT_FIELD(uid, std::optional<Uid>());
  SERDE_STRUCT_FIELD(gid, std::optional<Gid>());
  SERDE_STRUCT_FIELD(perm, std::optional<Permission>());
  SERDE_STRUCT_FIELD(atime, std::optional<UtcTime>());
  SERDE_STRUCT_FIELD(mtime, std::optional<UtcTime>());
  SERDE_STRUCT_FIELD(layout, std::optional<Layout>());
  SERDE_STRUCT_FIELD(iflags, std::optional<IFlags>());
  SERDE_STRUCT_FIELD(dynStripe, uint32_t(0));
  SERDE_STRUCT_FIELD(physicalSize, std::optional<std::optional<uint64_t>>());
  // Appended for compatibility: the operation clock for NOW fields and ctime, independent of any
  // explicit time values. Meta uses it for owner/root regular files; other cases use meta time.
  SERDE_STRUCT_TYPED_FIELD(std::optional<UtcTime>, clientTime, std::nullopt);

 public:
  // Server-local, never serialized: the user store entry of `uid` when a chown-transfer may target it, with its gid
  // and groups (SetAttr::chownTransfer). MetaOperator::setAttr resets and fills it after authentication,
  // so a forwarded request is validated again by its owner.
  std::optional<UserInfo> transferTarget = std::nullopt;

  static SetAttrReq setLayout(UserInfo user, PathAt path, AtFlags flags, Layout layout) {
    return {std::move(user), std::move(path), flags, {}, {}, {}, {}, {}, std::move(layout)};
  }
  static SetAttrReq setPermission(UserInfo user,
                                  PathAt path,
                                  AtFlags flags,
                                  std::optional<Uid> uid,
                                  std::optional<Gid> gid,
                                  std::optional<Permission> perm,
                                  std::optional<IFlags> iflags = std::nullopt) {
    return {std::move(user), std::move(path), flags, uid, gid, perm, {}, {}, {}, iflags};
  }
  static SetAttrReq setIFlags(UserInfo user, PathAt path, IFlags iflags) {
    return {std::move(user), std::move(path), AtFlags(), {}, {}, {}, {}, {}, {}, iflags};
  }
  static SetAttrReq utimes(UserInfo user,
                           PathAt path,
                           AtFlags flags,
                           std::optional<UtcTime> atime,
                           std::optional<UtcTime> mtime,
                           std::optional<UtcTime> clientTime = std::nullopt) {
    return {std::move(user), std::move(path), flags, {}, {}, {}, atime, mtime, {}, {}, {}, {}, clientTime};
  }
  static SetAttrReq extendStripe(UserInfo user, InodeId inode, uint32_t stripe) {
    return {std::move(user), PathAt(inode), AtFlags{}, {}, {}, {}, {}, {}, {}, {}, stripe};
  }
  static SetAttrReq setPhysicalSize(UserInfo user, InodeId inode, std::optional<uint64_t> physicalSize) {
    return {std::move(user), PathAt(inode), AtFlags{}, {}, {}, {}, {}, {}, {}, {}, {}, physicalSize};
  }
  Result<Void> valid() const {
    CHECK_TIME(atime);
    CHECK_TIME(mtime);
    CHECK_TIME(clientTime);
    if (layout.has_value()) RETURN_ON_ERROR(layout->valid(true));
    if (iflags && (*iflags & ~FS_FL_SUPPORTED)) {
      return MAKE_ERROR_F(StatusCode::kInvalidArg, "only support {:x}", (uint32_t)FS_FL_SUPPORTED);
    }
    return VALID;
  }
};

struct SetAttrRsp : RspBase {
  SERDE_STRUCT_FIELD(stat, Inode());
  // See SyncRsp::version.
  SERDE_STRUCT_FIELD(version, uint64_t(0));

 public:
  SetAttrRsp() = default;
  SetAttrRsp(Inode stat)
      : stat(std::move(stat)) {}
};

// pruneSession
struct PruneSessionReq : ReqBase {
  SERDE_STRUCT_FIELD(client, ClientId::zero());
  SERDE_STRUCT_FIELD(sessions, std::vector<Uuid>());
  SERDE_STRUCT_FIELD(needSync, std::vector<bool>());  // deperated

 public:
  PruneSessionReq() = default;
  PruneSessionReq(ClientId client, std::vector<Uuid> sessions)
      : ReqBase(),
        client(client),
        sessions(std::move(sessions)) {}
  Result<Void> valid() const { return VALID; }
};
struct PruneSessionRsp : RspBase {
  SERDE_STRUCT_FIELD(dummy, Void{});
};

// dropUserCache
struct DropUserCacheReq : ReqBase {
  SERDE_STRUCT_FIELD(uid, std::optional<Uid>());
  SERDE_STRUCT_FIELD(dropAll, false);

 public:
  DropUserCacheReq() = default;
  DropUserCacheReq(std::optional<Uid> u, bool d)
      : uid(std::move(u)),
        dropAll(d) {}
  Result<Void> valid() const { return VALID; }
};
struct DropUserCacheRsp : RspBase {
  SERDE_STRUCT_FIELD(dummy, Void{});
};

// lockDirectory
struct LockDirectoryReq : ReqBase {
  enum class LockAction : uint8_t {
    TryLock,
    PreemptLock,
    UnLock,
    Clear,
  };
  SERDE_STRUCT_FIELD(inode, InodeId());
  SERDE_STRUCT_FIELD(action, LockAction::TryLock);

 public:
  LockDirectoryReq() = default;
  LockDirectoryReq(UserInfo user, InodeId inode, LockAction action)
      : ReqBase(user),
        inode(inode),
        action(action) {}
  Result<Void> valid() const { return VALID; }
};

struct LockDirectoryRsp : RspBase {
  SERDE_STRUCT_FIELD(dummy, Void{});

 public:
  LockDirectoryRsp() = default;
};

// startMigration
struct StartMigrationReq : ReqBase {
  SERDE_STRUCT_FIELD(inode, InodeId());
  SERDE_STRUCT_FIELD(layout, Layout());

 public:
  StartMigrationReq() = default;
  StartMigrationReq(UserInfo user, InodeId inode, Layout layout)
      : ReqBase(user),
        inode(inode),
        layout(layout) {}
  Result<Void> valid() const { return VALID; }
};

struct StartMigrationRsp : RspBase {
  SERDE_STRUCT_FIELD(dummy, Void{});

 public:
  StartMigrationRsp() = default;
};

// completeMigration
struct CompleteMigrationReq : ReqBase {
  SERDE_STRUCT_FIELD(inode, InodeId());

 public:
  CompleteMigrationReq() = default;
  CompleteMigrationReq(UserInfo user, InodeId inode)
      : ReqBase(user),
        inode(inode) {}
  Result<Void> valid() const { return VALID; }
};

struct CompleteMigrationRsp : RspBase {
  SERDE_STRUCT_FIELD(dummy, Void{});

 public:
  CompleteMigrationRsp() = default;
};

// removeSecondLayout
struct RemoveSecondLayoutReq : ReqBase {
  SERDE_STRUCT_FIELD(inode, InodeId());

 public:
  RemoveSecondLayoutReq() = default;
  RemoveSecondLayoutReq(UserInfo user, InodeId inode)
      : ReqBase(user),
        inode(inode) {}
  Result<Void> valid() const { return VALID; }
};

struct RemoveSecondLayoutRsp : RspBase {
  SERDE_STRUCT_FIELD(dummy, Void{});

 public:
  RemoveSecondLayoutRsp() = default;
};

// batchUpdateAtime
struct BatchUpdateAtimeReq : ReqBase {
  SERDE_STRUCT_FIELD(inodes, std::vector<InodeId>());

 public:
  BatchUpdateAtimeReq() = default;
  BatchUpdateAtimeReq(UserInfo user, std::vector<InodeId> inodes)
      : ReqBase(std::move(user)),
        inodes(std::move(inodes)) {}
  Result<Void> valid() const { return VALID; }
};

struct BatchUpdateAtimeRsp : RspBase {};

// Best-effort read protection. Meta forwards reports to the meta cache directory shard owning
// each inode; reports are additive and missing IDs expire there.
struct ReportReadSessionsReq : ReqBase {
  SERDE_STRUCT_FIELD(inodes, std::vector<InodeId>());
  SERDE_STRUCT_FIELD(observedAt, UtcTime());

 public:
  static Result<Void> validInodes(const std::vector<InodeId> &inodes) {
    for (auto id : inodes) {
      // Also covers virtual ids, which are all above normalMax().
      if (id > InodeId::normalMax()) return INVALID("read sessions require real inodes");
    }
    return VALID;
  }

  Result<Void> valid() const { return validInodes(inodes); }
};
struct ReportReadSessionsRsp : RspBase {};

struct QueryReadSessionsReq : ReqBase {
  SERDE_STRUCT_FIELD(inodes, std::vector<InodeId>());

 public:
  Result<Void> valid() const { return ReportReadSessionsReq::validInodes(inodes); }
};
struct QueryReadSessionsRsp : RspBase {
  // Same order as the request; zero when idle, the full ttlSeconds when held.
  SERDE_STRUCT_FIELD(remainingSeconds, std::vector<uint32_t>());
  SERDE_STRUCT_FIELD(ttlSeconds, uint32_t(0));
};

// Operations registered in meta/service/JsonOperations.cc: capabilities diagnostics and chown.
// Opaque channel: only the server interprets JSON operations.
struct JsonReq : ReqBase {
  static constexpr size_t kMaxRequestSize = 16 * 1024 * 1024;
  static constexpr size_t kMaxResponseSize = 16 * 1024 * 1024;
  SERDE_STRUCT_FIELD(payload, std::string());
  SERDE_STRUCT_FIELD(readonly, false);
  SERDE_STRUCT_FIELD(maxResponseSize, uint64_t(0));
  // FUSE supplies the real inode for fd-bound ioctl calls; absent on the command file.
  SERDE_STRUCT_FIELD(inode, std::optional<InodeId>());

 public:
  JsonReq() = default;
  JsonReq(UserInfo user, std::string payload, bool readonly)
      : ReqBase(std::move(user), Uuid::random()),
        payload(std::move(payload)),
        readonly(readonly) {}
  Result<Void> valid() const {
    if (payload.size() > kMaxRequestSize || maxResponseSize > kMaxResponseSize)
      return makeError(MetaCode::kFileTooLarge, "JSON request or response limit exceeds 16 MiB");
    if (payload.empty() || !maxResponseSize) return INVALID("invalid JSON payload size");
    if (inode && inode->isVirt()) return INVALID("JSON target must be a real inode");
    return VALID;
  }
};
struct JsonRsp : RspBase {
  SERDE_STRUCT_FIELD(payload, std::string());
  // Real inodes whose cached attributes FUSE should invalidate before replying.
  SERDE_STRUCT_FIELD(invalidatedInodes, std::vector<InodeId>());

 public:
  JsonRsp() = default;
  explicit JsonRsp(std::string payload, std::vector<InodeId> invalidatedInodes = {})
      : payload(std::move(payload)),
        invalidatedInodes(std::move(invalidatedInodes)) {}
};

// testRpc
struct TestRpcReq : ReqBase {
  SERDE_STRUCT_FIELD(path, PathAt());
  SERDE_STRUCT_FIELD(flags, uint32_t(0));

 public:
  Result<Void> valid() const { return VALID; }
};
struct TestRpcRsp : RspBase {
  SERDE_STRUCT_FIELD(stat, Inode());
};

/* MetaSerde service */
SERDE_SERVICE(MetaSerde, 4) {
  // Read-only methods (callable under the read-only whitelist); other methods not
  // listed default to write (rejected under the read-only whitelist).
  // - remove(7) / open(8) / close(10) / rename(11) are dynamic: their required access
  //   level depends on the request content, see dynamicAccess below. They must NOT
  //   appear in any other list, otherwise access() returns that attribute and the
  //   request-level dynamic check is bypassed.
  // - jsonRequest(26) resolves access from its server-side registry.
  // - sync(9) is NOT read-only: it applies the request's mtime / length hint to the
  //   inode with no session check. A read-only client never writes, so it never needs
  //   sync (fsync on a read-only fd gets EROFS).
  // - pruneSession(16) / batchUpdateAtime(25) do modify metadata, but are required for a
  //   read-only client's normal lifecycle (session cleanup on unmount, atime on read).
  // - reportReadSessions(27) is an advisory lifecycle report, including from read-only mounts.
  //   Peer ACL admission is its trust boundary, not proof that the sender opened each inode;
  //   an admitted client can prolong ordinary-GC retention by continuing to report an inode.
  // - queryReadSessions(28) relays the meta cache directory's held/idle answers (held = full
  //   TTL) to admitted peers; only Meta's GC of the previous release still broadcasts it. It is not a per-user
  //   authorization or a Meta-only endpoint: ReqBase::forward is caller-supplied routing state,
  //   not an authenticated Meta identity.
  static constexpr auto kReadonlyMethodIds = std::array<uint16_t, 12>{1, 2, 12, 14, 16, 18, 20, 21, 25, 27, 28, 50};
  static constexpr uint16_t kJsonRequestMethodId = 26;
  static constexpr auto kDynamicMethodIds = std::array<uint16_t, 5>{7, 8, 10, 11, kJsonRequestMethodId};
  // Admin methods (only callable from the admin whitelist): dropUserCache(17) is an
  // admin_cli op; startMigration(22) / completeMigration(23) / removeSecondLayout(24)
  // rewrite file layouts and are only sent by the migration_main service,
  // whose hosts must be in the admin list. lockDirectory(19) stays a plain write: it
  // is called by FUSE clients (rw peers).
  static constexpr auto kAdminMethodIds = std::array<uint16_t, 4>{17, 22, 23, 24};
  // Request-level access of the dynamic methods, decided after deserialization.
  // By default, remove(7) and rename(11) escalate to admin-only when issued as root with
  // recursive=true / moveToTrash=true: both are mass-deletion paths (a recursive
  // remove wipes a whole tree, a move to trash schedules one for GC) and root
  // bypasses the per-entry permission checks, so on a rw-whitelisted host a
  // compromised root process could still mass-delete data with only a valid rw
  // token. Every other remove / rename stays a plain write callable by rw peers
  // (non-root requests are still bounded by per-entry permission checks).
  // The meta implementation supplies recursive_remove_root_requires_admin from live
  // config. Keep this two-argument entry point for the protocol's default checker.
  static serde::MethodAccess dynamicAccess(uint16_t methodId, const void *req) {
    return dynamicAccessWithPolicy(methodId, req, true);
  }

  static serde::MethodAccess dynamicAccessWithPolicy(uint16_t methodId,
                                                     const void *req,
                                                     bool rootRecursiveRemoveRequiresAdmin) {
    switch (methodId) {
      case 7: {
        // The user field is not authenticated yet at this point, but claiming a
        // non-root uid gains nothing: the request is then subject to that uid's
        // token authentication and per-entry permission checks.
        auto *remove = static_cast<const RemoveReq *>(req);
        return remove->user.isRoot() && remove->recursive && rootRecursiveRemoveRequiresAdmin
                   ? serde::MethodAccess::Admin
                   : serde::MethodAccess::Write;
      }
      case 8: {
        // open is a write when creating (O_CREAT), truncating (O_TRUNC, honored by the
        // meta server even with O_RDONLY, see OpenOp::isReadOnly), or opening with a
        // write mode.
        auto &flags = static_cast<const OpenReq *>(req)->flags;
        return flags.contains(O_CREAT) || flags.contains(O_TRUNC) || flags.accessType() != AccessType::READ
                   ? serde::MethodAccess::Write
                   : serde::MethodAccess::Read;
      }
      case 10: {
        // close is a write when it updates the file length or sets mtime (both imply a
        // write session, which a read-only client can never obtain). Closing a read
        // session (atime only) stays read-only.
        auto *close = static_cast<const CloseReq *>(req);
        return close->updateLength || close->mtime.has_value() ? serde::MethodAccess::Write : serde::MethodAccess::Read;
      }
      case 11: {
        auto *rename = static_cast<const RenameReq *>(req);
        return rename->user.isRoot() && rename->moveToTrash ? serde::MethodAccess::Admin : serde::MethodAccess::Write;
      }
      default:
        // Fail closed in both directions: a dynamic method without an explicit rule
        // here requires the admin whitelist, the most restrictive level.
        return serde::MethodAccess::Admin;
    }
  }
#define META_SERVICE_METHOD(NAME, CODE, REQ, RSP)                                   \
  SERDE_SERVICE_METHOD(NAME, CODE, REQ, RSP);                                       \
                                                                                    \
 public:                                                                            \
  static constexpr std::string_view getRpcName(const REQ &) { return #NAME; }       \
  static_assert(serde::SerializableToBytes<REQ> && serde::SerializableToJson<REQ>); \
  static_assert(serde::SerializableToBytes<RSP> && serde::SerializableToJson<RSP>)

  META_SERVICE_METHOD(statFs, 1, StatFsReq, StatFsRsp);
  META_SERVICE_METHOD(stat, 2, StatReq, StatRsp);
  META_SERVICE_METHOD(create, 3, CreateReq, CreateRsp);
  META_SERVICE_METHOD(mkdirs, 4, MkdirsReq, MkdirsRsp);
  META_SERVICE_METHOD(symlink, 5, SymlinkReq, SymlinkRsp);
  META_SERVICE_METHOD(hardLink, 6, HardLinkReq, HardLinkRsp);
  META_SERVICE_METHOD(remove, 7, RemoveReq, RemoveRsp);
  META_SERVICE_METHOD(open, 8, OpenReq, OpenRsp);
  META_SERVICE_METHOD(sync, 9, SyncReq, SyncRsp);
  META_SERVICE_METHOD(close, 10, CloseReq, CloseRsp);
  META_SERVICE_METHOD(rename, 11, RenameReq, RenameRsp);
  META_SERVICE_METHOD(list, 12, ListReq, ListRsp);
  // Compatibility endpoint: always returns kNotImplemented. Do not reuse method 13.
  META_SERVICE_METHOD(truncate, 13, TruncateReq, TruncateRsp);
  META_SERVICE_METHOD(getRealPath, 14, GetRealPathReq, GetRealPathRsp);
  META_SERVICE_METHOD(setAttr, 15, SetAttrReq, SetAttrRsp);
  META_SERVICE_METHOD(pruneSession, 16, PruneSessionReq, PruneSessionRsp);
  META_SERVICE_METHOD(dropUserCache, 17, DropUserCacheReq, DropUserCacheRsp);
  META_SERVICE_METHOD(authenticate, 18, AuthReq, AuthRsp);
  META_SERVICE_METHOD(lockDirectory, 19, LockDirectoryReq, LockDirectoryRsp);
  META_SERVICE_METHOD(batchStat, 20, BatchStatReq, BatchStatRsp);
  META_SERVICE_METHOD(batchStatByPath, 21, BatchStatByPathReq, BatchStatByPathRsp);
  META_SERVICE_METHOD(startMigration, 22, StartMigrationReq, StartMigrationRsp);
  META_SERVICE_METHOD(completeMigration, 23, CompleteMigrationReq, CompleteMigrationRsp);
  META_SERVICE_METHOD(removeSecondLayout, 24, RemoveSecondLayoutReq, RemoveSecondLayoutRsp);
  META_SERVICE_METHOD(batchUpdateAtime, 25, BatchUpdateAtimeReq, BatchUpdateAtimeRsp);

  META_SERVICE_METHOD(jsonRequest, kJsonRequestMethodId, JsonReq, JsonRsp);
  META_SERVICE_METHOD(reportReadSessions, 27, ReportReadSessionsReq, ReportReadSessionsRsp);
  META_SERVICE_METHOD(queryReadSessions, 28, QueryReadSessionsReq, QueryReadSessionsRsp);
  META_SERVICE_METHOD(mknod, 30, MknodReq, MknodRsp);

  META_SERVICE_METHOD(testRpc, 50, TestRpcReq, TestRpcRsp);

#undef META_SERVICE_METHOD
};

}  // namespace hf3fs::meta

// Read-session messages carry large inode batches; log their sizes instead of every ID.
FMT_BEGIN_NAMESPACE

template <>
struct formatter<hf3fs::meta::ReportReadSessionsReq> : formatter<std::string_view> {
  template <typename FormatContext>
  auto format(const hf3fs::meta::ReportReadSessionsReq &req, FormatContext &ctx) const {
    return fmt::format_to(ctx.out(),
                          "{{client {}, inodes {}, observedAt {}}}",
                          req.client,
                          req.inodes.size(),
                          req.observedAt);
  }
};

template <>
struct formatter<hf3fs::meta::QueryReadSessionsReq> : formatter<std::string_view> {
  template <typename FormatContext>
  auto format(const hf3fs::meta::QueryReadSessionsReq &req, FormatContext &ctx) const {
    return fmt::format_to(ctx.out(), "{{forward {}, inodes {}}}", req.forward, req.inodes.size());
  }
};

template <>
struct formatter<hf3fs::meta::QueryReadSessionsRsp> : formatter<std::string_view> {
  template <typename FormatContext>
  auto format(const hf3fs::meta::QueryReadSessionsRsp &rsp, FormatContext &ctx) const {
    return fmt::format_to(ctx.out(), "{{results {}, ttlSeconds {}}}", rsp.remainingSeconds.size(), rsp.ttlSeconds);
  }
};

FMT_END_NAMESPACE
