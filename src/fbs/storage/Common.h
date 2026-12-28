#pragma once

#include <array>
#include <bit>
#include <boost/detail/bitmask.hpp>
#include <charconv>
#include <compare>
#include <cstdint>
#include <cstring>
#include <fmt/chrono.h>
#include <folly/Expected.h>
#include <folly/experimental/symbolizer/Symbolizer.h>
#include <folly/hash/Checksum.h>
#include <iterator>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "client/mgmtd/RoutingInfo.h"
#include "common/app/ClientId.h"
#include "common/net/RDMAPull.h"
#include "common/net/ib/RDMABuf.h"
#include "common/serde/RequestUserInfo.h"
#include "common/serde/Serde.h"
#include "common/utils/Crc32c.h"
#include "common/utils/DiskMediaType.h"
#include "common/utils/Reflection.h"
#include "common/utils/Result.h"
#include "common/utils/StringUtils.h"
#include "common/utils/StrongType.h"
#include "common/utils/UtcTime.h"
#include "common/utils/Uuid.h"
#include "fbs/core/user/User.h"
#include "fbs/mgmtd/MgmtdTypes.h"
#include "fbs/mgmtd/NodeInfo.h"

namespace hf3fs::serde {
class CallContext;
}

namespace hf3fs::storage {
using ChainId = ::hf3fs::flat::ChainId;
using ChainVer = ::hf3fs::flat::ChainVersion;
using TargetId = ::hf3fs::flat::TargetId;
using NodeId = ::hf3fs::flat::NodeId;

STRONG_TYPEDEF(uint32_t, ChunkVer);
STRONG_TYPEDEF(uint64_t, RequestId);
STRONG_TYPEDEF(uint16_t, ChannelId);
STRONG_TYPEDEF(uint64_t, ChannelSeqNum);

#define BITFLAGS_SET(x, bits) ((x) |= static_cast<uint32_t>(bits))
#define BITFLAGS_CLEAR(x, bits) ((x) &= (~static_cast<uint32_t>(bits)))
#define BITFLAGS_CONTAIN(x, bits) (((x) & static_cast<uint32_t>(bits)) == static_cast<uint32_t>(bits))

#define ALIGN_LOWER(mem, align) ((mem) / (align) * (align))
#define ALIGN_UPPER(mem, align) (((mem) + (align) - 1) / (align) * (align))

/* start of fault injection helpers */

#ifndef NDEBUG
#define FAULT_INJECTION_POINT(injectError, injectedRes, funcRes) \
  (UNLIKELY(injectError) ? (XLOGF(WARN, "Injected error: {}", (injectedRes)), (injectedRes)) : (funcRes))
#else
#define FAULT_INJECTION_POINT(injectError, injectedRes, funcRes) (boost::ignore_unused(injectError), (funcRes))
#endif

/* end of fault injection helpers */

enum class UpdateType : uint8_t {
  INVALID = 0,
  WRITE = 1,
  REMOVE = 2,
  TRUNCATE = 4,
  EXTEND = 8,
  COMMIT = 16,
  // Hold a shared chunk lock until the entire UpdateIO batch completes. No data is changed.
  READ_LOCK = 32,
};

enum class ChunkState : uint8_t {
  COMMIT = 0,
  DIRTY = 1,
  CLEAN = 2,
};

enum class ChecksumType : uint8_t {
  NONE = 0,
  CRC32C = 1,
  CRC32 = 2,
};

enum class FeatureFlags : uint32_t {
  DEFAULT = 0,
  BYPASS_DISKIO = 1,
  BYPASS_RDMAXMIT = 2,
  SEND_DATA_INLINE = 4,
  ALLOW_READ_UNCOMMITTED = 8,
  // for batch read in resync process.
  IGNORE_TARGET_STATE = 16,
  // for batch read in verify process.
  FORCE_VERIFY_CHECKSUM = 32,
  // rdma transmission for all IOs in the request
  RDMAXMIT_ONLY = 64,
  // inline transmission for all IOs in the request
  INLINEXMIT_ONLY = 128,
  // update chunk engine's primary access timestamp
  UPDATE_ACCESS_TS_PRIMARY = 256,
  // update chunk engine's secondary access timestamp
  UPDATE_ACCESS_TS_SECONDARY = 512,
  // Validate the sender's waiter under chunk locks before any update, including inline writes and removes.
  // Any RDMA Reads finish before validation so the check also protects the completed buffer copy.
  CHECK_RDMA_BUFFER = 1024,
  // Ask the chain head to bypass request deduplication for the entire update batch.
  SKIP_DEDUPLICATION = 2048,
  // for batch read in verify process: only return checksum mismatches, do not offline the disk.
  KEEP_ONLINE_ON_CHECKSUM_MISMATCH = 4096,
};

enum class ReadFlags : uint8_t {
  // update chunk engine's primary access timestamp
  UPDATE_ACCESS_TS_PRIMARY = 1,
  // update chunk engine's secondary access timestamp
  UPDATE_ACCESS_TS_SECONDARY = 2,
  // return this read through the batch-level RDMA pull ticket.
  RDMAPULL = 4,
};

BOOST_BITMASK(ReadFlags)

constexpr auto kAIOAlignSize = 4096ul;
constexpr auto kFragmentSize = 64_KB;

// Type name of a chunk id in the blob namespace, keyed by its first byte:
// "Data" (0x00), "Meta" (0x01), "GC" (0x02), "EC" (0x03); empty for any other prefix
// (e.g. the KvCache namespace 0x10~0x13). The returned view points at a static literal.
// All first-byte type tags are registered in fbs/storage/ChunkIdPrefix.h.
//
// Blob chunk ids share the layout of file chunk ids and only differ in that first byte
// (see storage::client::blob::ChunkType), so callers that want to unpack the inode of a
// blob chunk must normalize the byte to 0x00 first — this tells them whether they may.
//
// These are the same names ChunkId::describeVerbose() prints and fromVerboseString()
// accepts, so they can be pasted back into semantic chunk id arguments.
std::string_view blobChunkTypeName(uint8_t prefix);

class ChunkId {
 public:
  ChunkId() = default;
  explicit ChunkId(const std::string &data)
      : data_(data) {}
  explicit ChunkId(std::string_view data)
      : data_(data) {}
  explicit ChunkId(std::string &&data)
      : data_(std::move(data)) {}

  // special constructors to create 128-bit chunk id from 64-bit integers
  ChunkId(uint64_t high, uint64_t low);
  ChunkId(const ChunkId &baseChunkId, uint64_t chunkIndex);

  bool operator==(const ChunkId &other) const { return other.data_ == data_; }
  auto operator<=>(const ChunkId &other) const { return data_ <=> other.data_; }

  // Ordered IDs use ascending unsigned-byte order for range queries.
  bool isOrdered() const { return !data_.empty() && static_cast<uint8_t>(data_.front()) >= 0x80; }

  ChunkId incrementedAsBigEndian() const;

  ChunkId rangeEndForCurrentChunk() const;

  auto &data() const { return data_; }
  std::string describe() const;
  std::string describeVerbose() const;
  void describeTo(std::string &out) const;
  std::string toString() const { return describe(); }
  static Result<ChunkId> fromString(std::string_view str);
  static Result<ChunkId> fromVerboseString(std::string_view str);

 private:
  std::string data_;
};
static_assert(serde::Serializable<ChunkId>);

struct ChecksumInfo {
  SERDE_STRUCT_FIELD(type, ChecksumType::NONE);
  SERDE_STRUCT_FIELD(value, uint32_t{});

 public:
  static constexpr size_t kChunkSize = 1_MB;

  class DataIterator {
   public:
    virtual ~DataIterator() = default;
    virtual std::pair<const uint8_t *, size_t> next() = 0;
  };

  class MemoryDataIterator : public DataIterator {
   public:
    MemoryDataIterator(const uint8_t *buffer, size_t length)
        : buffer_(buffer),
          length_(length) {}

    std::pair<const uint8_t *, size_t> next() override {
      if (length_ == 0) return {nullptr, 0};
      const uint8_t *data = buffer_;
      size_t size = std::min(length_, ChecksumInfo::kChunkSize);
      buffer_ += size;
      length_ -= size;
      return {data, size};
    }

   private:
    const uint8_t *buffer_;
    size_t length_;
  };

  static ChecksumInfo create(ChecksumType type, DataIterator *iter, size_t length, uint32_t startingChecksum = ~0U) {
    ChecksumInfo checksum = {type, startingChecksum};
    size_t iterBytes = 0;

    if (type == ChecksumType::NONE) return ChecksumInfo{ChecksumType::NONE, 0U};

    for (auto data = iter->next(); data.first != nullptr && iterBytes < length; data = iter->next()) {
      iterBytes += data.second;
      switch (checksum.type) {
        case ChecksumType::NONE:
          break;
        case ChecksumType::CRC32C:
          checksum.value = ~crc32c::extend(~checksum.value, data.first, data.second);
          break;
        case ChecksumType::CRC32:
          checksum.value = folly::crc32(data.first, data.second, checksum.value);
          break;
      }
    }

    if (iterBytes != length) {
      XLOGF(DFATAL,
            "Iterated bytes {} not equal to length {}, checksum {}, stack trace: {}",
            iterBytes,
            length,
            checksum,
            folly::symbolizer::getStackTraceStr());
      return ChecksumInfo{ChecksumType::NONE, 0U};
    }

    return checksum;
  }

  static ChecksumInfo create(ChecksumType type, const uint8_t *buffer, size_t length) {
    MemoryDataIterator iter(buffer, length);
    return create(type, &iter, length);
  }

  static ChecksumInfo create(ChecksumType type, std::string_view view) {
    MemoryDataIterator iter(reinterpret_cast<const uint8_t *>(view.data()), view.size());
    return create(type, &iter, view.size());
  }

