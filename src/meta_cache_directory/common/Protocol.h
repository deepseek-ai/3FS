#pragma once

#include <algorithm>
#include <cstdint>
#include <folly/Portability.h>
#include <folly/experimental/coro/Sleep.h>
#include <folly/hash/SpookyHashV2.h>
#include <folly/lang/Bits.h>
#include <folly/logging/xlog.h>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include "common/kv/KeyPrefix.h"
#include "common/net/ib/RDMABuf.h"
#include "common/serde/SerdeComparisons.h"
#include "common/serde/SerdeHelper.h"
#include "common/utils/Address.h"
#include "common/utils/Result.h"
#include "common/utils/UtcTime.h"
#include "common/utils/Uuid.h"

namespace hf3fs::meta_cache_directory {

// Wire-format and layout constants. They are persisted in control records
// and compiled into every client and server binary, so changing any of them
// breaks compatibility with existing data and deployments.
// Version 0 marks unpublished history and must never produce cache binaries.
inline constexpr uint32_t kFormatVersion = 1;
static_assert(kFormatVersion > 0, "Unreleased meta cache protocol must not be built");
inline constexpr uint8_t kBucketBits = 33, kShardBits = 7;
// Key prefixes for control records and commit fence tokens; each is exactly
// four bytes so that encoded keys stay in the small-string buffer.
inline constexpr std::string_view kControlPrefix = kv::toStr(kv::KeyPrefix::MetaCacheControl);
inline constexpr std::string_view kFencePrefix = kv::toStr(kv::KeyPrefix::MetaCacheFence);
static_assert(kControlPrefix.size() == 4 && kFencePrefix.size() == 4, "cache key prefixes must be four bytes");
// Commit fence tokens are drawn uniformly per attempt. A recovery barrier on
// one token only disturbs the in-flight attempts that drew the same token, so
// the count trades key-space size against that collision probability; 1e5
// keeps it negligible at realistic write concurrency while the key stays small.
inline constexpr uint32_t kFenceTokenCount = 100000;
inline constexpr Duration kPermitTTL = 5_s;
// Covers clock-rate ratio beta/alpha <= 1.5. CLOCK_BOOTTIME includes suspend.
inline constexpr Duration kTransitionWait = 7500_ms;

// Waits until `wait` has elapsed since `confirmedAt`.
inline CoTask<void> waitTransition(BootTime confirmedAt, Duration wait) {
  const auto deadline = confirmedAt + std::chrono::nanoseconds(wait);
  while (true) {
    const auto remaining = deadline - BootClock::now();
    if (remaining <= std::chrono::nanoseconds::zero()) co_return;
    // Round up: a sub-microsecond remainder must not turn into a busy loop.
    auto sleepFor = std::chrono::duration_cast<std::chrono::microseconds>(remaining);
    if (sleepFor < remaining) ++sleepFor;
    co_await folly::coro::sleep(sleepFor);
  }
}

inline constexpr uint64_t kVersionLimit = uint64_t{1} << 63;
inline constexpr uint64_t kLocked = UINT64_MAX;
// Every published version and upper bound is a nonnegative int64.
inline constexpr bool isCacheVersion(uint64_t version) { return version < kVersionLimit; }
// Versions obtained from the kv engine itself (read or committed versions) are
// always nonnegative; anything else is a programming error such as reading the
// committed version of a transaction that never committed.
inline uint64_t requireCacheVersion(int64_t version) {
  XLOGF_IF(FATAL, version < 0, "Version {} cannot be encoded by Cache Directory", version);
  return uint64_t(version);
}

// The mapping is a cluster-wide immutable contract, including the domain seeds. Point
// and prefix dependencies share storage but have distinct hash domains.
// The protocol has no online layout upgrades and no per-store overrides: the geometry is
// compiled into every binary and is not carried in the descriptor.
struct Layout {
  static constexpr uint32_t bucketBits = kBucketBits;
  static constexpr uint32_t shardBits = kShardBits;

