#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <folly/experimental/coro/Mutex.h>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "client/blobdir/ReadVersion.h"
#include "client/storage/StorageClient.h"
#include "common/net/ib/RDMABuf.h"
#include "common/utils/Coroutine.h"
#include "common/utils/Result.h"
#include "common/utils/UtcTime.h"
#include "common/utils/Uuid.h"
#include "fbs/core/user/User.h"
#include "fbs/meta/Schema.h"
#include "fbs/storage/Common.h"

namespace hf3fs::storage::client {
class StorageClientImpl;
namespace blob {
class StorageClientBlobImpl;
}  // namespace blob
}  // namespace hf3fs::storage::client

namespace hf3fs::blobdir {

// Blob directory storage protocol.
//
// A blob is one inline index chunk — the commit point, addressed by (directory inode,
// name), whose whole content is a small serde BlobIndex record {blobLength} resident in
// the chunk engine's meta KV — plus N = ceil(blobLength / chunkSize) uniform data chunks
// addressed by the put generation's uuid (an empty blob is just the index). The
// index chunk's storage etag contains the raw 16 UUID bytes. From record format 2
// on it also carries an 8-byte big-endian sequence number (>= 1) identifying a revision
// of the same data UUID. Current writers publish only formats 0/1 and use the complete etag
// for conditional replacement and removal. Etag support (write desiredTag/expectedTag/
// TagMatchOrCreate, conditional remove, etag returned by read/list/query) is a hard
// capability of the backend.
// Because the index is an inline chunk, lookup/stat and directory enumeration are
// memory-level metadata operations with zero data-disk IO: point reads answer from the
// engine meta, and range lists carry the record back in ChunkMeta::inlineData.
//
// The public interface is blob/directory granular: callers address blobs by
// (dir inode id, directory layout, name) and never see chunk ids or chains — chain routing
// (name/uuid hash × routing info from the storage client's mgmtd client) happens inside.
// The directory layout is the index layout. A generation's data uses the index layout
// unless its record names its own data layout (BlobAttr::dataLayout); the
// directory's current data layout for new puts is putDataLayout(). Under the index layout,
// data chunk 0 is placed by the name hash, so it shares the index chunk's chain and a put's
// commit can write both in one atomic same-chain batch (see dataChain / the put path); data
// chunks i >= 1, and every chunk of a recorded data layout, spread over the stripe from the
// put uuid.
// Blobs are put-only: a put session assembles a whole blob (writes at arbitrary offsets
// are fine before the commit) and commits it atomically; a committed blob is never
// overwritten in place, while readBlob supports arbitrary ranges. Directory GC uses
// removeDirChunks to cover every object under an id prefix regardless of name.
//
// There is a single implementation over the abstract StorageClient; both backends are
// supported. Data chunks are DataChunk-form logical ids and go through the wired client
// as-is — under the blob backend (StorageClientBlobImpl) they get its full treatment
// (CR/EC transitions, logical deletion), which is also why they must never bypass it.
// Index chunks cannot: index writes carry UpdateFlags::InlineChunk, which the blob
// backend's public write path cannot express, and their 0x04 id prefix is outside its
// logical id space. So every index-namespace operation routes to a CR-protocol
// client — the wired client itself, or the blob backend's underlying raw CR client
// (getRawClient) when the blob backend is wired; see storageFor().
//
// Chunk id encoding (big endian; both namespaces share the isomorphic header
// [1B namespace][1B 0x01][8B dirInode]):
//   index : [0x04][0x01][8B dirInode][1B nameLen][name]      11 + nameLen, variable
//   data i: [0x00][0x01][8B dirInode][16B putUuid][2B i]     28, fixed
// Data chunk i covers blob bytes [i·chunkSize, (i+1)·chunkSize), i in [0, 65536).
// The fixed-length data ids are trivially prefix free; the nameLen byte makes the
// variable-length index namespace prefix free as well: no valid id is a prefix
// of another, and no valid id is a proper prefix or extension of an
// incrementedAsBigEndian() range endpoint either (all-0xff names are rejected, so an
// endpoint's carry stays inside the name field and never rewrites the id structure).
// This keeps range scans complete and point ranges [id, id+1) limited to the requested
// id even when the engine stores metadata keys with inverted bytes.
//
// The implementation is split by purpose: BlobDirectory.cc holds construction and the
// addressing layer (id encoding/parsing, chain routing), Read.cc the read side
// (stat/read/list), Write.cc the write side (the put path), Remove.cc the deletion side
// (removeBlob and the GC sweeps). PutSession.h declares the put session; Internal.h
// carries the internals the files share (the BlobIndex record codec, layout checks).
class BlobDirectory {
 public:
  using StorageClient = storage::client::StorageClient;