  Result<Void> combine(const ChecksumInfo &o, size_t length) {
    if (type != ChecksumType::NONE && type != o.type) {
      return makeError(StorageCode::kChecksumMismatch,
                       fmt::format("diffrent type {} != {}", serde::toJsonString(*this), serde::toJsonString(o)));
    }
    if (length == 0) return Void{};
    switch (type) {
      case ChecksumType::NONE:
        *this = o;
        return Void{};

      case ChecksumType::CRC32C:
        value = ~crc32c::combine(~value, ~o.value, length);
        return Void{};

      case ChecksumType::CRC32:
        value = folly::crc32_combine(~value, o.value, length);
        return Void{};
    }
  }

  bool operator==(const ChecksumInfo &) const = default;
};
static_assert(serde::Serializable<ChecksumInfo>);

}  // namespace hf3fs::storage

template <>
struct ::hf3fs::serde::SerdeMethod<::hf3fs::storage::ChunkId> {
  static constexpr std::string_view serdeTo(const storage::ChunkId &chunkId) { return chunkId.data(); }
  static Result<storage::ChunkId> serdeFrom(std::string_view str) { return storage::ChunkId(str); }
  static std::string serdeToReadable(const storage::ChunkId &chunkId) { return chunkId.describe(); };
  static Result<storage::ChunkId> serdeFromReadable(std::string_view s) { return storage::ChunkId::fromString(s); }
};

template <>
struct std::hash<hf3fs::storage::ChunkId> {
  size_t operator()(const hf3fs::storage::ChunkId &chunkId) const { return std::hash<std::string>{}(chunkId.data()); }
};

namespace hf3fs::storage {

struct UInt8Vector {
  SERDE_STRUCT_FIELD(data, std::vector<uint8_t>{});

 public:
  UInt8Vector() = default;
  UInt8Vector(uint8_t *buf, size_t len)
      : data(buf, buf + len) {}
  bool operator==(const UInt8Vector &other) const = default;

  operator std::string_view() const { return std::string_view((char *)data.data(), data.size()); }

  std::string serdeToReadable() const { return fmt::format("std::vector<uint8_t>({})", data.size()); }
  static Result<UInt8Vector> serdeFromReadable(const std::string &) { return UInt8Vector{}; }
};
static_assert(serde::Serializable<UInt8Vector>);

struct InlineData : public std::string {
  using std::string::basic_string;
};
static_assert(serde::Serializable<InlineData>);

struct ETag {
  std::string inner;

  ETag() = default;
  ETag(const std::string &other)
      : inner(other) {}
  ETag(std::string &&other)
      : inner(std::move(other)) {}
  ETag(std::initializer_list<char> other)
      : inner(other) {}
  ETag(const char *other)
      : inner(other) {}
  template <size_t N>
  ETag(const char other[N])
      : inner(other) {}

  bool operator==(const ETag &other) const = default;
  auto operator<=>(const ETag &other) const { return inner <=> other.inner; };

  bool empty() const { return inner.empty(); }
  size_t length() const { return inner.length(); }
  size_t size() const { return inner.size(); }

  void push_back(auto value) { inner.push_back(value); }
  ETag &assign(auto begin, auto end) {
    inner.assign(begin, end);
    return *this;
  }

  auto begin() { return inner.begin(); }
  auto begin() const { return inner.begin(); }
  auto end() { return inner.end(); }
  auto end() const { return inner.end(); }
  auto data() { return inner.data(); }
  auto data() const { return inner.data(); }

  operator std::string &() { return inner; }
  operator const std::string &() const { return inner; }
};
static_assert(serde::Serializable<ETag>);

/// Compact access-timestamp encoding two second-level UTC timestamps in a single uint64_t.
///
/// Layout:
///   - High 32 bits: `primaryTs`   — seconds since epoch of the last read operation.
///   - Low  32 bits: `secondaryTs` — seconds since epoch of the last check operation.
class AccessTimestamp {
 public:
  using is_serde_copyable = void;

  constexpr AccessTimestamp() = default;
  constexpr AccessTimestamp(uint64_t raw)
      : raw_(raw) {}  // NOLINT(google-explicit-constructor)

  constexpr uint64_t raw() const { return raw_; }
  constexpr uint32_t primaryTs() const { return static_cast<uint32_t>(raw_ >> 32); }
  constexpr uint32_t secondaryTs() const { return static_cast<uint32_t>(raw_); }

  constexpr bool operator==(const AccessTimestamp &o) const = default;
  constexpr auto operator<=>(const AccessTimestamp &o) const = default;

  /// Readable representation used for JSON / TOML / parquet serialization.
  ///
  /// The two timestamps are exposed as UtcTime rather than preformatted strings so that
  /// serialization stays allocation- and lock-free: formatting them via localtime would
  /// take glibc's global timezone lock twice per chunk, serializing multi-threaded dumps.
  /// A zero timestamp ("never accessed") maps to the epoch, not to a sentinel string.
  struct Readable {
    SERDE_STRUCT_FIELD(primaryTs, UtcTime{});
    SERDE_STRUCT_FIELD(secondaryTs, UtcTime{});
  };

  Readable serdeToReadable() const {
    return Readable{.primaryTs = UtcTime::fromSeconds(primaryTs()), .secondaryTs = UtcTime::fromSeconds(secondaryTs())};
  }

  static Result<AccessTimestamp> serdeFromReadable(const Readable &r) {
    auto pResult = toSeconds(r.primaryTs);
    RETURN_AND_LOG_ON_ERROR(pResult);
    auto sResult = toSeconds(r.secondaryTs);
    RETURN_AND_LOG_ON_ERROR(sResult);
    return AccessTimestamp{(static_cast<uint64_t>(*pResult) << 32) | *sResult};
  }

 private:
  static Result<uint32_t> toSeconds(UtcTime time) {
    auto secs = time.toSeconds();
    if (secs < 0 || secs > std::numeric_limits<uint32_t>::max()) {
      return makeError(StatusCode::kInvalidArg, fmt::format("AccessTimestamp out of range: {} seconds", secs));
    }
    return static_cast<uint32_t>(secs);
  }

  uint64_t raw_ = 0;
};
static_assert(sizeof(AccessTimestamp) == sizeof(uint64_t));

struct IOResult {
  SERDE_STRUCT_FIELD(lengthInfo, Result<uint32_t>{makeError(StorageClientCode::kNotInitialized)});
  SERDE_STRUCT_FIELD(commitVer, ChunkVer{});
  SERDE_STRUCT_FIELD(updateVer, ChunkVer{});
  // For writes/updates: checksum of the entire chunk content after the update.
  // For reads: checksum of the returned data range only.
  SERDE_STRUCT_FIELD(checksum, ChecksumInfo{});
  SERDE_STRUCT_FIELD(commitChainVer, ChainVer{});
  // for batch read, if the user does not provide rdmabuf, the data is read into this buffer.
  SERDE_STRUCT_FIELD(allocatedBuf, UInt8Vector{});
  // for batch update.
  SERDE_STRUCT_FIELD(next, CopyablePtr<IOResult>{});
  // for CAS update. This field is also returned by batch read or query operations.
  SERDE_STRUCT_FIELD(etag, ETag{});
  // for batch read.
  SERDE_STRUCT_FIELD(chunkTotalLen, uint32_t{});
  // for batch read.
  SERDE_STRUCT_FIELD(timestamp, UtcTime{});
  // for batch read.
  SERDE_STRUCT_FIELD(accessCount, uint32_t{});
  // for batch read.
  SERDE_STRUCT_FIELD(accessTimestamp, AccessTimestamp{});

 public:
  IOResult() = default;
  // for IOResult(makeError())
  IOResult(folly::Unexpected<Status> &&status)
      : lengthInfo(std::move(status)) {}
  IOResult(uint32_t statusCode)
      : IOResult(makeError(statusCode)) {}
  IOResult(Result<uint32_t> lengthInfo,
           ChunkVer commitVer,
           ChunkVer updateVer,
           ChecksumInfo checksum = {},
           ChainVer commitChainVer = {},
           ETag etag = {},
           uint32_t chunkTotalLen = 0)
      : lengthInfo(lengthInfo),
        commitVer(commitVer),
        updateVer(updateVer),
        checksum(checksum),
        commitChainVer(commitChainVer),
        etag(etag),
        chunkTotalLen(chunkTotalLen) {}

  bool operator==(const IOResult &other) const = default;

  friend void PrintTo(const IOResult &res, std::ostream *os) { *os << fmt::to_string(res); }
};
static_assert(serde::Serializable<IOResult>);

struct VersionedChainId {
  bool operator==(const VersionedChainId &) const = default;
  SERDE_STRUCT_FIELD(chainId, ChainId{});
  SERDE_STRUCT_FIELD(chainVer, ChainVer{});
};
static_assert(serde::Serializable<VersionedChainId>);

// The membership of one chain at one chain version. Storage peers exchange it on forwarded
// updates so a node can follow a chain version change ahead of its next routing snapshot.
// Target placement and node addresses are immutable and resolved from what the node knows.
struct ChainRouting {
  bool operator==(const ChainRouting &) const = default;
  SERDE_STRUCT_FIELD(vChainId, VersionedChainId{});
  SERDE_STRUCT_FIELD(targets, std::vector<flat::ChainTargetInfo>{});
};
static_assert(serde::Serializable<ChainRouting>);

struct GlobalKey {
  SERDE_STRUCT_FIELD(vChainId, VersionedChainId{});
  SERDE_STRUCT_FIELD(chunkId, ChunkId{});

  static GlobalKey fromFileOffset(const std::vector<VersionedChainId> &chainIds,
                                  const ChunkId &baseChunkId,
                                  const size_t chunkSize,
                                  const size_t fileOffset);
};
static_assert(serde::Serializable<GlobalKey>);

struct UpdateChannel {
  SERDE_STRUCT_FIELD(id, ChannelId{});
  SERDE_STRUCT_FIELD(seqnum, ChannelSeqNum{});
};
static_assert(serde::Serializable<UpdateChannel>);

struct MessageTag {
  SERDE_STRUCT_FIELD(clientId, ClientId{});
  SERDE_STRUCT_FIELD(requestId, RequestId{});
  SERDE_STRUCT_FIELD(channel, UpdateChannel{});

