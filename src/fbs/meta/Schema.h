#pragma once

#include <atomic>
#include <boost/filesystem/path.hpp>
#include <cstdint>
#include <fmt/core.h>
#include <folly/Overload.h>
#include <folly/Random.h>
#include <folly/lang/Bits.h>
#include <folly/logging/xlog.h>
#include <folly/synchronization/DelayedInit.h>
#include <limits>
#include <linux/fs.h>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "common/app/ClientId.h"
#include "common/serde/Serde.h"
#include "common/serde/SerdeComparisons.h"
#include "common/utils/MagicEnum.hpp"
#include "common/utils/Path.h"
#include "common/utils/Result.h"
#include "common/utils/StrongType.h"
#include "common/utils/UtcTimeSerde.h"
#include "common/utils/Uuid.h"
#include "fbs/core/user/User.h"
#include "fbs/meta/Common.h"
#include "fbs/mgmtd/ChainRef.h"
#include "fbs/mgmtd/ChainTable.h"
#include "fbs/mgmtd/MgmtdTypes.h"
#include "fbs/mgmtd/RoutingInfo.h"
#include "fbs/storage/ChunkIdPrefix.h"

#define SETATTR_TIME_NOW hf3fs::UtcTime::fromMicroseconds(-1)

namespace hf3fs::meta {

using flat::ChainId;
using flat::ChainRef;
using flat::ChainTableId;
using flat::ChainTableVersion;

STRONG_TYPEDEF(uint16_t, LayoutVersion);

struct Acl {
  SERDE_STRUCT_FIELD(uid, Uid(0));
  SERDE_STRUCT_FIELD(gid, Gid(0));
  SERDE_STRUCT_FIELD(perm, Permission(0));
  SERDE_STRUCT_FIELD(iflags, IFlags(0));

 public:
  Acl() = default;
  Acl(Uid uid, Gid gid, Permission perm, IFlags iflags = IFlags(0))
      : uid(uid),
        gid(gid),
        perm(perm),
        iflags(iflags) {}

  static Acl root() { return Acl(Uid(0), Gid(0), Permission(0755), IFlags(FS_IMMUTABLE_FL)); }
  static Acl gcRoot() { return Acl(Uid(0), Gid(0), Permission(0700), IFlags(FS_IMMUTABLE_FL)); }

  Result<Void> checkPermission(const UserInfo &user, AccessType type) const;

  Result<Void> checkRecursiveRmPerm(const UserInfo &user, bool owner) const;

  bool operator==(const Acl &o) const { return serde::equals(*this, o); }
};

struct Inode;
struct Layout {
  enum class Type {
    Empty,
    ChainRange,
    ChainList,
  };
  struct Empty {
    static constexpr auto kType = Type::Empty;
    using is_serde_copyable = void;
    std::string serdeToReadable() const { return "empty"; }
    static Result<Empty> serdeFromReadable(std::string_view) { return Empty{}; }
    bool operator==(const Empty &) const { return true; }
  };

  struct ChainRange {
    enum Shuffle : uint8_t { NO_SHUFFLE = 0, STD_SHUFFLE_MT19937 };

    SERDE_STRUCT_FIELD(baseIndex, uint32_t(0));  // start from 1, because ChainRef used 1-based index
    SERDE_STRUCT_FIELD(shuffle, Shuffle(0));
    SERDE_STRUCT_FIELD(seed, uint64_t(0));
    mutable folly::DelayedInit<std::vector<uint32_t>> chains;

   public:
    static constexpr auto kType = Type::ChainRange;
    ChainRange() = default;
    ChainRange(uint32_t baseIndex, Shuffle shuffle, uint64_t seed)
        : baseIndex(baseIndex),
          shuffle(shuffle),
          seed(seed),
          chains() {
      XLOGF_IF(FATAL, baseIndex == 0, "ChainRange use 1-based index");
    }
    ChainRange(const ChainRange &o)
        : ChainRange(o.baseIndex, o.shuffle, o.seed) {}
    ChainRange &operator=(const ChainRange &o) {
      if (&o != this) {
        new (this) ChainRange(o);
      }
      return *this;
    }

    std::span<const uint32_t> getChainIndexList(size_t stripe) const;
    bool operator==(const ChainRange &o) const { return serde::equals(*this, o); }
  };

  struct ChainList {
    SERDE_STRUCT_FIELD(chainIndexes, std::vector<uint32_t>());  // start from 1 because ChainRef use 1 based index