  static constexpr size_t kMaxNameLength = 255;  // POSIX NAME_MAX

  // id byte counts per the encoding above: an index id is 11 header bytes
  // ([type][ns][8B dirInode][nameLen]) plus the name; a data id is always 28.
  static constexpr size_t kIndexIdOverhead = 11;
  static constexpr size_t kDataIdLength = 28;
  static constexpr uint32_t kMaxDataChunks = 65536;  // 16-bit chunk index, 0-based
  // chunkSize of index chunk writes (an engine size-class hint only — inline chunks live
  // in the meta KV; same value StorageClientBlobImpl uses for its inline MetaChunks) and
  // the engine's inline cap: the only size bound of a serialized BlobIndex record (a few
  // bytes, plus the data layout when recorded), on both sides. Readers always read and
  // decode up to this cap and the serde table's length prefix skips unknown trailing
  // fields, so a larger record from a newer writer still reads whole and decodes on an
  // older client.
  static constexpr uint32_t kIndexChunkSize = 4096;

  // Format versions, bumped only for incompatible changes; a client supports
  // every version up to its current one. The directory format (meta::BlobDirInfo) covers
  // addressing; the blob format (BlobIndex::formatVersion, written with every commit and
  // checked by decodeIndex) covers one generation's interpretation.
  // Ordinary puts publish format 0 or 1. Format 2 is read-only for this client. Every
  // format >= kBlobFormatVersionedETag uses the 24-byte (UUID, seq) etag.
  static constexpr uint8_t kBlobFormatBase = 0;           // data uses the index layout
  static constexpr uint8_t kBlobFormatDataLayout = 1;     // the record carries its data layout
  static constexpr uint8_t kBlobFormatVersionedETag = 2;  // UUID + sequence, with optional data layout
  static constexpr uint8_t kMaxBlobFormatVersion = kBlobFormatVersionedETag;

  // Must pass before any operation addressing objects of `dir`: kNotSupported for a newer
  // directory format, kInvalidArg if `dir` is not a blob directory.
  static Result<Void> checkDirFormat(const meta::Inode &dir);

  // The data layout new puts into `dir` pass to beginPut: the last of BlobDirInfo::dataLayouts,
  // nullopt when there is none.
  static std::optional<meta::Layout> putDataLayout(const meta::Directory &dir);

  // `storage` may be either backend: a CR-protocol client (StorageClientImpl) serves
  // both namespaces directly; the blob backend (StorageClientBlobImpl) serves the data
  // namespace while its raw CR client serves the index namespace (class comment). The
  // raw CR client must be a StorageClientImpl, supporting etags and batchMultiUpdate.
  // `stagingPool` funds the put path's per-commit staging lease (FUSE passes its
  // d.bufPool; tests create a small one — pool buffers work without RDMA devices). Its
  // buffer size does not bound the directory chunkSize: a chunk 0 larger than one buffer
  // is written through the lease in pieces. Reads, listing and removal never touch
  // it, so read/GC-only users (e.g. the meta GC sweep) may leave it null — beginPut then
  // fails with kInvalidArg.
  explicit BlobDirectory(std::shared_ptr<StorageClient> storage,
                         std::shared_ptr<net::RDMABufPool> stagingPool = nullptr,
                         uint32_t removeBatchSize = kRemoveBatchSize,
                         uint32_t listBatchSize = kListBatchSize);