 public:
  MessageTag() = default;
  MessageTag(ClientId clientId, RequestId requestId, UpdateChannel channel = UpdateChannel{})
      : clientId(clientId),
        requestId(requestId),
        channel(channel) {}
};
static_assert(serde::Serializable<MessageTag>);

struct UpdateIOTag {
  SERDE_STRUCT_FIELD(requestId, RequestId{});
  SERDE_STRUCT_FIELD(channel, UpdateChannel{});

 public:
  bool operator==(const UpdateIOTag &other) const { return serde::equals(*this, other); };
};
static_assert(serde::Serializable<UpdateIOTag>);

struct DebugFlags {
  SERDE_STRUCT_FIELD(injectRandomServerError, false);
  SERDE_STRUCT_FIELD(injectRandomClientError, false);
  SERDE_STRUCT_FIELD(numOfInjectPtsBeforeFail, uint16_t{});

 private:
  bool isFailPoint() {
    bool fail = numOfInjectPtsBeforeFail == 1;
    if (numOfInjectPtsBeforeFail > 0) numOfInjectPtsBeforeFail--;
    return fail;
  }

 public:
  bool faultInjectionEnabled() const { return injectRandomServerError || injectRandomClientError; }
  bool injectServerError() { return injectRandomServerError && isFailPoint(); }
  bool injectClientError() { return injectRandomClientError && isFailPoint(); }
};
static_assert(serde::Serializable<DebugFlags>);

struct ReadIO {
  SERDE_STRUCT_FIELD(offset, uint32_t{});
  SERDE_STRUCT_FIELD(length, uint32_t{});
  SERDE_STRUCT_FIELD(key, GlobalKey{});
  SERDE_STRUCT_FIELD(rdmabuf, net::RDMARemoteBuf{});
  SERDE_STRUCT_FIELD(flags, ReadFlags{});

 public:
  bool useRDMAPull() const { return !!(flags & ReadFlags::RDMAPULL); }
};
static_assert(serde::Serializable<ReadIO>);

enum class UpdateFlags : uint8_t {
  // failing if the chunk already exists.
  FailIfExists = 1,
  // inline chunk data into chunk meta.
  // limits:
  // 1. only supports writing 1..4096 bytes with offset = 0.
  // 2. new write completely replaces old data, including converting a non-inline chunk.
  // 3. truncate and extend are not supported.
  InlineChunk = 2,
  // indicates that the request was sent from a blob client. The server may reject requests that do not have this flag.
  FromBlobClient = 4,
  // PUT semantics: the write fully replaces the chunk content.
  // The old chunk data is NOT read or merged — new data entirely determines the chunk.
  // Required when converting an inline chunk to non-inline storage.
  PutChunk = 8,
  // When expected_tag is non-empty and the chunk does not exist, bypass the ETag check
  // and proceed as a creation instead of returning ChunkETagMismatch.
  // If the chunk exists, the normal expected_tag comparison is still enforced.
  TagMatchOrCreate = 16,
  // Use exact 4KiB-aligned size-class allocation instead of power-of-two rounding.
  // Minimizes wasted disk space when chunk sizes are fixed and known.
  // Equivalent to enabling the server-side config `exact_chunk_size`; either the flag
  // or the config being set will activate exact allocation for this request.
  ExactChunkSize = 32,
};

BOOST_BITMASK(UpdateFlags)

struct UpdateIO {
  SERDE_STRUCT_FIELD(offset, uint32_t{});
  SERDE_STRUCT_FIELD(length, uint32_t{});
  SERDE_STRUCT_FIELD(chunkSize, uint32_t{});
  SERDE_STRUCT_FIELD(key, GlobalKey{});
  SERDE_STRUCT_FIELD(rdmabuf, net::RDMARemoteBuf{});
  SERDE_STRUCT_FIELD(updateVer, ChunkVer{});
  SERDE_STRUCT_FIELD(updateType, UpdateType{});
  SERDE_STRUCT_FIELD(checksum, ChecksumInfo{});
  // Whether to use the inlinebuf method for transmission is no longer determined based on the feature flag.
  // If the inlinebuf is not empty, the data within it will be used directly.
  // For READ_LOCK, non-empty inlinebuf requires an inline chunk with exactly these bytes
  // as its entire contents. This is a condition only; offset and length remain zero.
  SERDE_STRUCT_FIELD(inlinebuf, UInt8Vector{});
  // For READ_LOCK, a non-empty tag must match before any member of the batch is updated.
  // If both expectedTag and inlinebuf are empty, only acquire the lock, even for absent chunks.
  SERDE_STRUCT_FIELD(expectedTag, ETag{});
  SERDE_STRUCT_FIELD(desiredTag, ETag{});
  SERDE_STRUCT_FIELD(flags, UpdateFlags{});
  // for batch update. support chained batch requests.
  SERDE_STRUCT_FIELD(next, CopyablePtr<UpdateIO>{});
  SERDE_STRUCT_FIELD(tag, std::optional<UpdateIOTag>{});
  // When non-zero, requires that both components of the chunk's access_timestamp are no greater
  // than the corresponding components of this value:
  //   meta.primary_ts <= maxAccessTimestamp.primary_ts AND
  //   meta.secondary_ts <= maxAccessTimestamp.secondary_ts
  // This allows updates to proceed even when replicas have slightly different access_timestamps,
  // as long as they all fall within the given bound. Returns ChunkETagMismatch if violated.
  SERDE_STRUCT_FIELD(maxAccessTimestamp, uint64_t{});
  // When non-zero, override the chunk's access_timestamp with this value instead
  // of using the current wall-clock time. Used during sync or migration to preserve the original access time.
  SERDE_STRUCT_FIELD(accessTimestamp, AccessTimestamp{});

 public:
  bool isWrite() const { return updateType == UpdateType::WRITE; }
  bool isTruncate() const { return updateType == UpdateType::TRUNCATE; }
  bool isRemove() const { return updateType == UpdateType::REMOVE; }
  bool isExtend() const { return updateType == UpdateType::EXTEND; }
  bool isCommit() const { return updateType == UpdateType::COMMIT; }
  bool isReadLock() const { return updateType == UpdateType::READ_LOCK; }
  bool isWriteTruncateExtend() const { return isWrite() || isTruncate() || isExtend(); }
  bool operator==(const UpdateIO &other) const { return serde::equals(*this, other); };
};
static_assert(serde::Serializable<UpdateIO>);

struct CommitIO {
  SERDE_STRUCT_FIELD(key, GlobalKey{});
  SERDE_STRUCT_FIELD(commitVer, ChunkVer{});
  SERDE_STRUCT_FIELD(isSyncing, false);
  SERDE_STRUCT_FIELD(commitChainVer, ChainVer{});
  SERDE_STRUCT_FIELD(isRemove, false);
  SERDE_STRUCT_FIELD(isForce, false);
};

struct BatchReadReq {
  SERDE_STRUCT_FIELD(payloads, std::vector<ReadIO>{});
  SERDE_STRUCT_FIELD(tag, MessageTag{});
  SERDE_STRUCT_FIELD(retryCount, uint32_t{});
  SERDE_STRUCT_FIELD(userInfo, flat::UserInfo{});
  SERDE_STRUCT_FIELD(featureFlags, uint32_t{});
  SERDE_STRUCT_FIELD(checksumType, ChecksumType{});
  SERDE_STRUCT_FIELD(debugFlags, DebugFlags{});
  SERDE_STRUCT_FIELD(rdmaPull, net::RDMAPullRequest{});
};
static_assert(serde::Serializable<BatchReadReq>);

struct BatchReadRsp {
  SERDE_STRUCT_FIELD(tag, MessageTag{});
  SERDE_STRUCT_FIELD(results, std::vector<IOResult>{});
  SERDE_STRUCT_FIELD(inlinebuf, UInt8Vector{});
  SERDE_STRUCT_FIELD(rdmaPull, net::RDMAPullResult{});
};
static_assert(serde::Serializable<BatchReadRsp>);

struct WriteReq {
  SERDE_STRUCT_FIELD(payload, UpdateIO{});
  SERDE_STRUCT_FIELD(tag, MessageTag{});
  SERDE_STRUCT_FIELD(retryCount, uint32_t{});
  SERDE_STRUCT_FIELD(userInfo, flat::UserInfo{});
  SERDE_STRUCT_FIELD(featureFlags, uint32_t{});
  SERDE_STRUCT_FIELD(debugFlags, DebugFlags{});
};
static_assert(serde::Serializable<WriteReq>);

struct WriteRsp {
  SERDE_STRUCT_FIELD(tag, MessageTag{});
  // If a chained batch requests are successful, a chained batch results with the same length are returned.
  // Otherwise, only a single failed result is returned.
  SERDE_STRUCT_FIELD(result, IOResult{});
};
static_assert(serde::Serializable<WriteRsp>);

// Reserved UIDs used by internal components for their storage requests. UIDs below 10 are
// reserved for internal traffic (for example, reads from them do not populate the hot chunk cache).
//   1: meta
//   2: storage verify worker
//   3: storage resync worker
//   4: ec worker
//   5: gc worker
inline constexpr flat::Uid kMetaUid{1};
inline constexpr flat::Uid kVerifyWorkerUid{2};
inline constexpr flat::Uid kResyncWorkerUid{3};
inline constexpr flat::Uid kEcWorkerUid{4};
inline constexpr flat::Uid kGcWorkerUid{5};

struct UpdateOptions {
  SERDE_STRUCT_FIELD(isSyncing, bool{});
  SERDE_STRUCT_FIELD(fromClient, bool{});
  SERDE_STRUCT_FIELD(commitChainVer, ChainVer{});
  SERDE_STRUCT_FIELD(fromResyncWorker, bool{});
  SERDE_STRUCT_FIELD(skipDeduplication, bool{});
};

struct UpdateReq {
  SERDE_STRUCT_FIELD(payload, UpdateIO{});
  SERDE_STRUCT_FIELD(options, UpdateOptions{});
  SERDE_STRUCT_FIELD(tag, MessageTag{});
  SERDE_STRUCT_FIELD(retryCount, uint32_t{});
  SERDE_STRUCT_FIELD(userInfo, flat::UserInfo{});
  SERDE_STRUCT_FIELD(featureFlags, uint32_t{});
  SERDE_STRUCT_FIELD(debugFlags, DebugFlags{});
  // The predecessor's routing of the chain at the version this update runs on, sent with every
  // forwarded update. A successor that is behind installs it and serves the update. A pointer
  // keeps it out of the event trace schema.
  SERDE_STRUCT_FIELD(chainRouting, std::shared_ptr<const ChainRouting>{});
};
static_assert(serde::Serializable<UpdateReq>);

struct UpdateRsp {
  SERDE_STRUCT_FIELD(tag, MessageTag{});
  // One result per request payload, including when the successor reports a newer chain version.
  SERDE_STRUCT_FIELD(result, IOResult{});
  // The successor's routing of the chain when it rejects this update against a newer version.
  SERDE_STRUCT_FIELD(chainRouting, std::shared_ptr<const ChainRouting>{});
};
static_assert(serde::Serializable<UpdateRsp>);

/* queryLastChunk */

struct ChunkIdRange {
  SERDE_STRUCT_FIELD(begin, ChunkId{});
  SERDE_STRUCT_FIELD(end, ChunkId{});
  SERDE_STRUCT_FIELD(maxNumChunkIdsToProcess, uint32_t{});