  static constexpr uint64_t bucketCount() { return uint64_t{1} << bucketBits; }
  static constexpr uint64_t bucketsPerShard() { return uint64_t{1} << (bucketBits - shardBits); }
  static constexpr uint32_t shardCount() { return uint32_t{1} << shardBits; }
  static constexpr uint32_t shardFor(uint64_t bucket) { return bucket >> (bucketBits - shardBits); }
  static constexpr uint64_t localBucket(uint64_t bucket) { return bucket & (bucketsPerShard() - 1); }
  static constexpr uint64_t shardBytes() { return bucketsPerShard() * sizeof(uint64_t); }
};

static_assert(kBucketBits > 0 && kBucketBits <= 33 && kShardBits <= 8 && kShardBits <= kBucketBits,
              "invalid cache directory layout");

// Two independent binary key families, both fitting std::string's small buffer:
//   control:      RDCC + 1-byte shard
//   commit fence: RDCF + 4-byte token (big endian)
// The control key is also the shard's lifecycle fence: every business write
// declares a read conflict on it, and every lifecycle transition writes it.
// Commit fence tokens are drawn per business attempt, independently of buckets.
struct ControlKeys {
  static String control(uint32_t shard) {
    XLOGF_IF(FATAL, shard >= Layout::shardCount(), "cache shard {} is out of range", shard);
    String key(kControlPrefix);
    key.push_back(static_cast<char>(shard));
    return key;
  }
  static String fence(uint32_t token) {
    XLOGF_IF(FATAL, token >= kFenceTokenCount, "cache fence token {} is out of range", token);
    String key(kFencePrefix);
    const auto encoded = folly::Endian::big(token);
    key.append(reinterpret_cast<const char *>(&encoded), sizeof(encoded));
    return key;
  }
};

struct Dependency {
  enum class Kind : uint8_t { Point = 1, Prefix = 2 };
  Kind kind;
  std::string key;
  static Dependency point(std::string_view key) { return {Kind::Point, std::string(key)}; }
  static Dependency prefix(std::string_view key) { return {Kind::Prefix, std::string(key)}; }

  // Format 1: SpookyHashV2 over the key bytes, using kind as the fixed seed
  // (point=1, prefix=2). Pin the mapping in TestProtocol; changing it requires
  // a new format version. Folly's SpookyHash uses native-endian word loads.
  static uint64_t bucketFor(Kind kind, std::string_view key) {
    static_assert(folly::kIsLittleEndian, "cache bucket mapping requires little-endian SpookyHashV2");
    return folly::hash::SpookyHashV2::Hash64(key.data(), key.size(), static_cast<uint64_t>(kind)) &
           (Layout::bucketCount() - 1);
  }
  uint64_t bucket() const { return bucketFor(kind, key); }

  // Sorted, deduplicated write buckets for a complete dependency set. Only
  // this process builds dependencies, so an unknown kind is a bug.
  static std::vector<uint64_t> buckets(std::span<const Dependency> dependencies) {
    std::vector<uint64_t> buckets;
    buckets.reserve(dependencies.size());
    for (const auto &dependency : dependencies) {
      XLOGF_IF(FATAL,
               dependency.kind != Kind::Point && dependency.kind != Kind::Prefix,
               "unknown cache dependency kind {}",
               static_cast<int>(dependency.kind));
      buckets.push_back(dependency.bucket());
    }
    std::sort(buckets.begin(), buckets.end());
    buckets.erase(std::unique(buckets.begin(), buckets.end()), buckets.end());
    return buckets;
  }
};

// One identity per Writer lifetime and an attempt number unique within it. The
// server only rejects attempts it has actually closed, so begin/finish may
// arrive out of order without relying on sequence ordering.
struct AttemptId : serde::SerdeHelper<AttemptId> {
  SERDE_STRUCT_FIELD(clientId, Uuid::zero());
  SERDE_STRUCT_FIELD(sequence, uint64_t(0));

