#pragma once

#include <array>
#include <boost/detail/bitmask.hpp>
#include <cstdint>
#include <fcntl.h>
#include <folly/logging/xlog.h>
#include <optional>
#include <scn/scn.h>
#include <scn/tuple_return.h>
#include <stdexcept>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>

#include "common/app/ClientId.h"
#include "common/serde/Serde.h"
#include "common/serde/SerdeComparisons.h"
#include "common/utils/Path.h"
#include "common/utils/Result.h"
#include "common/utils/StringUtils.h"
#include "common/utils/StrongType.h"
#include "common/utils/UtcTime.h"
#include "common/utils/UtcTimeSerde.h"
#include "fbs/core/user/User.h"
#include "fmt/core.h"
#include "scn/scan/scan.h"

#define VALID Void()
#define INVALID(str) makeError(StatusCode::kInvalidArg, str)

#define FS_CHAIN_ALLOCATION_FL \
  FS_INDEX_FL /* legacy attr 'I'; preserved for stored ACL compatibility, no allocation effect */
#define FS_NEW_CHUNK_ENGINE \
  FS_SECRM_FL /* legacy attr 's'; preserved for stored ACL compatibility, no inode allocation effect */
#define FS_FL_SUPPORTED (FS_IMMUTABLE_FL | FS_CHAIN_ALLOCATION_FL | FS_NEW_CHUNK_ENGINE | FS_HUGE_FILE_FL)
#define FS_FL_INHERITABLE (FS_CHAIN_ALLOCATION_FL | FS_NEW_CHUNK_ENGINE)

namespace hf3fs::meta {

using flat::Gid;
using flat::Permission;
using flat::Uid;
using flat::UserAttr;
using flat::UserInfo;

// see: ioctl_iflags
STRONG_TYPEDEF(uint32_t, IFlags);

struct SessionInfo {
  SERDE_STRUCT_FIELD(client, ClientId::zero());
  SERDE_STRUCT_FIELD(session, Uuid::zero());

 public:
  SessionInfo() = default;
  SessionInfo(ClientId client, Uuid session)
      : client(client),
        session(session) {}
  constexpr bool valid() const { return client != ClientId::zero() && session != Uuid::zero(); }
  constexpr operator bool() const { return valid(); }
};

enum AccessType {
  EXEC = 1,
  WRITE = 2,
  READ = 4,
};

BOOST_BITMASK(AccessType)

template <typename C, typename T>
class BitFlags {
 public:
  using Self = C;
  constexpr BitFlags(T val = 0)
      : val_(val) {}
  using is_serde_copyable = void;

  T mask(T m) const { return val_ & m; }
  bool contains(T bits) const { return mask(bits) == bits; }
  void set(T bits) { val_ |= bits; }
  void clear(T bits) { val_ &= (~bits); }

  T toUnderType() const { return val_; }
  operator const T &() const { return val_; }
  operator T &() { return val_; }
  Self operator|(const T other) const { return Self(val_ | other); }

  std::string serdeToReadable() const { return fmt::format("{:x}", val_); }

  static Result<Self> serdeFromReadable(std::string_view str) {
    auto [r, v] = scn::scan_tuple<T>(str, "{:x}");
    if (!r)
      return makeError(StatusCode::kDataCorruption,
                       fmt::format("SCN({}): {}", magic_enum::enum_name(r.error().code()), r.error().msg()));
    return Self(v);
  }

 private:
  T val_;
};

class OpenFlags : public BitFlags<OpenFlags, int32_t> {
 public:
  using Base = BitFlags<OpenFlags, int32_t>;
  using Base::Base;

  AccessType accessType() const {
    switch (mask(O_ACCMODE)) {
      case O_RDONLY:
        return AccessType::READ;
      case O_WRONLY:
        return AccessType::WRITE;
      case O_RDWR:
      default:
        return AccessType::READ | AccessType::WRITE;
    }
  }
  operator AccessType() const { return accessType(); }