 public:
  // Resume after the last result in this range's native scan order.
  void advancePast(const ChunkId &last) {
    if (last.isOrdered()) {
      begin = last.rangeEndForCurrentChunk();
    } else {
      end = last;
    }
  }
};
static_assert(serde::Serializable<ChunkIdRange>);

// Ordinary ranges must stay within one encoding region. The exclusive 0x80
// boundary is valid for a legacy range; sync scans use separate boundaries.
inline Result<Void> validateChunkIdRangeEncoding(const ChunkIdRange &range) {
  if (range.begin < range.end && !range.begin.isOrdered() && range.end.isOrdered() &&
      !(range.end.data().size() == 1 && static_cast<uint8_t>(range.end.data().front()) == 0x80)) {
    return makeError(StatusCode::kInvalidArg, "chunk ID range crosses encoding regions");
  }
  return Void{};
}

// Merged queries use namespace-relative bounds in the ascending region only.
// Validate even when the range is empty or the requested count is zero.
inline Result<Void> validateMergeQueryChunkRange(const ChunkIdRange &range) {
  if (!range.begin.isOrdered() || !range.end.isOrdered()) {
    return makeError(StatusCode::kInvalidArg, "mergeQueryChunks requires nonempty bounds whose first byte is >= 0x80");
  }
  return Void{};
}

struct TimestampRange {
  SERDE_STRUCT_FIELD(begin, UtcTime{});
  SERDE_STRUCT_FIELD(end, UtcTime{});
  // If lastChunkId is not empty, list chunks will start from results > (timestampRange.begin, lastChunkId).
  // Otherwise, it will start from results >= (timestampRange.begin, None).
  SERDE_STRUCT_FIELD(lastChunkId, ChunkId{});
};

struct QueryLastChunkOp {
  SERDE_STRUCT_FIELD(vChainId, VersionedChainId{});
  SERDE_STRUCT_FIELD(chunkIdRange, ChunkIdRange{});
};
static_assert(serde::Serializable<QueryLastChunkOp>);

struct QueryLastChunkReq {
  SERDE_STRUCT_FIELD(payloads, std::vector<QueryLastChunkOp>{});
  SERDE_STRUCT_FIELD(tag, MessageTag{});
  SERDE_STRUCT_FIELD(retryCount, uint32_t{});
  SERDE_STRUCT_FIELD(userInfo, flat::UserInfo{});
  SERDE_STRUCT_FIELD(featureFlags, uint32_t{});
  SERDE_STRUCT_FIELD(debugFlags, DebugFlags{});
};
static_assert(serde::Serializable<QueryLastChunkReq>);

struct QueryLastChunkResult {
  SERDE_STRUCT_FIELD(statusCode, Result<Void>{makeError(StorageClientCode::kNotInitialized)});
  SERDE_STRUCT_FIELD(lastChunkId, ChunkId{});
  SERDE_STRUCT_FIELD(lastChunkLen, uint32_t{});
  SERDE_STRUCT_FIELD(totalChunkLen, uint64_t{});
  SERDE_STRUCT_FIELD(totalNumChunks, uint64_t{});
  SERDE_STRUCT_FIELD(moreChunksInRange, bool{});

 public:
  QueryLastChunkResult() = default;
  QueryLastChunkResult(uint32_t statusCode)
      : QueryLastChunkResult(makeError(statusCode), ChunkId{}, 0, 0, 0, false) {}
  QueryLastChunkResult(Status status)
      : QueryLastChunkResult(makeError(std::move(status)), ChunkId{}, 0, 0, 0, false) {}
  QueryLastChunkResult(const Result<Void> &statusCode,
                       const ChunkId &lastChunkId,
                       uint32_t lastChunkLen,
                       uint64_t totalChunkLen,
                       uint64_t totalNumChunks,
                       bool moreChunksInRange)
      : statusCode(statusCode),
        lastChunkId(lastChunkId),
        lastChunkLen(lastChunkLen),
        totalChunkLen(totalChunkLen),
        totalNumChunks(totalNumChunks),
        moreChunksInRange(moreChunksInRange) {}
};
static_assert(serde::Serializable<QueryLastChunkResult>);

struct QueryLastChunkRsp {
  SERDE_STRUCT_FIELD(results, std::vector<QueryLastChunkResult>{});
};
static_assert(serde::Serializable<QueryLastChunkRsp>);

/* removeChunks */

struct RemoveChunksOp {
  SERDE_STRUCT_FIELD(vChainId, VersionedChainId{});
  SERDE_STRUCT_FIELD(chunkIdRange, ChunkIdRange{});
  SERDE_STRUCT_FIELD(tag, MessageTag{});
  SERDE_STRUCT_FIELD(retryCount, uint32_t{});
  // Applied independently to each chunk. Range removal is not atomic: processing stops on the
  // first guard failure and previously removed chunks are not restored.
  SERDE_STRUCT_FIELD(flags, UpdateFlags{});
  SERDE_STRUCT_FIELD(expectedTag, ETag{});
  SERDE_STRUCT_FIELD(maxAccessTimestamp, uint64_t{});
};
static_assert(serde::Serializable<RemoveChunksOp>);

struct RemoveChunksReq {
  SERDE_STRUCT_FIELD(payloads, std::vector<RemoveChunksOp>{});
  SERDE_STRUCT_FIELD(userInfo, flat::UserInfo{});
  SERDE_STRUCT_FIELD(featureFlags, uint32_t{});
  SERDE_STRUCT_FIELD(debugFlags, DebugFlags{});
};
static_assert(serde::Serializable<RemoveChunksReq>);

struct RemoveChunksResult {
  SERDE_STRUCT_FIELD(statusCode, Result<Void>{makeError(StorageClientCode::kNotInitialized)});
  // Includes chunks removed before a later chunk in the same range failed.
  SERDE_STRUCT_FIELD(numChunksRemoved, uint32_t{});
  SERDE_STRUCT_FIELD(moreChunksInRange, bool{});

 public:
  RemoveChunksResult() = default;
  RemoveChunksResult(uint32_t statusCode)
      : RemoveChunksResult(makeError(statusCode), 0, false) {}
  RemoveChunksResult(Status status)
      : RemoveChunksResult(makeError(std::move(status)), 0, false) {}
  RemoveChunksResult(folly::Unexpected<Status> &&status)
      : RemoveChunksResult(status, 0, false) {}
  RemoveChunksResult(const Result<Void> &statusCode, uint32_t numChunksRemoved, bool moreChunksInRange)
      : statusCode(statusCode),
        numChunksRemoved(numChunksRemoved),
        moreChunksInRange(moreChunksInRange) {}
};
static_assert(serde::Serializable<RemoveChunksResult>);

struct RemoveChunksRsp {
  SERDE_STRUCT_FIELD(results, std::vector<RemoveChunksResult>{});
};
static_assert(serde::Serializable<RemoveChunksRsp>);

/* truncateChunks */

struct TruncateChunkOp {
  SERDE_STRUCT_FIELD(vChainId, VersionedChainId{});
  SERDE_STRUCT_FIELD(chunkId, ChunkId{});
  SERDE_STRUCT_FIELD(chunkLen, uint32_t{});
  SERDE_STRUCT_FIELD(chunkSize, uint32_t{});
  SERDE_STRUCT_FIELD(onlyExtendChunk, bool{});
  SERDE_STRUCT_FIELD(tag, MessageTag{});
  SERDE_STRUCT_FIELD(retryCount, uint32_t{});
};
static_assert(serde::Serializable<TruncateChunkOp>);

struct TruncateChunksReq {
  SERDE_STRUCT_FIELD(payloads, std::vector<TruncateChunkOp>{});
  SERDE_STRUCT_FIELD(userInfo, flat::UserInfo{});
  SERDE_STRUCT_FIELD(featureFlags, uint32_t{});
  SERDE_STRUCT_FIELD(debugFlags, DebugFlags{});
};
static_assert(serde::Serializable<TruncateChunksReq>);

struct TruncateChunksRsp {
  SERDE_STRUCT_FIELD(results, std::vector<IOResult>{});
};
static_assert(serde::Serializable<TruncateChunksRsp>);

struct ChunkFileId {
  bool operator==(const ChunkFileId &o) const = default;
  SERDE_STRUCT_FIELD(chunkSize, uint32_t{}, nullptr);
  SERDE_STRUCT_FIELD(chunkIdx, uint32_t{}, nullptr);
};

enum class RecycleState : uint8_t {
  NORMAL,
  REMOVAL_IN_PROGRESS,
};

// Metadata of chunk. The order of members has been adjusted for smaller size.
struct ChunkMetadata {
  bool operator==(const ChunkMetadata &o) const = default;