   public:
    static constexpr auto kType = Type::ChainList;
    bool operator==(const ChainList &o) const { return serde::equals(*this, o); }
  };

  // make sure uint64_t is used in file length/offset calculate
  class ChunkSize {
   public:
    using is_serde_copyable = void;
    ChunkSize(uint32_t val = 0)
        : val_(val) {}

    uint32_t u32() const { return val_; }
    uint64_t u64() const { return val_; }
    operator uint64_t() const { return val_; }
    constexpr uint32_t serdeToReadable() const { return val_; }
    static Result<ChunkSize> serdeFromReadable(uint32_t val) { return ChunkSize(val); }

   private:
    uint32_t val_;
  };
  static_assert(sizeof(ChunkSize) == sizeof(uint32_t));

  SERDE_STRUCT_FIELD(tableId, ChainTableId());
  SERDE_STRUCT_FIELD(tableVersion, ChainTableVersion());
  SERDE_STRUCT_FIELD(chunkSize, ChunkSize(0));
  SERDE_STRUCT_FIELD(stripeSize, uint32_t(0));
  SERDE_STRUCT_FIELD(chains, (std::variant<Empty, ChainRange, ChainList>{}));
  SERDE_STRUCT_FIELD(version, LayoutVersion(0));
  // Q: initial quota per chain, measured in chunks (not bytes), in [1, 254].
  // Q=G=0 is legacy mapping in files and an unspecified policy in directory templates.
  // Only NEW files resolve an unspecified policy against the filesystem default.
  // Persist the resolved pair: changing defaults must never remap existing chunks.
  // Persisting the first progressive primary/secondary file layout is an irreversible
  // on-disk format upgrade, even before chunk writes or migration completion.
  // Old Meta rewrites discard Q/G and misroute existing chunks; all inode-aware
  // components must be upgraded and validated before use. Downgrades to versions
  // without Q/G support are unsupported, even after disabling policies or migration.
  SERDE_STRUCT_FIELD(stripeQuotaChunks, uint8_t(0));
  // G: multiplicative growth of cumulative chain width, in [2, 254].
  // Widths are 1, min(W,G), min(W,G^2), ... W; boundaries are Q*width chunks.
  // Each stage stripes over newly added chains; after Q*W chunks all W chains rotate.
  // (255,255) is a force-disable template policy, inherited by child directories.
  // Exactly one 255 is invalid. Resolve force-disable to (0,0) before storing a file.
  // (0,0) inherits the filesystem default in templates; Q=8,G=4 gives 4 MiB/chain at 512 KiB/chunk.
  SERDE_STRUCT_FIELD(stripeGrowthFactor, uint8_t(0));

 public:
  static Layout newEmpty(ChainTableId table, uint32_t chunk, uint32_t stripe);
  static Layout newEmpty(ChainTableId table, ChainTableVersion tableVer, uint32_t chunk, uint32_t stripe);
  static Layout newChainList(ChainTableId table,
                             ChainTableVersion tableVer,
                             uint32_t chunk,
                             std::vector<uint32_t> chains);
  static Layout newChainList(uint32_t chunk, std::vector<flat::ChainId> chains);
  static Layout newChainRange(ChainTableId table,
                              ChainTableVersion tableVer,
                              uint32_t chunk,
                              uint32_t stripe,
                              uint32_t baseChainIndex);