  // Thread-safe updates: cleanup snapshots its cap; listing reads it for each page.
  void setBatchSizes(uint32_t removeBatchSize, uint32_t listBatchSize);

  /* Chunk id construction (pure functions; the encoding is a protocol constant).
     Blob-granular callers never need these; they exist for GC/audit tooling and tests. */

  // A valid blob name is 1..255 bytes without '/' or NUL, not "." / "..", not under the
  // ".hf3fs_" prefix (reserved for future internal objects), and not all 0xff bytes
  // (the one input whose range-endpoint carry would escape the name field).
  static Result<Void> validateName(std::string_view name);

  static Result<storage::ChunkId> indexChunkId(meta::InodeId dirId, std::string_view name);
  static Result<storage::ChunkId> dataChunkId(meta::InodeId dirId, const Uuid &putUuid, uint32_t index);

  // Chain of a chunk. `layout` is the index layout; `dataLayout` is the
  // generation's recorded data layout (BlobAttr::dataLayout, nullopt = the index layout).
  // The hashes only balance load, but they are protocol constants: readers recompute them
  // to locate chunks. Without a recorded data layout, data chunk 0 uses the name hash and
  // so shares the index chunk's chain — the same-chain prerequisite of the put commit's
  // atomic [data chunk 0, index] batch; every other data chunk i walks the data
  // stripe from the put uuid's low 64 bits + i.
  static Result<flat::ChainRef> indexChain(const meta::Layout &layout, std::string_view name);
  static Result<flat::ChainRef> dataChain(const meta::Layout &layout,
                                          const std::optional<meta::Layout> &dataLayout,
                                          std::string_view name,
                                          const Uuid &putUuid,
                                          uint32_t index);

  // [begin, end) id ranges. indexRange covers names AND receipts for directory GC;
  // indexNameRange excludes nameLen = 0 receipts for readdir/emptiness probes.
  // generationRange covers one put generation's data chunks; dirRanges is the two
  // whole namespaces together — the GC sweep unit.
  static std::pair<storage::ChunkId, storage::ChunkId> indexRange(meta::InodeId dirId);
  static std::pair<storage::ChunkId, storage::ChunkId> indexNameRange(meta::InodeId dirId);
  static std::pair<storage::ChunkId, storage::ChunkId> dataRange(meta::InodeId dirId);
  // Durable commit receipts: raw CR, co-located with the name's index chain. Kept
  // in the index namespace with reserved nameLen = 0, outside name/data scans.
  static storage::ChunkId commitMarkerChunkId(meta::InodeId dirId, const Uuid &putUuid);
  static std::pair<storage::ChunkId, storage::ChunkId> generationRange(meta::InodeId dirId, const Uuid &putUuid);
  static std::array<std::pair<storage::ChunkId, storage::ChunkId>, 2> dirRanges(meta::InodeId dirId);

  /* Backend status code normalization. The storage client converts server codes into
     client codes (StatusCodeConversion), but raw server codes have leaked through per-IO
     result paths before (cf. isReadNotFound in storage/blob/CRRead.cc) — accept both. */

  static bool isAlreadyExists(status_code_t code) {
    return code == StorageClientCode::kChunkAlreadyExists || code == StorageClientCode::kBlobAlreadyExists ||
           code == StorageCode::kChunkAlreadyExists;
  }

  static bool isNotFound(status_code_t code) {
    return code == StorageClientCode::kChunkNotFound || code == StorageCode::kChunkMetadataNotFound;
  }

  static bool isETagMismatch(status_code_t code) {
    return code == StorageClientCode::kChunkETagMismatch || code == StorageCode::kChunkETagMismatch;
  }

  /* Blob-granular operations. `layout` is the directory's immutable layout assigned at
     mkdir; `dirId` the directory inode id — both come from the directory inode. */