  Result<Void> valid() const {
    if (contains(O_DIRECTORY)) {
      if (accessType() != AccessType::READ) return makeError(StatusCode::kInvalidArg, "O_DIRECTORY & WRITE");
      if (contains(O_TRUNC)) return makeError(StatusCode::kInvalidArg, "O_DIRECTORY & O_TRUNC");
    }
    return Void{};
  }
};

class AtFlags : public BitFlags<AtFlags, int32_t> {
 public:
  explicit AtFlags(int32_t val = 0)
      : BitFlags<AtFlags, int32_t>(val) {}

  Result<Void> valid() const { return Void{}; }
  bool followLastSymlink() const { return contains(AT_SYMLINK_FOLLOW) && !contains(AT_SYMLINK_NOFOLLOW); }
};

class InodeId {
 public:
  // Use little endian form as key in FoundationDB, it helps to avoid hot spot
  using Key = std::array<uint8_t, 8>;
  using is_serde_copyable = void;

  static constexpr size_t trees() { return 2; }
  static constexpr InodeId root() { return InodeId(0); }
  static constexpr InodeId gcRoot() { return InodeId(1); }
  // In a conditional stat reply: the client's copy is current and no inode is
  // sent. No real inode has this id (see normalMax()).
  static constexpr InodeId unchanged() { return InodeId(~0ull); }

  // InodeId: 0 ~ 0x01ffffffffffffff
  // Bit 56 is reserved (formerly selected the chunk engine). Preserve existing IDs
  // with this bit set; new allocations must stay below it.
  static constexpr uint64_t kNewChunkEngineMask = (1ull << 56);
  static_assert(kNewChunkEngineMask == 0x0100000000000000ull);
  static constexpr InodeId normalMax() { return InodeId((kNewChunkEngineMask << 1) - 1); }

  // ---- client-virtual inode id space ----
  //
  // A virtual id is (tag << 60) | payload. Virtual inodes are minted by the
  // fuse client for the /3fs-virt tree, never sent to the meta/storage
  // services and never persisted, so this layout is client-internal. Normal
  // ids stay below 2^57 (normalMax), so their tag is always kNone: virtual
  // and normal ids are disjoint by construction. That disjointness is the
  // one hard constraint - normal ids round-trip through st_ino as raw u64
  // (statx -> usrbio shared memory -> fuse client).
  //
  // THE TAG IS THE SERVING NODE: the fuse client routes an id to its
  // VirtNode by tag alone (see virtNodeOf in fuse/virt/VirtTree.cc). Within a
  // tag, payload 0 is the node's own directory inode and payloads above 0
  // are entries whose meaning is the node's private business, defined right
  // below so the whole space reads in one place.
  //
  // To add a virtual node: assign the next free tag, define its ids here,
  // and add its case in virtNodeOf.
  enum class VirtTag : uint64_t {
    kNone = 0,  // normal ids
    // 0x1..0x4 free for future virtual nodes
    kBlobUsrbio = 0x5,     // per-blob-dir USRBIO control file; payload = real id
    kMetaJson = 0x6,       // /3fs-virt/meta-json command file
    kBlobDelete = 0x7,     // per-blob-dir delete portal and its command files
    kBlobAtomicPut = 0x8,  // one directory per real blob dir; payload = real id
    kBlob = 0x9,
    kVersion = 0xA,
    kSetConf = 0xB,
    kGetConf = 0xC,
    kIov = 0xD,
    kRmRf = 0xE,
    kRoot = 0xF,
  };
  static constexpr int kVirtTagShift = 60;
  static constexpr uint64_t kVirtPayloadMask = (1ull << kVirtTagShift) - 1;
  // fail bad virtual-id construction: a compile error when reached in
  // constant evaluation, a FATAL log at runtime
  static constexpr void virtCheck(bool ok, const char *msg) {
    if (!ok) {
      if (std::is_constant_evaluated()) {
        throw std::logic_error(msg);
      }
      XLOGF(FATAL, "{}", msg);
    }
  }
  static constexpr InodeId makeVirt(VirtTag tag, uint64_t payload = 0) {
    virtCheck((payload & kVirtPayloadMask) == payload, "virt payload overflows into the tag");
    return InodeId((uint64_t(tag) << kVirtTagShift) | payload);
  }
  constexpr VirtTag virtTag() const { return VirtTag(val_ >> kVirtTagShift); }
  constexpr uint64_t virtPayload() const { return val_ & kVirtPayloadMask; }
  constexpr bool isVirt() const { return virtTag() != VirtTag::kNone; }