  std::span<const uint32_t> getChainIndexList() const;
  ChainRef getChainOfChunk(const Inode &inode, size_t chunkIndex) const;
  // Index of the chunk holding the last byte of `length` bytes; zero for an empty file.
  uint64_t tailChunk(uint64_t length) const { return length ? (length - 1) / chunkSize.u64() : 0; }
  bool empty() const { return std::holds_alternative<Empty>(chains); }
  Result<Void> valid(bool allowEmpty) const;
  static constexpr uint8_t kDisableProgressiveStripe = 255;
  static constexpr bool validStripePolicy(uint32_t quota, uint32_t growth) {
    return (quota == 0 && growth == 0) || (quota == kDisableProgressiveStripe && growth == kDisableProgressiveStripe) ||
           (quota >= 1 && quota < kDisableProgressiveStripe && growth >= 2 && growth < kDisableProgressiveStripe);
  }
  bool progressiveStripeDisabled() const {
    return stripeQuotaChunks == kDisableProgressiveStripe && stripeGrowthFactor == kDisableProgressiveStripe;
  }
  // Call only when materializing a data layout, not when copying directory templates.
  void resolveProgressiveStripeDisable() {
    if (progressiveStripeDisabled()) stripeQuotaChunks = stripeGrowthFactor = 0;
  }
  bool progressiveStripe() const { return stripeQuotaChunks != 0 && !progressiveStripeDisabled(); }
  uint32_t chainSlot(uint64_t chunkIndex) const;
  uint32_t stripeForEndOffset(uint64_t endOffset) const;
  uint32_t roundStripe(uint64_t required) const;
  // Exclusive authorized chunk bound; zero/full-width grants cover every offset.
  uint64_t authorizedChunks(uint32_t stripe) const;
  Type type() const {
    XLOGF_IF(FATAL, chains.valueless_by_exception(), "Chains is valueless");
    return folly::variant_match(chains, [](const auto &v) { return std::decay_t<decltype(v)>::kType; });
  }
  bool operator==(const Layout &o) const { return serde::equals(*this, o); }
};

enum class InodeType : uint8_t {
  File = 0,
  Directory,
  Symlink,
  // FIFO or Unix domain socket: a name and attributes only, see Special.
  Special,
};

class ChunkId {
  /**
   * Use big endian form to keep order.
   * format: [tenent id (0x00)] + [ unused 0x_00] + [ 64bits inode id ] + [ 16bits track id ] + [ 32bits chunk num ]
   * The two leading bytes are registered in fbs/storage/ChunkIdPrefix.h:
   * byte[0] = ChunkIdPrefix::Data, byte[1] = DataChunkSubtype::File.
   * The second byte 0x01 is reserved by blob directory ids (variable length, dir inode at
   * the same bytes [2, 10); see src/client/blobdir/BlobDirectory.h) — unpack rejects them.
   */
  static constexpr uint8_t kTenent = static_cast<uint8_t>(storage::ChunkIdPrefix::Data);
  static constexpr uint8_t kReserved = static_cast<uint8_t>(storage::DataChunkSubtype::File);

  FOLLY_MAYBE_UNUSED std::array<uint8_t, 1> tenent_;
  FOLLY_MAYBE_UNUSED std::array<uint8_t, 1> reserved_;
  std::array<uint8_t, 8> inode_;
  FOLLY_MAYBE_UNUSED std::array<uint8_t, 2> track_;  // layout version
  std::array<uint8_t, 4> chunk_;

 public:
  // ChunkId(InodeId inode = InodeId(-1), uint32_t chunk = 0)
  //     : ChunkId(inode, 0, chunk) {}
  // ChunkId()
  //     : ChunkId(InodeId(-1), 0, 0) {}
  ChunkId(InodeId inode, LayoutVersion track, uint32_t chunk)
      : tenent_({kTenent}),
        reserved_({kReserved}),
        inode_(folly::bit_cast<std::array<uint8_t, 8>>(folly::Endian::big64(inode.u64()))),
        track_(folly::bit_cast<std::array<uint8_t, 2>>(folly::Endian::big16(track.toUnderType()))),
        chunk_(folly::bit_cast<std::array<uint8_t, 4>>(folly::Endian::big32(chunk))) {}

  std::string pack() const { return std::string((char *)this, sizeof(ChunkId)); }
  static Result<ChunkId> unpack(std::string_view data) {
    if (data.size() != sizeof(ChunkId)) {
      return makeError(StatusCode::kInvalidArg);
    }
    ChunkId id(InodeId(-1), LayoutVersion(0), 0);
    memcpy(&id, data.data(), sizeof(ChunkId));
    // ids of foreign namespaces (e.g. GC) would yield a bogus inode/track/chunk
    if (id.tenent_[0] != kTenent || id.reserved_[0] != kReserved) {
      return makeError(MetaCode::kNotFile, "not a file chunk id");
    }
    return id;
  }
  static Result<std::pair<ChunkId, ChunkId>> range(InodeId inodeId, LayoutVersion track, uint32_t chunkBegin = 0) {
    if (inodeId.u64() == std::numeric_limits<uint64_t>::max()) {
      return makeError(MetaCode::kNotFile, "InodeId is uint64_max");
    }
    auto begin = ChunkId(inodeId, track, chunkBegin);
    auto end = track < std::numeric_limits<uint16_t>::max() ? ChunkId(inodeId, LayoutVersion(track + 1), 0)
                                                            : ChunkId(InodeId(inodeId.u64() + 1), LayoutVersion(0), 0);
    XLOGF_IF(FATAL, begin.pack() > end.pack(), "{} {} {}, {} > {}", inodeId, track, chunkBegin, begin, end);
    return std::pair<ChunkId, ChunkId>{begin, end};
  }