  enum class PutMode : uint8_t {
    kFailIfExists,            // the commit fails with an isAlreadyExists() code when the name exists (O_EXCL)
    kReplace,                 // unconditional whole-blob replacement (O_TRUNC): publish by CAS,
                              // or succeed as superseded after witnessing a concurrent mutation
                              // of an existing generation during commit
    kReplaceIfMatchOrCreate,  // replace existingGeneration or create if absent; no conflict retry
  };

  // Snapshot of one index record. putUuid addresses its data chunks. (putUuid, seq) is
  // the complete etag identity: seq 0 is a format 0/1 UUID-only etag, seq >= 1 a
  // versioned etag (format 2+; an encoded zero is corruption). Readers pin the version,
  // length and data layout together.
  // timestamp is the content version's persisted mtime, or the index replica's
  // storage timestamp for older records (zero when unavailable).
  // A missing dataLayout selects the index layout.
  struct BlobAttr {
    uint64_t length{0};
    Uuid putUuid = Uuid::zero();
    UtcTime timestamp{};
    std::optional<meta::Layout> dataLayout;
    uint64_t seq = 0;
    bool hasPersistedMtime = false;

    BlobVersion version() const { return {putUuid, seq}; }
    bool versionedETag() const { return seq != 0; }
    const meta::Layout &dataLayoutOr(const meta::Layout &indexLayout) const {
      return dataLayout ? *dataLayout : indexLayout;
    }
  };

  struct BlobEntry {
    std::string name;
    uint64_t length{0};
    Uuid putUuid = Uuid::zero();
    UtcTime timestamp{};
    std::optional<meta::Layout> dataLayout;
    uint64_t seq = 0;
    bool hasPersistedMtime = false;

    static BlobEntry fromAttr(std::string name, BlobAttr attr) {
      return {std::move(name),
              attr.length,
              attr.putUuid,
              attr.timestamp,
              std::move(attr.dataLayout),
              attr.seq,
              attr.hasPersistedMtime};
    }
    BlobAttr attr() const { return {length, putUuid, timestamp, dataLayout, seq, hasPersistedMtime}; }
  };

  // Returns std::nullopt when the blob does not exist. One exact-id read of the inline
  // index uses only the metadata KV, avoiding data-disk IO and range ordering constraints.
  CoTryTask<std::optional<BlobAttr>> statBlob(const flat::UserInfo &userInfo,
                                              meta::InodeId dirId,
                                              const meta::Layout &layout,
                                              std::string_view name);

  // Optional first-read index query, e.g. to refresh the caller's inode attributes.
  // ReadSession awaits it under the initialization lock. Speculative reads, retries
  // and pinned reads diagnose errors with statBlob directly, without this callback.
  // Empty uses statBlob directly.
  using ReadStat = std::function<CoTryTask<std::optional<BlobAttr>>()>;

  struct ReadHint {
    std::optional<BlobAttr> attr;
    bool needsRefresh = false;
  };
  using ReadHintProvider = std::function<ReadHint()>;

  // First nonempty read takes the current local hint under the initialization
  // lock. Selection is fixed before a recovery read, including failed recovery.
  // Policy is captured at open; hints and shared stale state remain live.
  class ReadSession {
   public:
    explicit ReadSession(BlobAttr hint, bool revalidateOnFirstRead = false)
        : ReadSession([hint] { return ReadHint{hint}; }, std::make_shared<ReadVersions>(), revalidateOnFirstRead) {}
    ReadSession(ReadHintProvider hint, std::shared_ptr<ReadVersions> versions, bool revalidateOnFirstRead = false)
        : hint_(std::move(hint)),
          versions_(std::move(versions)),
          revalidateOnFirstRead_(revalidateOnFirstRead) {}
    CoTryTask<uint64_t> read(BlobDirectory &dir,
                             const flat::UserInfo &userInfo,
                             meta::InodeId dirId,
                             const meta::Layout &layout,
                             std::string_view name,
                             uint64_t offset,
                             uint8_t *data,
                             uint64_t length,
                             storage::client::IOBuffer *buffer,
                             ReadStat stat = {});