  // /3fs-virt: 0xf000000000000000
  static constexpr InodeId virt() { return makeVirt(VirtTag::kRoot); }

  // /3fs-virt/rm-rf: 0xe000000000000000; payload 1 + id is the one-shot
  // reply symlink for an rm-rf/mv that removed an entry under parent dir
  // `id` (payloads up to normalMax + 1 fit with room to spare)
  static constexpr InodeId rmRf() { return makeVirt(VirtTag::kRmRf); }
  static constexpr InodeId rmRfTemporary(InodeId toRemove) { return makeVirt(VirtTag::kRmRf, toRemove.u64() + 1); }
  constexpr bool isRmRfTemporary() const { return virtTag() == VirtTag::kRmRf && virtPayload() != 0; }

  // /3fs-virt/iovs: 0xd000000000000000. the payload space is carved up
  // range-by-range - the dir at 0, the submit-ios semaphores right after,
  // iov descriptors 1:1 from kIovEntryBase, and fixed entries from the reserved
  // 1 << 59 payload. Every entry point checks its range, so ids from
  // different ranges cannot collide
  static constexpr InodeId iovDir() { return makeVirt(VirtTag::kIov); }
  static constexpr InodeId iorPoll() { return makeVirt(VirtTag::kIov, 1ull << 59); }
  // the symlink listing the registration features the daemon accepts
  static constexpr InodeId iovFeatures() { return makeVirt(VirtTag::kIov, (1ull << 59) + 1); }
  // the submit semaphore's names: one per former ring priority, all aliases of the same semaphore
  static constexpr int kIovSemCount = 3;
  static constexpr InodeId iovSem(int alias) {
    virtCheck(0 <= alias && alias < kIovSemCount, "iov sem alias out of range");
    return makeVirt(VirtTag::kIov, 1 + alias);
  }
  static constexpr uint64_t kIovEntryBase = 1 + kIovSemCount;
  static constexpr InodeId iov(int iovd) {
    virtCheck(iovd >= 0, "negative iov descriptor");
    return makeVirt(VirtTag::kIov, kIovEntryBase + iovd);
  }

  // /3fs-virt/get-conf: 0xc000000000000000; payload 1 + k is config entry k
  static constexpr InodeId getConf() { return makeVirt(VirtTag::kGetConf); }
  static constexpr InodeId confEntry(uint64_t kidx) {
    virtCheck(kidx < kVirtPayloadMask, "conf entry index out of range");
    return makeVirt(VirtTag::kGetConf, 1 + kidx);
  }
  // /3fs-virt/set-conf: 0xb000000000000000; no entry ids of its own, its
  // lookups resolve to the canonical get-conf entries
  static constexpr InodeId setConf() { return makeVirt(VirtTag::kSetConf); }

  // /3fs-virt/version: 0xa000000000000000; a symlink whose target is the
  // fuse client's build version string
  static constexpr InodeId fuseVersion() { return makeVirt(VirtTag::kVersion); }

  // blob directory entries: 0x9000000000000001 and
  // up. The payload is a per-mount monotonic sequence minted by the fuse client's
  // BlobDirTable and never reused. Immutability is per generation state, not per id: a
  // vino points at one immutable generation at a time, and a local in-place replace may
  // swap that state under the same vino - safe because blob opens are always direct_io
  // (the kernel caches no data pages for them), while remote generation changes converge
  // by minting a fresh vino at lookup/list time. Payload 0 is reserved: kBlob has no
  // directory of its own - a blob dir itself is a real meta inode.
  static constexpr InodeId blobEntry(uint64_t seq) {
    virtCheck(seq != 0 && seq <= kVirtPayloadMask, "blob entry seq out of range");
    return makeVirt(VirtTag::kBlob, seq);
  }
  constexpr bool isBlobEntry() const { return virtTag() == VirtTag::kBlob && virtPayload() != 0; }