  InodeId inode() const { return InodeId(folly::Endian::big64(folly::bit_cast<uint64_t>(inode_))); }
  uint16_t track() const { return folly::Endian::big16(folly::bit_cast<uint16_t>(track_)); }
  // use uint64_t to prevent error when calculate file offset or length
  uint64_t chunk() const { return folly::Endian::big32(folly::bit_cast<uint32_t>(chunk_)); }

  operator std::string() const { return pack(); }
  bool operator==(const ChunkId &o) const { return memcmp(this, &o, sizeof(*this)) == 0; }
};
static_assert(sizeof(ChunkId) == 16);

struct VersionedLength {
  SERDE_STRUCT_FIELD(length, uint64_t(0));
  SERDE_STRUCT_FIELD(truncateVer, uint64_t(0));

 public:
  static std::optional<VersionedLength> mergeHint(std::optional<VersionedLength> h1,
                                                  std::optional<VersionedLength> h2) {
    if (!h1 || !h2) {
      return std::nullopt;
    } else {
      // An older-version write may complete after truncate, so preserve the
      // larger length. For equal lengths, prefer the newer truncate version.
      if (h1->length == h2->length) {
        return h1->truncateVer >= h2->truncateVer ? h1 : h2;
      }
      return h1->length > h2->length ? h1 : h2;
    }
  }

  bool operator==(const VersionedLength &o) const { return serde::equals(*this, o); }
};

enum class SecondaryLayoutStatus {
  INVALID = 0,
  MIGRATING = 1,
  STALE = 2,
};

enum class LayoutType {
  PRIMARY = 0,
  SECONDARY = 1,
};

struct File {
  struct Flags : BitFlags<Flags, uint32_t> {
    using Base = BitFlags<Flags, uint32_t>;
    using Base::Base;
    static constexpr uint32_t kHasHole = 1;
    // Internal file state, independent of ACL/Linux inode flags. Persisted length
    // is an anchor in the last data chunk; readers resolve exact EOF from storage.
    static constexpr uint32_t kLazyEof = 1u << 1;
  };
  SERDE_STRUCT_FIELD(length, uint64_t(0));
  SERDE_STRUCT_FIELD(truncateVer, uint64_t(0));
  SERDE_STRUCT_FIELD(layout, Layout());
  SERDE_STRUCT_FIELD(flags, Flags(0));
  SERDE_STRUCT_FIELD(dynStripe, uint32_t(0));  // dynStripe = 0 means dynamic stripe size is not enabled for this file
  SERDE_STRUCT_FIELD(secondaryLayout, std::optional<Layout>());
  SERDE_STRUCT_FIELD(secondaryLayoutStatus, SecondaryLayoutStatus());
  SERDE_STRUCT_FIELD(physicalSize, std::optional<uint64_t>());
  // Sole-writer credential, in the former O_TRUNC token's wire slot. Granted to a
  // writable open finding no write session (for now only with O_TRUNC); any later
  // writable open or session close revokes it. Each grant is a fresh UUID, so no
  // request of an earlier grant can match a later one.
  SERDE_STRUCT_FIELD(exclusiveWriteToken, std::optional<Uuid>());

 public:
  File() = default;
  File(Layout layout, uint32_t dynStripe = 0)
      : layout(std::move(layout)),
        dynStripe(dynStripe) {}
  static constexpr auto kType = InodeType::File;
  Result<Void> valid() const {
    if (layout.progressiveStripeDisabled() || (secondaryLayout && secondaryLayout->progressiveStripeDisabled())) {
      return makeError(MetaCode::kInvalidFileLayout, "unresolved force-disable policy in file layout");
    }
    RETURN_ON_ERROR(layout.valid(false));
    if (secondaryLayout) RETURN_ON_ERROR(secondaryLayout->valid(false));
    return Void{};
  }
  bool hasHole() const { return flags.contains(File::Flags::kHasHole); }
  bool hasLazyEof() const { return flags.contains(File::Flags::kLazyEof); }
  Result<ChunkId> getChunkId(InodeId id, uint64_t offset, LayoutType layoutType = LayoutType::PRIMARY) const;
  Result<ChainId> getChainId(const Inode &inode,
                             size_t offset,
                             const flat::RoutingInfo &routingInfo,
                             LayoutType layoutType = LayoutType::PRIMARY) const;
  VersionedLength getVersionedLength() const { return VersionedLength{length, truncateVer}; }
  void setVersionedLength(VersionedLength v) {
    length = v.length;
    truncateVer = v.truncateVer;
  }
  bool operator==(const File &o) const { return serde::equals(*this, o); }
};

// Marks a directory as a blob directory: its contents live entirely on
// storage, addressed by chunk ids derived from (directory inode id, blob name). meta only manages
// the directory's lifecycle; put/get never reach meta.
struct BlobDirInfo {
  // Directory format: chunk id encoding, chain routing and the
  // other addressing rules of the directory. Stamped at mkdir, immutable; bumped only for
  // incompatible changes. Clients refuse newer versions (blobdir::BlobDirectory::checkDirFormat).
  static constexpr uint8_t kCurrentFormatVersion = 0;