   private:
    const ReadHintProvider hint_;
    const std::shared_ptr<ReadVersions> versions_;
    const bool revalidateOnFirstRead_;
    folly::coro::Mutex mutex_;
    std::optional<std::pair<BlobAttr, std::shared_ptr<ReadVersion>>> pinned_;
  };

  // Read [offset, offset + length) of the blob into `data`, transparently crossing data
  // chunks. Returns bytes read — short only at blob end (0 when offset ≥ blob length).
  //
  // `attr` is the caller's generation pin, including its data layout; `layout` (the
  // index layout) is used only for the recheck. Successful reads access data directly.
  // Missing data or a length mismatch triggers one index recheck: a changed or deleted
  // version returns StaleVersion (ESTALE), the same version returns FoundBug (EIO).
  // Recheck errors propagate; this path never switches to another generation.
  // `data` must point into `buffer`'s registered memory (storage client convention): the
  // caller owns IO memory (FUSE leases from its own pool) and data chunks are read
  // straight into it, no internal staging or copy.
  CoTryTask<uint64_t> readBlob(const flat::UserInfo &userInfo,
                               meta::InodeId dirId,
                               const meta::Layout &layout,
                               std::string_view name,
                               const BlobAttr &attr,
                               uint64_t offset,
                               uint8_t *data,
                               uint64_t length,
                               storage::client::IOBuffer *buffer,
                               ReadStat stat = {},
                               std::shared_ptr<ReadVersion> version = {});

  // The streaming put session — defined in client/blobdir/PutSession.h,
  // which callers of beginPut include alongside this header.
  class PutSession;

  // Open a streaming put session. Costs no IO. commit()'s one transient staging lease
  // comes from the directory's stagingPool (constructor); data reads and writes run on
  // caller-provided IOBuffers and never touch the pool. Fails with kInvalidArg when the
  // directory was constructed without a pool.
  //
  // `existingGeneration` is a kReplace hint: the generation the caller last observed
  // under this name, including its immutable length (FUSE passes the open-pinned attr),
  // nullopt when the name was last seen absent or nothing is known. A legacy hint seeds
  // the first CAS and the predecessor's cleanup bound; a format-2 hint is ignored. After a conflict,
  // read the index to obtain the next predecessor's UUID and length together.
  // A stale hint only costs extra round trips, never correctness. A hint is not
  // evidence of a concurrent change: only observations made during commit qualify.
  // For kReplaceIfMatchOrCreate, existingGeneration is required (nonzero UUID) and
  // fixed: replace that generation or create if absent; a different generation fails.
  // Replacements that encounter a format-2 generation return kNotSupported.
  // `enableCommitMarker` is snapshotted for this session (default off). It adds a
  // FailIfExists receipt to the atomic index batch, preventing a committed generation
  // from being republished after response loss and concurrent replacement/deletion.
  // The writer best-effort removes its receipt after confirmed success. Orphan
  // receipts survive generation cleanup and are reclaimed by directory GC.
  // `dataLayout` places this generation's data (putDataLayout(); nullopt or equal to
  // `layout` = the index layout). It must be listed in the directory's dataLayouts, or
  // directory GC cannot reclaim the data; any other layout is recorded in the index.
  CoTryTask<PutSession> beginPut(const flat::UserInfo &userInfo,
                                 meta::InodeId dirId,
                                 const meta::Layout &layout,
                                 std::string_view name,
                                 PutMode mode,
                                 std::optional<BlobAttr> existingGeneration = std::nullopt,
                                 bool enableCommitMarker = false,
                                 std::optional<meta::Layout> dataLayout = std::nullopt);

  // Delete a blob: the guarded removal of the index chunk (conditional on the
  // read generation's etag) is the linearization point — whichever generation the remove
  // hits is exactly the one whose data chunks are then cleaned, best-effort. A format-2
  // record returns kNotSupported before removal. A concurrent
  // rebind of the name (replace or delete+create) re-runs the read → guarded-remove round
  // (kMaxCasAttempts). Returns the generation actually removed, or nullopt if no
  // index was removed. Callers updating a name cache must match this generation:
  // a newer generation may have been published while cleanup was in flight.
  CoTryTask<std::optional<Uuid>> removeBlob(const flat::UserInfo &userInfo,
                                            meta::InodeId dirId,
                                            const meta::Layout &layout,
                                            std::string_view name);