  SERDE_STRUCT_FIELD(commitVer, ChunkVer{}, nullptr);
  SERDE_STRUCT_FIELD(updateVer, ChunkVer{}, nullptr);
  SERDE_STRUCT_FIELD(chainVer, ChainVer{}, nullptr);

  SERDE_STRUCT_FIELD(size, uint32_t{}, nullptr);
  SERDE_STRUCT_FIELD(chunkState, ChunkState{}, nullptr);
  SERDE_STRUCT_FIELD(recycleState, RecycleState::NORMAL, nullptr);
  SERDE_STRUCT_FIELD(checksumType, ChecksumType::NONE, nullptr);
  SERDE_STRUCT_FIELD(checksumValue, uint32_t{}, 0);

  SERDE_STRUCT_FIELD(lastNodeId, uint16_t{}, nullptr);
  SERDE_STRUCT_FIELD(lastRequestId, RequestId{}, nullptr);

  SERDE_STRUCT_FIELD(innerOffset, 0_B, nullptr);
  SERDE_STRUCT_FIELD(innerFileId, ChunkFileId{}, nullptr);

  SERDE_STRUCT_FIELD(lastClientUuid, Uuid{});
  SERDE_STRUCT_FIELD(timestamp, UtcTime{});

  SERDE_STRUCT_FIELD(etag, ETag{});
  SERDE_STRUCT_FIELD(inlineData, InlineData{});

  // To optimize performance, this field is only actually populated within the `queryChunk` method.
  SERDE_STRUCT_FIELD(fragmentChecksums, std::vector<uint32_t>{});

  SERDE_STRUCT_FIELD(accessTimestamp, AccessTimestamp{});
  SERDE_STRUCT_FIELD(accessCount, uint32_t{});

 public:
  ChecksumInfo checksum() const { return ChecksumInfo{checksumType, checksumValue}; }
};

struct ChunkMeta {
  SERDE_STRUCT_FIELD(chunkId, ChunkId{});
  SERDE_STRUCT_FIELD(updateVer, ChunkVer{});
  SERDE_STRUCT_FIELD(commitVer, ChunkVer{});
  SERDE_STRUCT_FIELD(chainVer, ChainVer{});
  SERDE_STRUCT_FIELD(chunkState, ChunkState{});
  SERDE_STRUCT_FIELD(checksum, ChecksumInfo{});
  SERDE_STRUCT_FIELD(length, uint32_t{});
  SERDE_STRUCT_FIELD(etag, ETag{});
  SERDE_STRUCT_FIELD(timestamp, UtcTime{});
  SERDE_STRUCT_FIELD(inlineData, InlineData{});

  SERDE_STRUCT_FIELD(accessTimestamp, AccessTimestamp{});
  SERDE_STRUCT_FIELD(accessCount, uint32_t{});

 public:
  static ChunkMeta from(const ChunkId &chunkId, const ChunkMetadata &metadata) {
    ChunkMeta out;
    out.chunkId = chunkId;
    out.updateVer = metadata.updateVer;
    out.commitVer = metadata.commitVer;
    out.chainVer = metadata.chainVer;
    out.chunkState = metadata.chunkState;
    out.checksum = metadata.checksum();
    out.length = metadata.size;
    out.etag = metadata.etag;
    out.timestamp = metadata.timestamp;
    out.inlineData = metadata.inlineData;
    out.accessTimestamp = metadata.accessTimestamp;
    out.accessCount = metadata.accessCount;
    return out;
  }
};
static_assert(serde::Serializable<ChunkMeta>);

using ChunkMetaVector = std::vector<ChunkMeta>;

// V6 committed-key scan order: empty IDs, ordered IDs in ascending byte order,
// then legacy IDs in complemented-byte order. A prefix precedes its extensions.
inline std::strong_ordering compareSyncChunkIds(std::string_view left, std::string_view right) {
  const bool leftOrdered = !left.empty() && static_cast<uint8_t>(left.front()) >= 0x80;
  const bool rightOrdered = !right.empty() && static_cast<uint8_t>(right.front()) >= 0x80;
  for (size_t i = 0; i < std::min(left.size(), right.size()); ++i) {
    const auto encode = [i](uint8_t byte, bool ordered) -> uint8_t {
      return ordered ? (i == 0 ? byte - 0x80 : byte) : ~byte;
    };
    const auto l = encode(static_cast<uint8_t>(left[i]), leftOrdered);
    const auto r = encode(static_cast<uint8_t>(right[i]), rightOrdered);
    if (l != r) return l <=> r;
  }
  return left.size() <=> right.size();
}

enum class SyncChunkBoundaryKind : uint8_t {
  Start,
  ChunkId,
  End,
};

// A logical position shared by replicas; chunkId excludes the engine prefix.
// The empty chunk ID is a valid position distinct from either sentinel.
struct SyncChunkBoundary {
  SERDE_STRUCT_FIELD(kind, SyncChunkBoundaryKind::Start);
  SERDE_STRUCT_FIELD(chunkId, std::string{});

 public:
  static SyncChunkBoundary start() { return {}; }
  static SyncChunkBoundary end() { return {SyncChunkBoundaryKind::End, {}}; }
  static SyncChunkBoundary fromChunkId(std::string_view id) {
    return {SyncChunkBoundaryKind::ChunkId, std::string(id)};
  }

  bool valid() const {
    switch (kind) {
      case SyncChunkBoundaryKind::Start:
      case SyncChunkBoundaryKind::End:
        return chunkId.empty();
      case SyncChunkBoundaryKind::ChunkId:
        return true;
    }
    return false;
  }

  bool operator==(const SyncChunkBoundary &) const = default;
  std::strong_ordering operator<=>(const SyncChunkBoundary &other) const {
    if (kind != other.kind) return kind <=> other.kind;
    return compareSyncChunkIds(chunkId, other.chunkId);
  }

  std::strong_ordering compareChunkId(std::string_view id) const {
    if (kind == SyncChunkBoundaryKind::Start) return std::strong_ordering::less;
    if (kind == SyncChunkBoundaryKind::End) return std::strong_ordering::greater;
    return compareSyncChunkIds(chunkId, id);
  }
};
static_assert(serde::Serializable<SyncChunkBoundary>);

struct SyncChunkMeta {
  SERDE_STRUCT_FIELD(chunkId, ChunkId{});
  SERDE_STRUCT_FIELD(updateVer, ChunkVer{});
  SERDE_STRUCT_FIELD(commitVer, ChunkVer{});
  SERDE_STRUCT_FIELD(chainVer, ChainVer{});
  SERDE_STRUCT_FIELD(chunkState, ChunkState{});
  SERDE_STRUCT_FIELD(checksum, ChecksumInfo{});
};
static_assert(serde::Serializable<SyncChunkMeta>);

// Each call reads a fresh view of [begin, coveredEnd). Writing entries override
// committed entries and can make entries.size() exceed maxCommitted.
struct SyncChunkPage {
  SERDE_STRUCT_FIELD(entries, std::vector<SyncChunkMeta>{});
  SERDE_STRUCT_FIELD(coveredEnd, SyncChunkBoundary{});
  SERDE_STRUCT_FIELD(reachedUpperBound, false);
};
static_assert(serde::Serializable<SyncChunkPage>);

inline Result<Void> validateSyncChunkPage(const SyncChunkPage &page,
                                          const SyncChunkBoundary &begin,
                                          const SyncChunkBoundary &upperBound) {
  if (!begin.valid() || !upperBound.valid() || begin > upperBound) {
    return makeError(StatusCode::kInvalidArg, "invalid sync scan range");
  }
  if (!page.coveredEnd.valid() || page.coveredEnd < begin || page.coveredEnd > upperBound ||
      (begin < upperBound && page.coveredEnd == begin) || page.reachedUpperBound != (page.coveredEnd == upperBound)) {
    return makeError(StatusCode::kDataCorruption, "invalid sync page coverage boundary");
  }
  const ChunkId *previous = nullptr;
  for (const auto &meta : page.entries) {
    if (begin.compareChunkId(meta.chunkId.data()) > 0 || page.coveredEnd.compareChunkId(meta.chunkId.data()) <= 0 ||
        (previous && compareSyncChunkIds(previous->data(), meta.chunkId.data()) >= 0)) {
      return makeError(StatusCode::kDataCorruption, "unordered, duplicate, or out-of-range sync page entry");
    }
    previous = &meta.chunkId;
  }
  return Void{};
}

inline constexpr uint32_t kMaxChunkMetadataPageSize = 1u << 22;

struct GetAllChunkMetadataReq {
  SERDE_STRUCT_FIELD(targetId, TargetId{});
  // If vChainId is not specified, then directly use the query result of targetId to ensure compatibility.
  SERDE_STRUCT_FIELD(vChainId, VersionedChainId{});
  SERDE_STRUCT_FIELD(ignoreTargetState, false);
  // Zero requests all metadata and ignores begin.
  SERDE_STRUCT_FIELD(pageSize, uint32_t{});
  // Inclusive ID in the target's scan order. An empty ID starts the scan.
  SERDE_STRUCT_FIELD(begin, ChunkId{});
};
static_assert(serde::Serializable<GetAllChunkMetadataReq>);

struct GetAllChunkMetadataRsp {
  SERDE_STRUCT_FIELD(chunkMetaVec, ChunkMetaVector{});
  SERDE_STRUCT_FIELD(nextBegin, std::optional<ChunkId>{});  // First unreturned ID, absent at EOF.
  SERDE_STRUCT_FIELD(paginated, false);
};
static_assert(serde::Serializable<GetAllChunkMetadataRsp>);

/* ListChunks */
struct ListChunksOp {
  SERDE_STRUCT_FIELD(vChainId, VersionedChainId{});
  SERDE_STRUCT_FIELD(chunkIdRange, ChunkIdRange{});
  // If a timestamp range is specified, the chunk id range will no longer take effect.
  // The chunk metadata returned based on the timestamp range is guaranteed to be derived from the same snapshot, but it
  // is not necessarily the latest.
  SERDE_STRUCT_FIELD(timestampRange, std::optional<TimestampRange>{});
};
static_assert(serde::Serializable<ListChunksOp>);

struct ListChunksReq {
  SERDE_STRUCT_FIELD(payloads, std::vector<ListChunksOp>{});
  SERDE_STRUCT_FIELD(tag, MessageTag{});
  SERDE_STRUCT_FIELD(retryCount, uint32_t{});
  SERDE_STRUCT_FIELD(userInfo, flat::UserInfo{});
  SERDE_STRUCT_FIELD(featureFlags, uint32_t{});
  SERDE_STRUCT_FIELD(debugFlags, DebugFlags{});
};
static_assert(serde::Serializable<ListChunksReq>);

struct ListChunksResult {
  SERDE_STRUCT_FIELD(statusCode, Result<Void>{makeError(StorageClientCode::kNotInitialized)});
  SERDE_STRUCT_FIELD(chunkMetaVec, ChunkMetaVector{});
  SERDE_STRUCT_FIELD(moreChunksInRange, bool{});