  // Frozen: position and type must stay decodable by every released client.
  SERDE_STRUCT_FIELD(formatVersion, uint8_t(kCurrentFormatVersion));
  // Data layouts, append-only. Directory::layout is the index
  // layout and never changes; new puts place data by the last element (empty = the index layout),
  // and every generation that does not use the index layout records its own data layout. Earlier
  // elements stay so directory GC sweeps every chain that may still hold data. A non-empty list
  // requires ClientFeature::BlobDirDataLayout (ReqBase::checkInodeFeatures).
  SERDE_STRUCT_FIELD(dataLayouts, std::vector<Layout>());

 public:
  bool operator==(const BlobDirInfo &o) const { return serde::equals(*this, o); }
};

struct Directory {
  struct Lock {
    SERDE_STRUCT_FIELD(client, ClientId(Uuid::zero(), ""));

   public:
    bool operator==(const Lock &o) const { return serde::equals(*this, o); }
  };

  SERDE_STRUCT_FIELD(parent, InodeId());
  SERDE_STRUCT_FIELD(layout, Layout());
  SERDE_STRUCT_FIELD(name, std::string());
  // Legacy per-directory allocator state. Preserve its position and value on FDB read/write.
  // No longer consulted or advanced when allocating new file layouts.
  SERDE_STRUCT_FIELD(chainAllocCounter, uint32_t(-1));
  SERDE_STRUCT_FIELD(lock, std::optional<Lock>());
  SERDE_STRUCT_FIELD(blobDir, std::optional<BlobDirInfo>());

 public:
  static constexpr auto kType = InodeType::Directory;
  bool isBlobDir() const { return blobDir.has_value(); }
  Result<Void> valid() const {
    // a blob dir addresses chunks through its layout, so chains must be assigned at mkdir time
    if (isBlobDir() && layout.empty()) return INVALID("blob dir with empty layout");
    if (isBlobDir()) {
      for (const auto &dataLayout : blobDir->dataLayouts) {
        RETURN_ON_ERROR(dataLayout.valid(false));
        if (dataLayout.progressiveStripe()) return INVALID("blob dir data layout with progressive stripe");
      }
    }
    return layout.valid(true);
  }
  Result<Void> checkLock(const ClientId &client) const {
    if (lock && lock->client.uuid != client.uuid) {
      return makeError(MetaCode::kNoLock, fmt::format("locked by {}", lock->client));
    }
    return Void{};
  }
  bool operator==(const Directory &o) const { return serde::equals(*this, o); }
};

struct Symlink {
  SERDE_STRUCT_FIELD(target, Path());

 public:
  static constexpr auto kType = InodeType::Symlink;
  Result<Void> valid() const {
    if (target.empty()) return INVALID("target is empty");
    return VALID;
  }
  bool operator==(const Symlink &o) const { return serde::equals(*this, o); }
};

// A FIFO or Unix domain socket. It holds no data: the kernel of each client host implements
// the pipe or socket behind the inode locally, so it only connects processes on the same host
// (and mount). Meta hides them from clients lacking ClientFeature::SpecialInode, which cannot
// decode them; creation is gated by fuse `enable_special_files`.
struct Special {
  enum class Kind : uint8_t {
    Fifo = 0,
    Socket = 1,
  };
  SERDE_STRUCT_FIELD(kind, Kind::Fifo);