  // Enumerate all blobs of the directory (readdir): index-namespace scans over
  // all layout chains, batched into one listChunks call per paging round so the chains
  // proceed concurrently, names from the ids, lengths from the inline records the list
  // carries and versions from the listed etags — no per-entry IO. Index
  // chunks are always engine-inline, so a listed entry without inlineData is a
  // broken invariant: it is skipped with a DFATAL, never point-read (a malformed etag
  // fails the enumeration). Complete enumeration of stable blobs,
  // no order guarantee. v1 returns the full snapshot — the caller owns pagination to the
  // kernel.
  CoTryTask<std::vector<BlobEntry>> listBlobs(const flat::UserInfo &userInfo,
                                              meta::InodeId dirId,
                                              const meta::Layout &layout);

  // Whether the directory holds at least one blob — the rmdir emptiness probe:
  // one batched listChunks call carrying a limit-1 index-namespace list per chain.
  CoTryTask<bool> containsAnyBlob(const flat::UserInfo &userInfo, meta::InodeId dirId, const meta::Layout &layout);

  /* Prefix sweeps — every logical object under the range, regardless of name. */

  // Remove everything stored under the directory (index/data/receipts). This is the meta
  // GC tombstone sweep; a return of 0 means the directory held no logical
  // objects during this sweep. The index namespace is swept on the index layout's chains,
  // the data namespace on those plus every chain of `dataLayouts` (BlobDirInfo).
  // Runs the backend's logical deletion state machine per object — never a physical prefix
  // drop. `removeBatchSize` is the per-op removal/listing cap; GC passes its
  // remove_chunks_batch_size config.
  CoTryTask<uint64_t> removeDirChunks(const flat::UserInfo &userInfo,
                                      meta::InodeId dirId,
                                      const meta::Layout &layout,
                                      uint32_t removeBatchSize = kRemoveBatchSize,
                                      std::span<const meta::Layout> dataLayouts = {});

  // Remove the data of one generation of `name` under `dirId`. `layout` is the
  // index layout and `dataLayout` the generation's recorded one (BlobAttr::dataLayout).
  // The name locates chunk 0 under the index layout; length must be this UUID's exact
  // length or a safe upper bound.
  // Visit only chains that can hold those chunks. Never call while this generation's
  // index commit is still in flight. The index and commit receipts are not removed.
  CoTryTask<uint64_t> removeGeneration(const flat::UserInfo &userInfo,
                                       meta::InodeId dirId,
                                       const meta::Layout &layout,
                                       const std::optional<meta::Layout> &dataLayout,
                                       std::string_view name,
                                       const Uuid &putUuid,
                                       uint64_t length,
                                       uint32_t removeBatchSize = kRemoveBatchSize);

 private:
  friend struct MutationGuardTestAccess;

  // Constructor defaults; FUSE supplies configured cleanup and listing batch sizes.
  // GC sweeps take the removal batch size explicitly from their caller's config.
  static constexpr uint32_t kRemoveBatchSize = 4;
  static constexpr uint32_t kListBatchSize = 1024;
  // Bound on guarded-delete rounds and a defensive bound on commit retries.
  // Normal replace commits need at most two attempts, independent of contention.
  static constexpr uint32_t kMaxCasAttempts = 8;

  // Operation bodies: public entry points record the final Result, including early
  // errors from these helpers, before sampling success-only size distributions.
  CoTryTask<uint64_t> readBlobImpl(const flat::UserInfo &userInfo,
                                   meta::InodeId dirId,
                                   const meta::Layout &layout,
                                   std::string_view name,
                                   const BlobAttr &attr,
                                   uint64_t offset,
                                   uint8_t *data,
                                   uint64_t length,
                                   storage::client::IOBuffer *buffer,
                                   ReadStat stat,
                                   const std::shared_ptr<ReadVersion> &version);
  CoTryTask<std::vector<BlobEntry>> listBlobsImpl(const flat::UserInfo &userInfo,
                                                  meta::InodeId dirId,
                                                  const meta::Layout &layout);
  CoTryTask<bool> containsAnyBlobImpl(const flat::UserInfo &userInfo, meta::InodeId dirId, const meta::Layout &layout);
  CoTryTask<std::optional<Uuid>> removeBlobImpl(const flat::UserInfo &userInfo,
                                                meta::InodeId dirId,
                                                const meta::Layout &layout,
                                                std::string_view name);