 public:
  ListChunksResult() = default;
  ListChunksResult(uint32_t statusCode)
      : ListChunksResult(makeError(statusCode), {}, false) {}
  ListChunksResult(folly::Unexpected<Status> &&status)
      : ListChunksResult(status, {}, false) {}
  ListChunksResult(Result<Void> statusCode, ChunkMetaVector chunkMetaVec, bool moreChunksInRange)
      : statusCode(std::move(statusCode)),
        chunkMetaVec(std::move(chunkMetaVec)),
        moreChunksInRange(moreChunksInRange) {}
};
static_assert(serde::Serializable<ListChunksResult>);

struct ListChunksRsp {
  SERDE_STRUCT_FIELD(results, std::vector<ListChunksResult>{});
};
static_assert(serde::Serializable<ListChunksRsp>);

/* mergeQueryChunks */
struct MergeQueryChunksReq {
  // Distinct chains in tie-breaking order. Every chain must be local to this server.
  SERDE_STRUCT_FIELD(vChainIds, std::vector<VersionedChainId>{});
  // [begin, end), excluding the engine namespace, with one global result limit.
  SERDE_STRUCT_FIELD(chunkIdRange, ChunkIdRange{});
  SERDE_STRUCT_FIELD(tag, MessageTag{});
  SERDE_STRUCT_FIELD(retryCount, uint32_t{});
  SERDE_STRUCT_FIELD(userInfo, flat::UserInfo{});
  SERDE_STRUCT_FIELD(featureFlags, uint32_t{});
  SERDE_STRUCT_FIELD(debugFlags, DebugFlags{});
};
static_assert(serde::Serializable<MergeQueryChunksReq>);

struct MergeQueryChunk {
  SERDE_STRUCT_FIELD(chainId, ChainId{});
  SERDE_STRUCT_FIELD(chunkMeta, ChunkMeta{});
};
static_assert(serde::Serializable<MergeQueryChunk>);

struct MergeQueryChunksRsp {
  // Ascending chunk ID order, retaining equal IDs in input-chain order. A limit
  // can split equal IDs, so last ID + '\0' is safe for pagination only if IDs
  // are unique across all sources. Sources do not share an atomic snapshot.
  SERDE_STRUCT_FIELD(chunks, std::vector<MergeQueryChunk>{});
};
static_assert(serde::Serializable<MergeQueryChunksRsp>);

/* batchCopy */
struct SourceChunk {
  SERDE_STRUCT_FIELD(chainId, ChainId{});
  SERDE_STRUCT_FIELD(chunkId, ChunkId{});
  SERDE_STRUCT_FIELD(chunkVer, ChunkVer{});
  SERDE_STRUCT_FIELD(offset, uint32_t{});
  SERDE_STRUCT_FIELD(length, uint32_t{});

 public:
  SourceChunk() = default;
  SourceChunk(ChainId chainId, ChunkId chunkId, ChunkVer chunkVer, uint32_t offset, uint32_t length)
      : chainId(chainId),
        chunkId(chunkId),
        chunkVer(chunkVer),
        offset(offset),
        length(length) {}
};
static_assert(serde::Serializable<SourceChunk>);

struct CopyIO {
  SERDE_STRUCT_FIELD(chunkSize, uint32_t{});
  SERDE_STRUCT_FIELD(key, GlobalKey{});
  SERDE_STRUCT_FIELD(sourceChunks, std::vector<SourceChunk>{});
  SERDE_STRUCT_FIELD(tag, MessageTag{});
  SERDE_STRUCT_FIELD(retryCount, uint32_t{});
};

struct BatchCopyReq {
  SERDE_STRUCT_FIELD(payloads, std::vector<CopyIO>{});
  SERDE_STRUCT_FIELD(userInfo, flat::UserInfo{});
  SERDE_STRUCT_FIELD(featureFlags, uint32_t{});
  SERDE_STRUCT_FIELD(debugFlags, DebugFlags{});
};

struct BatchCopyRsp {
  SERDE_STRUCT_FIELD(results, std::vector<IOResult>());
};

struct SyncStartReq {
  SERDE_STRUCT_FIELD(vChainId, VersionedChainId{});
  SERDE_STRUCT_FIELD(rdmaPull, net::RDMAPullRequest{});
  SERDE_STRUCT_FIELD(acceptCompressedRdmaPull, false);
};
static_assert(serde::Serializable<SyncStartReq>);

struct SyncScanReq {
  SERDE_STRUCT_FIELD(vChainId, VersionedChainId{});
  SERDE_STRUCT_FIELD(targetId, TargetId{});
  SERDE_STRUCT_FIELD(begin, SyncChunkBoundary{});
  SERDE_STRUCT_FIELD(upperBound, SyncChunkBoundary::end());
  SERDE_STRUCT_FIELD(maxCommitted, uint32_t{1u << 20});
};
static_assert(serde::Serializable<SyncScanReq>);

enum class SyncStartCompression : uint8_t {
  NONE = 0,
  ZSTD = 1,
};

struct TargetSyncInfo {
  SERDE_STRUCT_FIELD(metas, ChunkMetaVector{});
  SERDE_STRUCT_FIELD(rdmaPull, net::RDMAPullResult{});
  SERDE_STRUCT_FIELD(rdmaPullCompression, SyncStartCompression::NONE);
  SERDE_STRUCT_FIELD(rdmaPullUncompressedBytes, uint64_t{});
};
static_assert(serde::Serializable<TargetSyncInfo>);

struct SyncDoneReq {
  SERDE_STRUCT_FIELD(vChainId, VersionedChainId{});
};
static_assert(serde::Serializable<SyncDoneReq>);

struct SyncDoneRsp {
  SERDE_STRUCT_FIELD(result, IOResult{});
};
static_assert(serde::Serializable<SyncDoneRsp>);

struct SpaceInfoReq {
  SERDE_STRUCT_FIELD(tag, MessageTag{});
  SERDE_STRUCT_FIELD(force, bool{});
};
static_assert(serde::Serializable<SpaceInfoReq>);

struct SpaceInfo {
  SERDE_STRUCT_FIELD(path, std::string{});
  SERDE_STRUCT_FIELD(capacity, uint64_t{});
  SERDE_STRUCT_FIELD(free, uint64_t{});
  SERDE_STRUCT_FIELD(available, uint64_t{});
  SERDE_STRUCT_FIELD(targetIds, std::vector<hf3fs::flat::TargetId>{});
  SERDE_STRUCT_FIELD(manufacturer, std::string{});
  SERDE_STRUCT_FIELD(firmware, std::string{});
  SERDE_STRUCT_FIELD(mediaType, DiskMediaType::UNKNOWN);
  SERDE_STRUCT_FIELD(qosRuleIndex, std::optional<uint32_t>{});  // Zero-based index in disk_rules.
};
static_assert(serde::Serializable<SpaceInfo>);

struct SpaceInfoRsp {
  SERDE_STRUCT_FIELD(spaceInfos, std::vector<SpaceInfo>{});
};
static_assert(serde::Serializable<SpaceInfoRsp>);

struct CreateTargetReq {
  SERDE_STRUCT_FIELD(targetId, TargetId{});
  SERDE_STRUCT_FIELD(diskIndex, uint32_t{});
  // Retain the file and chunk size fields for wire compatibility with older peers.
  SERDE_STRUCT_FIELD(physicalFileCount, 256u);
  SERDE_STRUCT_FIELD(chunkSizeList, (std::vector<Size>{512_KB, 1_MB, 2_MB, 4_MB, 16_MB, 64_MB}));
  SERDE_STRUCT_FIELD(allowExistingTarget, true);
  SERDE_STRUCT_FIELD(chainId, ChainId{});
  SERDE_STRUCT_FIELD(addChunkSize, false);
  // New servers always create chunk-engine targets. Older servers need this flag.
  SERDE_STRUCT_FIELD(useNewChunkEngine, true);
  SERDE_STRUCT_FIELD(maxDiskSpaceUsageRatio, 1.0);
  SERDE_STRUCT_FIELD(userInfo, flat::UserInfo{});
};

struct CreateTargetRsp {
  SERDE_STRUCT_FIELD(dummy, Void{});
};

struct OfflineTargetReq {
  SERDE_STRUCT_FIELD(targetId, TargetId{});
  SERDE_STRUCT_FIELD(force, false);
  // If vChainId is not specified, then directly use the query result of targetId to ensure compatibility.
  SERDE_STRUCT_FIELD(vChainId, VersionedChainId{});
  SERDE_STRUCT_FIELD(userInfo, flat::UserInfo{});
};

struct OfflineTargetRsp {
  SERDE_STRUCT_FIELD(dummy, Void{});
};

struct RemoveTargetReq {
  SERDE_STRUCT_FIELD(targetId, TargetId{});
  SERDE_STRUCT_FIELD(force, false);
  SERDE_STRUCT_FIELD(userInfo, flat::UserInfo{});
};

struct RemoveTargetRsp {
  SERDE_STRUCT_FIELD(dummy, Void{});
};

struct DisableTargetReq {
  SERDE_STRUCT_FIELD(targetId, TargetId{});
  SERDE_STRUCT_FIELD(force, false);
};

struct DisableTargetRsp {
  SERDE_STRUCT_FIELD(dummy, Void{});
};

struct EnableTargetReq {
  SERDE_STRUCT_FIELD(targetId, TargetId{});
  SERDE_STRUCT_FIELD(moveToChainId, std::optional<ChainId>{});
  SERDE_STRUCT_FIELD(userInfo, flat::UserInfo{});
};

struct EnableTargetRsp {
  SERDE_STRUCT_FIELD(dummy, Void{});
};

struct QueryChunkReq {
  SERDE_STRUCT_FIELD(chainId, ChainId{});
  SERDE_STRUCT_FIELD(chunkId, ChunkId{});
};

struct Successor {
  SERDE_STRUCT_FIELD(nodeInfo, flat::NodeInfo{});
  SERDE_STRUCT_FIELD(targetInfo, flat::TargetInfo{});
};

struct ReplicaAddress {
  SERDE_STRUCT_FIELD(targetId, TargetId{});
  SERDE_STRUCT_FIELD(publicState, flat::PublicTargetState::INVALID);
  SERDE_STRUCT_FIELD(address, net::Address{});
  SERDE_STRUCT_FIELD(addresses, std::vector<net::Address>{});
  SERDE_STRUCT_FIELD(nodeId, flat::NodeId{});
};

STRONG_TYPEDEF(uint32_t, PrefixId);

class StorageTarget;
struct Target {
  std::shared_ptr<StorageTarget> storageTarget;
  std::weak_ptr<bool> weakStorageTarget;
  // The chain membership at vChainId. Null while the target is in no chain.
  std::shared_ptr<const ChainRouting> chainRouting;
  // The mgmtd OFFLINE decision survives same-chain reload to fence delayed peer updates.
  VersionedChainId offlineChainVersion{};
  SERDE_STRUCT_FIELD(targetId, TargetId{});
  SERDE_STRUCT_FIELD(path, Path{});
  SERDE_STRUCT_FIELD(diskError, false);
  SERDE_STRUCT_FIELD(lowSpace, false);
  SERDE_STRUCT_FIELD(rejectCreateChunk, false);
  SERDE_STRUCT_FIELD(isHead, false);
  SERDE_STRUCT_FIELD(isTail, false);
  SERDE_STRUCT_FIELD(vChainId, VersionedChainId{});
  SERDE_STRUCT_FIELD(localState, flat::LocalTargetState::INVALID);
  SERDE_STRUCT_FIELD(publicState, flat::PublicTargetState::INVALID);
  SERDE_STRUCT_FIELD(successor, std::optional<Successor>{});
  SERDE_STRUCT_FIELD(diskIndex, uint32_t{});
  SERDE_STRUCT_FIELD(chainId, ChainId{});
  SERDE_STRUCT_FIELD(offlineUponUserRequest, false);
  SERDE_STRUCT_FIELD(useChunkEngine, false);
  SERDE_STRUCT_FIELD(offlineCausedByStop, false);
  SERDE_STRUCT_FIELD(chainAddresses, std::vector<ReplicaAddress>{});
  // prefix for chunk engine.
  // for older versions of the target, use the chain ID as the prefix; for newer versions of the target, the assigned
  // engine ID will be used as the prefix.
  SERDE_STRUCT_FIELD(prefixId, PrefixId{});
  SERDE_STRUCT_FIELD(lastVerifyTimestamp, UtcTime{});
  SERDE_STRUCT_FIELD(disabled, false);
  SERDE_STRUCT_FIELD(disabledTimestamp, UtcTime{});
  SERDE_STRUCT_FIELD(disabledPersistTimestamp, UtcTime{});
  SERDE_STRUCT_FIELD(moveToChainId, std::optional<ChainId>{});