 public:
  static constexpr auto kType = InodeType::Special;
  Result<Void> valid() const {
    if (!magic_enum::enum_contains(kind)) return INVALID(fmt::format("invalid special kind {}", (int)kind));
    return VALID;
  }
  bool operator==(const Special &o) const { return serde::equals(*this, o); }
};

struct InodeData {
  SERDE_STRUCT_FIELD(type, (std::variant<File, Directory, Symlink, Special>()));
  SERDE_STRUCT_FIELD(acl, Acl());
  SERDE_STRUCT_FIELD(nlink, uint16_t(1));
  // 2023/6/1 as default inode timestamps
  SERDE_STRUCT_FIELD(atime, UtcTime(std::chrono::microseconds(1685548800ull * 1000 * 1000)));
  SERDE_STRUCT_FIELD(ctime, UtcTime(std::chrono::microseconds(1685548800ull * 1000 * 1000)));
  SERDE_STRUCT_FIELD(mtime, UtcTime(std::chrono::microseconds(1685548800ull * 1000 * 1000)));
  // The user that transferred this inode to its current owner with chown-transfer (SetAttr::chownTransfer). Set by
  // the first transfer and kept afterwards, whoever changes the owner later; absent for inodes never transferred.
  SERDE_STRUCT_FIELD(originalOwner, std::optional<flat::Uid>());

 public:
  bool needsAtimeUpdate(UtcTime candidateAtime, Duration minInterval) const {
    return candidateAtime - std::max({atime, mtime, ctime}) >= minInterval;
  }

  InodeType getType() const {
    XLOGF_IF(FATAL, type.valueless_by_exception(), "InodeType is valueless");
    return folly::variant_match(type, [](const auto &v) { return std::decay_t<decltype(v)>::kType; });
  }

#define INODE_TYPE_FUNC(type_name)                                               \
  bool is##type_name() const { return std::holds_alternative<type_name>(type); } \
  type_name &as##type_name() {                                                   \
    XLOGF_IF(FATAL, type.valueless_by_exception(), "InodeType is valueless");    \
    XLOGF_IF(FATAL,                                                              \
             !std::holds_alternative<type_name>(type),                           \
             "Inode type {} != " #type_name,                                     \
             magic_enum::enum_name(getType()));                                  \
    return std::get<type_name>(type);                                            \
  }                                                                              \
  const type_name &as##type_name() const {                                       \
    XLOGF_IF(FATAL, type.valueless_by_exception(), "InodeType is valueless");    \
    XLOGF_IF(FATAL,                                                              \
             !std::holds_alternative<type_name>(type),                           \
             "Inode type {} != " #type_name,                                     \
             magic_enum::enum_name(getType()));                                  \
    return std::get<type_name>(type);                                            \
  }
  INODE_TYPE_FUNC(File)
  INODE_TYPE_FUNC(Directory)
  INODE_TYPE_FUNC(Symlink)
  INODE_TYPE_FUNC(Special)
#undef INODE_TYPE_FUNC

  bool isBlobDir() const { return isDirectory() && asDirectory().isBlobDir(); }

  // With this persistent mode, a nonzero length is an anchor in the last data
  // chunk, not necessarily the precise EOF. Zero still describes an empty file.
  bool hasLazyEof() const { return isFile() && asFile().hasLazyEof(); }

  Result<Void> valid() const {
    XLOGF_IF(FATAL, type.valueless_by_exception(), "InodeType is valueless");
    return folly::variant_match(type, [](const auto &v) { return v.valid(); });
  }
  bool operator==(const InodeData &o) const { return serde::equals(*this, o); }
};

struct Inode : InodeData {
  SERDE_STRUCT_FIELD(id, InodeId());

 public:
  Inode() = default;
  explicit Inode(InodeId id)
      : Inode(id, {}) {}
  Inode(InodeId id, InodeData data)
      : InodeData(std::move(data)),
        id(id) {}
  InodeData &data() { return *this; }
  const InodeData &data() const { return *this; }
  Result<Void> valid() const { return data().valid(); }
  bool operator==(const Inode &o) const { return serde::equals(*this, o); }
};

struct GcInfo {
  SERDE_STRUCT_FIELD(user, flat::Uid(0));
  SERDE_STRUCT_FIELD(origPath, Path());

 public:
  bool operator==(const GcInfo &o) const { return serde::equals(*this, o); }
};

// Internal GC queues only. A batch is a task, not a filesystem inode type.
enum class GcQueueType : uint8_t {
  EntryFile,
  EntryDir,
  EntryBlob,
  ExecDir,
  ExecFile,
  Retry,
};

// Dispatch priority of a file batch inside the file execution queue: the byte is part of the key,
// a lower value sorts first. The size classes are spaced out so that further tiers can
// be inserted between them without changing the format of existing tasks.
struct GcFilePriority {
  static constexpr uint8_t kXLarge = 32;
  static constexpr uint8_t kLarge = 64;
  static constexpr uint8_t kMedium = 128;
  static constexpr uint8_t kSmall = 192;
};