  // Delete portal directories use the real directory id. Command files use
  // bit 59 plus a per-mount sequence, disjoint from real ids (below 2^57).
  static constexpr uint64_t kBlobDeleteEntryBit = 1ull << 59;
  static constexpr InodeId blobDeleteDir(InodeId dir) {
    virtCheck(dir.u64() <= normalMax().u64(), "blob delete needs a real directory id");
    return makeVirt(VirtTag::kBlobDelete, dir.u64());
  }
  static constexpr InodeId blobDeleteEntry(uint64_t seq) {
    virtCheck(seq != 0 && seq < kBlobDeleteEntryBit, "blob delete entry seq out of range");
    return makeVirt(VirtTag::kBlobDelete, kBlobDeleteEntryBit | seq);
  }

  // Per-blob-dir USRBIO control files use the real
  // directory id as payload; the id rides st_ino into USRBIO submissions.
  static constexpr InodeId blobUsrbio(InodeId dir) {
    virtCheck(dir.u64() <= normalMax().u64(), "blob usrbio needs a real directory id");
    return makeVirt(VirtTag::kBlobUsrbio, dir.u64());
  }

  static constexpr InodeId metaJson() { return makeVirt(VirtTag::kMetaJson); }

  explicit constexpr InodeId(uint64_t val = 0)
      : val_(val) {}

  // InodeId &operator=(uint64_t val) {
  //   val_ = val;
  //   return *this;
  // }

  Key packKey() const {
    auto le = folly::Endian::little(val_);
    return folly::bit_cast<Key>(le);
  }
  static InodeId unpackKey(const Key &key) {
    auto le = folly::bit_cast<uint64_t>(key);
    return InodeId(folly::Endian::little(le));
  }

  // "0x" + 16 lowercase hex digits
  std::string toHexString() const {
    std::string out = "0x";
    appendHexString(out, val_, HexCase::kLower);
    return out;
  }
  std::string serdeToReadable() const { return toHexString(); }
  static Result<InodeId> serdeFromReadable(const std::string &str) {
    uint64_t val = -1;
    if (!scn::scan(str, "{:i}", val)) {
      return MAKE_ERROR_F(StatusCode::kInvalidArg, "failed to parse {}", str);
    }
    return InodeId(val);
  }
  operator folly::dynamic() const { return toHexString(); }
  constexpr uint64_t u64() const { return val_; }
  // constexpr operator uint64_t() const { return u64(); }
  constexpr auto operator<=>(const InodeId &o) const { return this->val_ <=> o.val_; }
  constexpr auto operator==(const InodeId &o) const { return this->val_ == o.val_; }

  bool isTreeRoot() const { return *this == root() || *this == gcRoot(); }

 private:
  uint64_t val_;
};

// virtual and normal ids are disjoint by construction; all that needs
// checking is that both payload users actually fit in the payload bits:
// normal ids under tag kNone, and the largest rmRfTemporary payload
static_assert(InodeId::normalMax().u64() == 0x01ffffffffffffffull);
static_assert(!InodeId::normalMax().isVirt());
static_assert(InodeId::normalMax().u64() + 1 <= InodeId::kVirtPayloadMask);

// spot-check the layout
static_assert(InodeId::virt().u64() == 0xf000000000000000ull);
static_assert(InodeId::rmRf().u64() == 0xe000000000000000ull);
static_assert(InodeId::iovDir().u64() == 0xd000000000000000ull);
static_assert(InodeId::iovSem(0).u64() == 0xd000000000000001ull);
// the last sem and the first iov entry are adjacent: the ranges neither overlap nor leave a gap
static_assert(InodeId::iovSem(InodeId::kIovSemCount - 1).u64() + 1 == InodeId::iov(0).u64());
static_assert(InodeId::iov(0).u64() == 0xd000000000000004ull);
static_assert(InodeId::iovFeatures().u64() == InodeId::iorPoll().u64() + 1);
static_assert(InodeId::getConf().u64() == 0xc000000000000000ull);
static_assert(InodeId::setConf().u64() == 0xb000000000000000ull);
static_assert(InodeId::fuseVersion().u64() == 0xa000000000000000ull);
static_assert(InodeId::rmRfTemporary(InodeId(0)).u64() == 0xe000000000000001ull);
static_assert(InodeId::rmRfTemporary(InodeId(0)).isRmRfTemporary());
static_assert(InodeId::rmRfTemporary(InodeId::normalMax()).isRmRfTemporary());
static_assert(!InodeId::rmRf().isRmRfTemporary());
static_assert(!InodeId::setConf().isRmRfTemporary());
static_assert(InodeId::blobEntry(1).u64() == 0x9000000000000001ull);
static_assert(InodeId::blobEntry(1).isVirt() && InodeId::blobEntry(1).isBlobEntry());
static_assert(!InodeId::setConf().isBlobEntry() && !InodeId::normalMax().isBlobEntry());

struct PathAt {
  SERDE_STRUCT_FIELD(parent, InodeId(0));
  SERDE_STRUCT_FIELD(path, std::optional<Path>());