 public:
  // All endpoints of the successor node; the net layer picks a healthy one and
  // fails over between them.
  Result<net::AddressList> getSuccessorAddrs() const;

  bool upToDate() const { return localState == flat::LocalTargetState::UPTODATE; }

  bool unrecoverableOffline() const { return diskError || offlineUponUserRequest || offlineCausedByStop || disabled; }
};
using TargetPtr = std::shared_ptr<const Target>;

struct QueryChunkRsp {
  SERDE_STRUCT_FIELD(target, Target{});
  SERDE_STRUCT_FIELD(meta, Result<ChunkMetadata>{makeError(StatusCode::kInvalidArg)});
};

struct QueryTargetsReq {
  SERDE_STRUCT_FIELD(dummy, Void{});
};

struct QueryTargetsRsp {
  SERDE_STRUCT_FIELD(targets, std::vector<Target>{});
};

struct ServiceRequestContext {
  const std::string_view requestType = "dummyReq";
  const MessageTag tag{};
  const uint32_t retryCount{};
  const flat::UserInfo userInfo{};
  DebugFlags debugFlags{};
  serde::CallContext *callContext{};
};

struct StorageEventTrace {
  SERDE_STRUCT_FIELD(clusterId, String{});
  SERDE_STRUCT_FIELD(nodeId, NodeId{});
  SERDE_STRUCT_FIELD(targetId, TargetId{});
  SERDE_STRUCT_FIELD(updateReq, UpdateReq{});
  SERDE_STRUCT_FIELD(updateRes, IOResult{});
  SERDE_STRUCT_FIELD(forwardRes, IOResult{});
  SERDE_STRUCT_FIELD(commitIO, CommitIO{});
  SERDE_STRUCT_FIELD(commitRes, IOResult{});
  SERDE_STRUCT_FIELD(next, std::shared_ptr<StorageEventTrace>{});
};

#define LIST_FOREACH(item, head) for (auto item = &(head); item != nullptr; item = item->next.get())
#define LIST_FOREACH_ZIP(item_a, head_a, item_b, head_b)                                                      \
  for (auto [item_a, item_b] = std::make_tuple(&(head_a), &(head_b)); item_a != nullptr || item_b != nullptr; \
       item_a = item_a->next.get(), item_b = item_b->next.get())                                              \
    if (UNLIKELY(item_a == nullptr || item_b == nullptr)) {                                                   \
      XLOGF(DFATAL, "impossible foreach! {} {}", fmt::ptr(item_a), fmt::ptr(item_b));                         \
    } else

#define LIST_FOREACH_ZIP_3(item_a, head_a, item_b, head_b, item_c, head_c)                                  \
  for (auto [item_a, item_b, item_c] = std::make_tuple(&(head_a), &(head_b), &(head_c));                    \
       item_a != nullptr || item_b != nullptr || item_c != nullptr;                                         \
       item_a = item_a->next.get(), item_b = item_b->next.get(), item_c = item_c->next.get())               \
    if (UNLIKELY(item_a == nullptr || item_b == nullptr || item_c == nullptr)) {                            \
      XLOGF(DFATAL, "impossible foreach! {} {} {} ", fmt::ptr(item_a), fmt::ptr(item_b), fmt::ptr(item_c)); \
    } else

// Copy one batch node without cloning its successor chain. The destination's next is unchanged.
template <serde::SerdeType T>
inline void copyExceptNext(T &target, const T &source) {
  refl::Helper::iterate<T>([&](auto type) {
    if constexpr (type.name != "next") {
      target.*(type.getter) = source.*(type.getter);
    }
  });
}

template <class T>
inline void list_concat(T &head, T *&tail, auto &&item) {
  if (tail == nullptr) {
    head = std::forward<T>(item);
    tail = &head;
  } else {
    tail->next = std::make_unique<T>(std::forward<T>(item));
    LIST_FOREACH(item, *tail->next) { tail = item; }
  }
}

template <class R = IOResult, auto F = &R::lengthInfo>
inline R list_make_error(const auto &inputs, folly::Unexpected<Status> &&error) {
  if (inputs.next == nullptr) {
    R output;
    output.*F = std::move(error);
    return output;
  }

  R outputs;
  R *tail = nullptr;
  LIST_FOREACH(input, inputs) {
    R item{};
    item.*F = error;
    list_concat(outputs, tail, std::move(item));
  }
  return outputs;
}

// Returns the first real error in a batch result. A kAbortedByBatch result only says that a
// sibling operation failed, so it must not hide the sibling's status code. Returns nullptr
// when every result succeeded.
inline const Status *findBatchError(const IOResult &results) {
  const Status *firstError = nullptr;
  LIST_FOREACH(result, results) {
    if (result->lengthInfo.hasValue()) {
      continue;
    }
    if (firstError == nullptr) {
      firstError = &result->lengthInfo.error();
    }
    if (result->lengthInfo.error().code() != StorageCode::kAbortedByBatch) {
      return &result->lengthInfo.error();
    }
  }
  return firstError;
}

inline size_t list_length(const auto &head) {
  size_t len = 0;
  LIST_FOREACH(item, head) { ++len; }
  return len;
}

inline bool list_all_same(const auto &inputs, auto &&func) {
  auto first = func(inputs);
  LIST_FOREACH(item, inputs) {
    auto value = func(*item);
    if (UNLIKELY(value != first)) {
      return false;
    }
  }
  return true;
}

// Chunk engine disk/chunk-size level usage info, for webui visualization.
struct ChunkEngineUsageBySize {
  SERDE_STRUCT_FIELD(chunkSize, uint64_t{});
  SERDE_STRUCT_FIELD(positionCount, uint64_t{});
  SERDE_STRUCT_FIELD(allocatedSize, uint64_t{});
  SERDE_STRUCT_FIELD(reservedSize, uint64_t{});
  SERDE_STRUCT_FIELD(fullGroups, uint64_t{});
  SERDE_STRUCT_FIELD(activeGroups, uint64_t{});
  SERDE_STRUCT_FIELD(emptyGroups, uint64_t{});
};
static_assert(serde::Serializable<ChunkEngineUsageBySize>);

struct ChunkEngineUsagePerDisk {
  SERDE_STRUCT_FIELD(diskIndex, uint32_t{});
  SERDE_STRUCT_FIELD(diskPath, std::string{});
  SERDE_STRUCT_FIELD(usageBySize, std::vector<ChunkEngineUsageBySize>{});
  // At least one local target on this disk has been offlined with Target::diskError.
  SERDE_STRUCT_FIELD(diskError, false);
};
static_assert(serde::Serializable<ChunkEngineUsagePerDisk>);

struct ChunkEngineUsageReq {
  SERDE_STRUCT_FIELD(dummy, Void{});
};
static_assert(serde::Serializable<ChunkEngineUsageReq>);

struct ChunkEngineUsageRsp {
  SERDE_STRUCT_FIELD(disks, std::vector<ChunkEngineUsagePerDisk>{});
};
static_assert(serde::Serializable<ChunkEngineUsageRsp>);

}  // namespace hf3fs::storage