// Payloads of the GC queues. Every queue type stores exactly one payload type;
// the retry queue stores any of them and records the kind in its key. Ordering and identity live
// in the key; execution payloads additionally carry an enqueue time for observability.
enum class GcTaskKind : uint8_t {
  PendingFile,
  FileBatch,
  Directory,
  Blob,
};

// One unlinked file (nlink == 0) whose inode still exists, waiting for the entry delay or
// for a session to close. Transfer removes its inode and persists the chunk-removal description.
struct GcPendingFile {
  SERDE_STRUCT_FIELD(inode, InodeId());

 public:
  bool operator==(const GcPendingFile &o) const { return serde::equals(*this, o); }
};

// A file already deleted from the metadata store whose chunks are still to be removed. Only what
// chunk removal and the audit log need is kept, not the whole inode.
struct GcFile {
  SERDE_STRUCT_FIELD(id, InodeId());
  SERDE_STRUCT_FIELD(owner, flat::Uid(0));
  SERDE_STRUCT_FIELD(length, uint64_t(0));
  SERDE_STRUCT_FIELD(layout, Layout());
  SERDE_STRUCT_FIELD(dynStripe, uint32_t(0));
  // Presence means this layout also needs deletion; MIGRATING and STALE delete identically.
  SERDE_STRUCT_FIELD(secondaryLayout, std::optional<Layout>());

 public:
  static GcFile fromInode(const Inode &inode) {
    const auto &source = inode.asFile();
    GcFile result;
    result.id = inode.id;
    result.owner = inode.acl.uid;
    result.length = source.length;
    result.layout = source.layout;
    result.dynStripe = source.dynStripe;
    if (source.secondaryLayoutStatus != SecondaryLayoutStatus::INVALID) {
      result.secondaryLayout = source.secondaryLayout;
    }
    return result;
  }
  bool operator==(const GcFile &o) const { return serde::equals(*this, o); }
};

// One execution unit of the file queue. `priority` is also the first byte of the key.
struct GcFileBatch {
  SERDE_STRUCT_FIELD(priority, GcFilePriority::kMedium);
  SERDE_STRUCT_FIELD(files, std::vector<GcFile>());
  // Written when entering exec-file; absent on tasks written by older servers.
  SERDE_STRUCT_FIELD(execEnqueuedAt, std::optional<UtcTime>());

 public:
  bool operator==(const GcFileBatch &o) const { return serde::equals(*this, o); }
};

// Work of the executions of one root that ended in a requeue, for the GC progress event log. Only
// a requeue writes it, so a crash loses the work after the latest one.
struct GcDirectoryProgress {
  SERDE_STRUCT_FIELD(executions, uint64_t(0));
  SERDE_STRUCT_FIELD(elapsedMs, uint64_t(0));
  SERDE_STRUCT_FIELD(processed, uint64_t(0));
  SERDE_STRUCT_FIELD(files, uint64_t(0));
  SERDE_STRUCT_FIELD(directories, uint64_t(0));
  SERDE_STRUCT_FIELD(replans, uint64_t(0));

 public:
  bool operator==(const GcDirectoryProgress &o) const { return serde::equals(*this, o); }
};

// One removed ordinary directory and its deletion context.
struct GcDirectoryItem {
  SERDE_STRUCT_FIELD(dir, InodeId());
  SERDE_STRUCT_FIELD(info, GcInfo());
  // Observability only, absent or zero on tasks written by older servers.
  SERDE_STRUCT_FIELD(enqueuedAt, std::optional<UtcTime>());  // When the root entered entry-dir.
  SERDE_STRUCT_FIELD(progress, GcDirectoryProgress());

 public:
  bool operator==(const GcDirectoryItem &o) const { return serde::equals(*this, o); }
};

// Roots processed serially, sharing one task quota. Completed roots are removed atomically.
struct GcDirectory {
  SERDE_STRUCT_FIELD(directories, std::vector<GcDirectoryItem>());
  // Written when entering exec-dir; refreshed for each continuation or retry.
  SERDE_STRUCT_FIELD(execEnqueuedAt, std::optional<UtcTime>());

 public:
  bool operator==(const GcDirectory &o) const { return serde::equals(*this, o); }
};