  /* Chunk-granular primitives over the storage client (ids/ranges from the static
     helpers above). */

  // Flush data chunk 0 through the blob backend when it requires direct EC.
  // Index writes exclusively use putIndexRecord / batchMultiUpdate.
  CoTryTask<void> putDataChunk(const flat::UserInfo &userInfo,
                               meta::InodeId dirId,
                               flat::ChainId chainId,
                               const storage::ChunkId &id,
                               uint32_t chunkSize,
                               uint8_t *data,
                               uint32_t length,
                               storage::client::IOBuffer *buffer);

  // Zero-extend data chunks to their exact slice lengths (creating missing ones) —
  // materializes put holes. One truncateChunks call per span: the storage client batches
  // per node and runs them concurrently, so a sparse put costs batch round trips instead
  // of one per chunk. All ops must use data-namespace ids and go through storage_;
  // every op's per-op result is checked.
  CoTryTask<void> extendChunks(const flat::UserInfo &userInfo,
                               meta::InodeId dirId,
                               std::span<storage::client::TruncateChunkOp> ops);

  // One exact-id inline read of the index chunk, decoded; std::nullopt when the blob
  // does not exist.
  CoTryTask<std::optional<BlobAttr>> readIndexRecord(const flat::UserInfo &userInfo,
                                                     flat::ChainId chainId,
                                                     const storage::ChunkId &indexId);

  struct Chunk0Commit {
    storage::ChunkId id;
    uint32_t chunkSize;
    uint32_t length;
    storage::client::IOBuffer buffer;  // chunk 0's payload across index retries: the staging
                                       // lease, or a view of the caller's memory (commitWhole)
  };

  // Encode and write the inline index record (makeIndex) — the caller's commit point (write
  // side of readIndexRecord), always with desiredTag = putUuid. `expectedTag` selects the
  // conditional arm: empty = FailIfExists, non-empty = CAS on that generation.
  // Both replacement modes permit creation after a concurrent delete (TagMatchOrCreate).
  // The record is op-inline. [optional receipt, optional data 0, index] commits
  // atomically. Failed conditions retain their errors; successful siblings become
  // AbortedByBatch. nullopt = committed, including receipt AlreadyExists even if
  // the index also rejected. A present ETag = pure index rejection and must be nonempty.
  // Independent errors use the outer Result and must not trigger another index attempt.
  CoTryTask<std::optional<storage::ETag>> putIndexRecord(const flat::UserInfo &userInfo,
                                                         meta::InodeId dirId,
                                                         flat::ChainId chainId,
                                                         const storage::ChunkId &indexId,
                                                         const Uuid &putUuid,
                                                         uint64_t blobLength,
                                                         uint64_t mtimeUs,
                                                         const std::optional<meta::Layout> &dataLayout,
                                                         const storage::ETag &expectedTag,
                                                         Chunk0Commit *chunk0,
                                                         std::optional<storage::ChunkId> commitMarker);

  // Best-effort removal of one named generation's data chunks: failures are swallowed —
  // logged with dirId/name/putUuid, counted (blob_dir.cleanup_failed) and left to the scrub
  // set-diff. Callers own the safety rules, as with removeGeneration.
  CoTask<void> cleanupGeneration(const flat::UserInfo &userInfo,
                                 meta::InodeId dirId,
                                 const meta::Layout &layout,
                                 const std::optional<meta::Layout> &dataLayout,
                                 std::string_view name,
                                 const Uuid &putUuid,
                                 uint64_t length);