 public:
  PathAt(InodeId parent = InodeId::root())
      : PathAt(parent, std::nullopt) {}
  PathAt(Path path)
      : PathAt(InodeId::root(), std::move(path)) {}
  PathAt(std::string path)
      : PathAt(Path(path)) {}
  PathAt(const char *p)
      : PathAt(Path(p)) {}
  PathAt(InodeId parent, std::optional<Path> path)
      : parent(parent),
        path(std::move(path)) {}
  Result<Void> validForCreate() const {
    if (!path.has_value() || path->empty()) return INVALID("path not set");
    if (!path->has_filename()) return INVALID("doesn't have filename");
    if (path->filename_is_dot()) return INVALID("filename is .");
    if (path->filename_is_dot_dot()) return INVALID("filename is ..");
    if (path->filename() == "/") return INVALID("filename is /");
    return VALID;
  }
  bool operator==(const PathAt &o) const { return serde::equals(*this, o); }
};

}  // namespace hf3fs::meta

template <>
struct std::hash<hf3fs::meta::InodeId> {
  size_t operator()(const hf3fs::meta::InodeId &id) const { return robin_hood::hash_int(id.u64()); }
};

// Requests carry the x86 values of the open flags. On ARM, the values of O_DIRECTORY and O_DIRECT are swapped, and so
// are those of O_NOFOLLOW and O_LARGEFILE.
template <>
struct hf3fs::serde::SerdeMethod<hf3fs::meta::OpenFlags> {
  static constexpr int32_t swapArmFlags(int32_t flags) {
#if defined(__arm__) || defined(__aarch64__)
    return (flags & ~0740000) | (flags & 0140000) << 2 | (flags & 0600000) >> 2;
#else
    static_assert(O_DIRECTORY == 0200000 && O_DIRECT == 0040000 && O_NOFOLLOW == 0400000);
    return flags;
#endif
  }
  static constexpr auto serdeTo(const hf3fs::meta::OpenFlags &flags) { return swapArmFlags(flags.toUnderType()); }
  static Result<hf3fs::meta::OpenFlags> serdeFrom(int32_t flags) { return hf3fs::meta::OpenFlags(swapArmFlags(flags)); }
};

template <>
struct hf3fs::serde::SerdeMethod<hf3fs::meta::InodeId> {
  static constexpr auto serdeTo(const hf3fs::meta::InodeId &id) { return id.u64(); }
  static Result<hf3fs::meta::InodeId> serdeFrom(uint64_t id) { return hf3fs::meta::InodeId(id); }
};

FMT_BEGIN_NAMESPACE

template <>
struct formatter<hf3fs::meta::InodeId> : formatter<std::string_view> {
  template <typename FormatContext>
  auto format(const hf3fs::meta::InodeId &id, FormatContext &ctx) const {
    return fmt::format_to(ctx.out(), "0x{:016x}", id.u64());
  }
};

FMT_END_NAMESPACE