namespace hf3fs::serde {

template <>
struct RequestUserInfo<storage::UpdateReq> {
  static constexpr bool kSupported = true;
  static const flat::UserInfo *get(const storage::UpdateReq &req) { return &req.userInfo; }
  static uint32_t getUid(const storage::UpdateReq &, const flat::UserInfo &) {
    // Ordinary replication and resync share UID 3 for RPC admission.
    return storage::kResyncWorkerUid.toUnderType();
  }
};

// Copy is an administrative operation that can issue a foreground read under its UID.
// Target administration authenticates its caller separately from the claimed UID.
template <class Request>
  requires(std::is_same_v<Request, storage::BatchCopyReq> || std::is_same_v<Request, storage::CreateTargetReq> ||
           std::is_same_v<Request, storage::OfflineTargetReq> || std::is_same_v<Request, storage::RemoveTargetReq> ||
           std::is_same_v<Request, storage::EnableTargetReq>)
struct RequestUserInfo<Request> {
  static constexpr bool kSupported = false;
  static const flat::UserInfo *get(const Request &) { return nullptr; }
};

}  // namespace hf3fs::serde

template <>
struct ::hf3fs::serde::SerdeMethod<hf3fs::storage::UInt8Vector> {
  static void serializeRpcJson(const hf3fs::storage::UInt8Vector &o, Out<JsonObject> &out);
  static Result<Void> deserializeRpcJson(hf3fs::storage::UInt8Vector &o, In<JsonObject> &in);

  static void serialize(const hf3fs::storage::UInt8Vector &o, auto &out) {
    static_assert(requires { typename std::decay_t<decltype(out)>::is_binary_out; });

    auto start = out.tableBegin(false);
    serde::serialize(o.data, out);
    out.tableEnd(start);
  }

  static Result<Void> deserialize(hf3fs::storage::UInt8Vector &o, auto &in) {
    static_assert(requires { typename std::decay_t<decltype(in)>::is_binary_in; });

    auto table = in.parseTable();
    RETURN_AND_LOG_ON_ERROR(table);

    Varint64 size;
    RETURN_AND_LOG_ON_ERROR(serde::deserialize(size, *table));
    if (UNLIKELY(size > table->str().size())) {
      return makeError(StatusCode::kSerdeInsufficientLength,
                       fmt::format("uint8 vector short {} > {}", size, table->str().size()));
    }

    o.data.resize(size);
    if (size != 0) {
      std::memcpy(o.data.data(), table->str().data(), size);
      table->str().remove_prefix(size);
    }
    return Void{};
  }
};

template <>
struct ::hf3fs::serde::SerdeMethod<hf3fs::storage::InlineData> {
  static void serializeRpcJson(const hf3fs::storage::InlineData &o, Out<JsonObject> &out);
  static Result<Void> deserializeRpcJson(hf3fs::storage::InlineData &o, In<JsonObject> &in);

  static auto serialize(const hf3fs::storage::InlineData &o, auto &out) {
    return serde::serialize(static_cast<const std::string &>(o), out);
  }

  static auto deserialize(hf3fs::storage::InlineData &o, auto &in) {
    return serde::deserialize(static_cast<std::string &>(o), in);
  }

  static std::string serdeToReadable(const hf3fs::storage::InlineData &inlineData) {
    if (inlineData.empty()) {
      return std::string{"none"};
    } else {
      return fmt::format("data({})", inlineData.length());
    }
  };
};

template <>
struct std::is_convertible<hf3fs::storage::ETag, std::string> {
  static constexpr bool value = false;
};

template <>
struct ::hf3fs::serde::SerdeMethod<hf3fs::storage::ETag> {
  static auto serialize(const hf3fs::storage::ETag &o, auto &out) {
    return serde::serialize(static_cast<const std::string &>(o), out);
  }

  static auto deserialize(hf3fs::storage::ETag &o, auto &in) {
    return serde::deserialize(static_cast<std::string &>(o), in);
  }

  static std::string serdeToReadable(const hf3fs::storage::ETag &etag) {
    return hf3fs::toHexString(etag.inner);  // uppercase, two digits per byte
  };

  static Result<hf3fs::storage::ETag> serdeFromReadable(std::string_view s) {
    hf3fs::storage::ETag etag;
    if (s.size() % 2 != 0) return makeError(StatusCode::kInvalidArg, "");
    for (size_t idx = 0; idx < s.size(); idx += 2) {
      uint8_t val;
      auto [ptr, ec] = std::from_chars(&s[idx], &s[idx + 2], val, 16);
      if (ec == std::errc()) {
        etag.push_back(val);
      } else {
        return makeError(StatusCode::kInvalidArg);
      }
    }
    return etag;
  }
};

template <>
struct ::std::hash<hf3fs::storage::VersionedChainId> {
  std::size_t operator()(const hf3fs::storage::VersionedChainId &vChainId) const {
    return std::hash<uint64_t>{}((uint64_t(vChainId.chainId) << 32) | vChainId.chainVer);
  }
};

template <>
struct ::std::hash<hf3fs::storage::ETag> {
  std::size_t operator()(const hf3fs::storage::ETag &etag) const { return std::hash<std::string>{}(etag.inner); }
};

FMT_BEGIN_NAMESPACE

template <>
struct formatter<hf3fs::storage::ChunkId> : formatter<std::string_view> {
  template <typename FormatContext>
  auto format(const hf3fs::storage::ChunkId &chunkId, FormatContext &ctx) const {
    return fmt::format_to(ctx.out(), "ChunkId({})", chunkId.describeVerbose());
  }
};

template <>
struct formatter<hf3fs::storage::ChunkIdRange> : formatter<std::string_view> {
  template <typename FormatContext>
  auto format(const hf3fs::storage::ChunkIdRange &range, FormatContext &ctx) const {
    if (range.maxNumChunkIdsToProcess == 1) {
      return fmt::format_to(ctx.out(), "{}", range.begin);
    } else {
      return fmt::format_to(ctx.out(),
                            "ChunkIdRange[{}, {}){{{}}}",
                            range.begin.describeVerbose(),
                            range.end.describeVerbose(),
                            range.maxNumChunkIdsToProcess);
    }
  }
};

template <>
struct formatter<hf3fs::storage::ChecksumInfo> : formatter<std::string_view> {
  template <typename FormatContext>
  auto format(const hf3fs::storage::ChecksumInfo &checksum, FormatContext &ctx) const {
    return fmt::format_to(ctx.out(), "{}#{:08X}", magic_enum::enum_name(checksum.type), ~checksum.value);
  }
};

template <>
struct formatter<hf3fs::storage::UpdateChannel> : formatter<std::string_view> {
  template <typename FormatContext>
  auto format(const hf3fs::storage::UpdateChannel &channel, FormatContext &ctx) const {
    return fmt::format_to(ctx.out(), "@{}#{}", channel.id, channel.seqnum);
  }
};

template <>
struct formatter<hf3fs::storage::MessageTag> : formatter<std::string_view> {
  template <typename FormatContext>
  auto format(const hf3fs::storage::MessageTag &tag, FormatContext &ctx) const {
    return fmt::format_to(ctx.out(), "@{}#{}:{}", tag.clientId, tag.requestId, tag.channel);
  }
};

template <>
struct formatter<hf3fs::storage::ETag> : formatter<std::string_view> {
  template <typename FormatContext>
  auto format(const hf3fs::storage::ETag &tag, FormatContext &ctx) const {
    return fmt::format_to(ctx.out(),
                          "{:02X}",
                          fmt::join(reinterpret_cast<const std::basic_string<uint8_t> &>(tag), ""));
  }
};

template <>
struct formatter<hf3fs::storage::AccessTimestamp> : formatter<std::string_view> {
  template <typename FormatContext>
  auto format(const hf3fs::storage::AccessTimestamp &ts, FormatContext &ctx) const {
    return fmt::format_to(ctx.out(), "AccessTimestamp({}, {})", ts.primaryTs(), ts.secondaryTs());
  }
};

FMT_END_NAMESPACE