// A removed Blob directory tombstone. `sweepStarted` is persisted before a sweep so that an
// interrupted one restarts the full wait instead of trusting a partial result.
struct GcBlob {
  SERDE_STRUCT_FIELD(dir, InodeId());
  SERDE_STRUCT_FIELD(sweepStarted, false);

 public:
  bool operator==(const GcBlob &o) const { return serde::equals(*this, o); }
};

struct DirEntryData {
  SERDE_STRUCT_FIELD(id, InodeId());
  SERDE_STRUCT_FIELD(type, InodeType::File);
  SERDE_STRUCT_FIELD(dirAcl, std::optional<Acl>());
  SERDE_STRUCT_FIELD(uuid, Uuid::zero());
  // Who removed a directory and from where. Legacy `GC-Node-*` entries still carry it and the
  // migration passes it to the GC task payload; new GC tasks never live in the directory tree.
  SERDE_STRUCT_FIELD(gcInfo, std::optional<GcInfo>());
  // The kind of a Special entry, so a plain listing can report DT_FIFO / DT_SOCK without loading
  // the inode. Set exactly for type Special; rename and hardlink carry it over.
  SERDE_STRUCT_FIELD(specialKind, std::optional<Special::Kind>());

 public:
#define INODE_TYPE_FUNC(type_name) \
  bool is##type_name() const { return type == InodeType::type_name; }

  INODE_TYPE_FUNC(File)
  INODE_TYPE_FUNC(Directory)
  INODE_TYPE_FUNC(Symlink)
  INODE_TYPE_FUNC(Special)
#undef INODE_TYPE_FUNC

  Result<Void> valid() const {
    if (!magic_enum::enum_contains(type)) return INVALID(fmt::format("invalid type {}", (int)type));
    if ((type == InodeType::Directory) != dirAcl.has_value())
      return INVALID(fmt::format("type {}, dirAcl {}", (type == InodeType::Directory), dirAcl.has_value()));
    if (specialKind && (type != InodeType::Special || !magic_enum::enum_contains(*specialKind)))
      return INVALID(fmt::format("type {}, specialKind {}", magic_enum::enum_name(type), (int)*specialKind));
    return VALID;
  }
  bool operator==(const DirEntryData &o) const { return serde::equals(*this, o); }
};

struct DirEntry : DirEntryData {
  SERDE_STRUCT_FIELD(parent, InodeId());
  SERDE_STRUCT_FIELD(name, std::string());

 public:
  DirEntry() = default;
  DirEntry(InodeId parent, std::string name, DirEntryData data = {})
      : DirEntryData(std::move(data)),
        parent(parent),
        name(std::move(name)) {}
  DirEntryData &data() { return *this; }
  const DirEntryData &data() const { return *this; }
  Result<Void> valid() const { return data().valid(); }
  bool operator==(const DirEntry &o) const { return serde::equals(*this, o); }
};

}  // namespace hf3fs::meta

template <>
struct hf3fs::serde::SerdeMethod<hf3fs::meta::InodeType> {
  static constexpr std::string_view serdeToReadable(hf3fs::meta::InodeType t) { return magic_enum::enum_name(t); }
};

FMT_BEGIN_NAMESPACE

template <>
struct formatter<hf3fs::meta::InodeType> : formatter<std::string_view> {
  template <typename FormatContext>
  auto format(hf3fs::meta::InodeType type, FormatContext &ctx) const {
    return fmt::format_to(ctx.out(), "{}", magic_enum::enum_name(type));
  }
};

template <>
struct formatter<hf3fs::meta::ChunkId> : formatter<std::string_view> {
  template <typename FormatContext>
  auto format(hf3fs::meta::ChunkId chunk, FormatContext &ctx) const {
    return fmt::format_to(ctx.out(), "{}-{}-{}", chunk.inode(), chunk.track(), chunk.chunk());
  }
};

template <>
struct formatter<hf3fs::meta::Layout::ChunkSize> : formatter<std::string_view> {
  template <typename FormatContext>
  auto format(hf3fs::meta::Layout::ChunkSize chunk, FormatContext &ctx) const {
    return fmt::format_to(ctx.out(), "{}", (uint64_t)chunk);
  }
};

template <>
struct formatter<hf3fs::meta::VersionedLength> : formatter<std::string_view> {
  template <typename FormatContext>
  auto format(hf3fs::meta::VersionedLength v, FormatContext &ctx) const {
    return fmt::format_to(ctx.out(), "{}@{}", v.length, v.truncateVer);
  }
};

FMT_END_NAMESPACE