  // Point removal of an index chunk through the raw CR update interface; the
  // required `expectedTag` makes it conditional — the
  // guarded delete of the index (fails with isETagMismatch() when the object was rebound
  // to another generation in between). Returns whether an object was removed (false =
  // it no longer existed, which remove treats as success).
  CoTryTask<bool> removeIndexRecord(const flat::UserInfo &userInfo,
                                    meta::InodeId dirId,
                                    flat::ChainId chainId,
                                    const storage::ChunkId &id,
                                    const storage::ETag &expectedTag);

  // Same id range removed on every given chain (ranges are chain independent): one
  // batched removeChunks call per round covering every chain that still reports more
  // objects, until all chains drain. With the blob backend, raw index ranges use
  // listChunks + batchMultiUpdate to share the update concurrency budget.
  // Optional counter enables whole-directory round metrics; generation cleanup omits it.
  CoTryTask<uint64_t> removeRangeOnChains(const flat::UserInfo &userInfo,
                                          meta::InodeId dirId,
                                          std::vector<flat::ChainId> chains,
                                          std::pair<storage::ChunkId, storage::ChunkId> range,
                                          uint32_t batchSize,
                                          uint64_t *dirRounds = nullptr);

  Result<flat::ChainId> resolveChain(const flat::ChainRef &ref) const;
  // Distinct physical chains of `layout` and every layout in `more`.
  Result<std::vector<flat::ChainId>> allChains(const meta::Layout &layout,
                                               std::span<const meta::Layout> more = {}) const;
  Result<std::vector<flat::ChainId>> generationChains(const meta::Layout &layout,
                                                      const std::optional<meta::Layout> &dataLayout,
                                                      std::string_view name,
                                                      const Uuid &putUuid,
                                                      uint64_t length) const;

  // The one entry point per namespace's addressing: chunk id + chain (indexChain /
  // dataChain), the chain ref resolved via the current routing info.
  Result<std::pair<flat::ChainId, storage::ChunkId>> resolveIndex(meta::InodeId dirId,
                                                                  const meta::Layout &layout,
                                                                  std::string_view name) const;
  Result<std::pair<flat::ChainId, storage::ChunkId>> resolveData(meta::InodeId dirId,
                                                                 const meta::Layout &layout,
                                                                 const std::optional<meta::Layout> &dataLayout,
                                                                 std::string_view name,
                                                                 const Uuid &putUuid,
                                                                 uint32_t index) const;

  // Whether chunk 0 may join the index batch. A full chunk destined for direct EC
  // must first go through the blob backend; its index then commits alone.
  bool combinedCommitEligible(uint32_t chunk0Length, uint32_t chunkSize) const;

  // The client serving an id or range: the index namespace (0x04 first byte) goes to
  // indexStorage_, everything else to storage_ (class comment). Reads and range
  // sweeps route through this; data writes and extensions use storage_ directly.
  StorageClient &storageFor(const storage::ChunkId &id) const;

  // Raw updates bypass the blob client's flag injection, including fused data writes.
  storage::UpdateFlags rawUpdateFlags() const {
    return blobStorage_ ? storage::UpdateFlags::FromBlobClient : storage::UpdateFlags{};
  }

  // Default batch size for deletion, replacement and abort generation cleanup.
  std::atomic<uint32_t> removeBatchSize_;
  std::atomic<uint32_t> listBatchSize_;
  std::shared_ptr<StorageClient> storage_;
  // Funds the put path's per-commit staging lease (constructor comment); may be null for
  // read/GC-only users.
  std::shared_ptr<net::RDMABufPool> stagingPool_;
  // Raw CR client for index reads, atomic updates and range sweeps. Owned by storage_.
  storage::client::StorageClientImpl *indexStorage_;
  // storage_ downcast to the blob backend when that is what was wired; drives the
  // index-namespace rerouting and combinedCommitEligible's direct-EC carve-out.
  storage::client::blob::StorageClientBlobImpl *blobStorage_{nullptr};
};

}  // namespace hf3fs::blobdir