 public:
  AttemptId() = default;
  AttemptId(Uuid client, uint64_t number)
      : clientId(client),
        sequence(number) {}
  bool valid() const { return clientId != Uuid::zero() && sequence != 0; }
  bool operator==(const AttemptId &other) const { return clientId == other.clientId && sequence == other.sequence; }
  bool operator<(const AttemptId &other) const {
    return std::tie(clientId, sequence) < std::tie(other.clientId, other.sequence);
  }
};

// How the commit version of one write attempt is bounded if its outcome is
// unknown. Fixed by the writer before begin and immutable for the attempt:
//   Token:   the attempt declared a read conflict on ControlKeys::fence(token);
//            a write barrier on that key later yields the bound.
//   Version: the deployment guarantees commit <= value for this attempt. The
//            value is a safe bound immediately, even if it is in the future:
//            caches with readVersion < value cannot pass validation.
// Neither the Directory nor elapsed wall time can establish the Version
// guarantee; it is a deployment contract.
struct CommitFence : serde::SerdeHelper<CommitFence> {
  enum class Kind : uint8_t { Invalid = 0, Token = 1, Version = 2 };
  SERDE_STRUCT_FIELD(kind, Kind::Invalid);
  SERDE_STRUCT_FIELD(value, uint64_t(0));

 public:
  static CommitFence token(uint32_t token) {
    CommitFence fence;
    fence.kind = Kind::Token;
    fence.value = token;
    return fence;
  }
  static CommitFence version(uint64_t version) {
    CommitFence fence;
    fence.kind = Kind::Version;
    fence.value = version;
    return fence;
  }
  bool isVersion() const { return kind == Kind::Version; }
  Result<Void> validate() const {
    if ((kind == Kind::Token && value < kFenceTokenCount) ||
        (kind == Kind::Version && value > 0 && isCacheVersion(value))) {
      return Void{};
    }
    return makeError(StatusCode::kInvalidArg, "invalid cache commit fence");
  }
  bool operator==(const CommitFence &other) const { return kind == other.kind && value == other.value; }
};

struct Word {
  uint64_t raw = 0;
  bool isLocked() const { return raw == kLocked; }
  static Result<Word> decode(uint64_t raw) {
    if (!isCacheVersion(raw) && raw != kLocked)
      return makeError(StatusCode::kDataCorruption, "invalid cache directory public word");
    return Word{raw};
  }
  static Result<Word> version(uint64_t version) {
    if (!isCacheVersion(version)) return makeError(StatusCode::kInvalidArg, "invalid cache version");
    return Word{version};
  }
};

// CPU-published, aligned words; readers have RDMA READ access on every NIC.
// The instance id is the identity of one serving process per shard: it is
// drawn at startup, named by every RPC and permit, and burned for good once the
// instance is retired. Install baselines compare instance ids for that reason.
struct ShardDescriptor : serde::SerdeHelper<ShardDescriptor> {
  SERDE_STRUCT_FIELD(formatVersion, kFormatVersion);
  SERDE_STRUCT_FIELD(instanceId, Uuid::zero());
  SERDE_STRUCT_FIELD(shard, uint32_t(0));
  SERDE_STRUCT_FIELD(addresses, std::vector<net::Address>{});
  SERDE_STRUCT_FIELD(memory, net::RDMARemoteBuf{});
  // This directory raises equal-version finishes above that version, so a
  // validated committed mutation may be cached without rereading its snapshot.
  // Missing on old directory descriptors: only snapshot-derived values are safe.
  SERDE_STRUCT_FIELD(commitValueCache, false);

 public:
  // Descriptors only come from this process or from a control record that
  // Control::decode has already checked, so an invalid one is a bug.
  bool valid() const {
    return formatVersion == kFormatVersion && instanceId != Uuid::zero() && shard < Layout::shardCount() &&
           memory.valid() && memory.addr() % 8 == 0 && memory.size() == Layout::shardBytes() && !addresses.empty();
  }
  void check() const { XLOGF_IF(FATAL, !valid(), "invalid cache directory shard descriptor for shard {}", shard); }
  net::RDMARemoteBuf bucket(uint64_t globalBucket) const {
    XLOGF_IF(FATAL,
             globalBucket >= Layout::bucketCount() || Layout::shardFor(globalBucket) != shard,
             "bucket {} does not belong to cache directory shard {}",
             globalBucket,
             shard);
    return memory.subrange(Layout::localBucket(globalBucket) * sizeof(uint64_t), sizeof(uint64_t));
  }
  bool operator==(const ShardDescriptor &other) const { return serde::equals(*this, other); }
};

}  // namespace hf3fs::meta_cache_directory
