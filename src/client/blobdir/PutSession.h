#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include "client/blobdir/BlobDirectory.h"

namespace hf3fs::blobdir {

// Streaming put: writes may arrive at arbitrary offsets and in any order.
// Data is placed by the session's data layout (beginPut; the index layout by default).
// Chunks >= 1 are merge-written straight from the caller's registered buffer as data
// arrives (each call's chunk segments in one concurrent batch) — the session holds no
// RDMA staging. Chunk 0 never leaves write(): it coalesces in a plain-memory session
// buffer (≤ chunkSize) and is written by commit() together with the index record — in
// one atomic same-chain batch when chunk 0 shares the index chain (the index layout,
// dataChain) and the client supports it (the single-RTT put path for single-chunk blobs),
// as a separate data write before the index write otherwise. Unwritten
// holes read back as zeros (POSIX sparse semantics): the chunk 0 buffer is zero-initialized
// and commit() zero-extends every other data chunk to its exact slice length (also
// materializing hole-only chunks), so a reader can never see a chunk shorter than the
// index promises. commitWhole (a whole blob in one registered buffer) skips the session
// buffer: chunk 0 joins the index batch as a view of the caller's buffer, or, when it
// cannot, is written with the other chunks. The commit point is the
// index write, ordered after (or batched with) all data chunks.
//
// Failure rules: a definite failure (data write error, index rejected)
// cleans up this generation's data chunks; an uncertain index outcome leaves the scene
// untouched for the scrub set-diff — abort() after such a commit is a no-op. The session
// must not outlive the BlobDirectory. Sessions are opened by BlobDirectory::beginPut.
//
// Thread safety: NONE — the session keeps unguarded state, and calls (read/write,
// and especially read/write against commit/abort) must be externally serialized with
// at most one call in flight at any moment. "Writes at arbitrary offsets and in any
// order" above is about offsets, not concurrency. FUSE provides the serialization with
// its per-open mutex plus the finalizing latch (fuse BlobDir.h).
class BlobDirectory::PutSession : public folly::MoveOnly {
 public:
  struct Published {
    // CAS predecessor; it may already be deleted when TagMatchOrCreate creates.
    // nullopt when the successful attempt used the pure creation arm.
    std::optional<BlobAttr> displaced;
  };
  struct Superseded {
    Uuid observedBefore;  // observed present during this commit, then gone
    Uuid observedAfter;   // later existing generation, not necessarily still current
  };
  using CommitResult = std::variant<Published, Superseded>;

  // Write [offset, offset + size) of the blob; any offset, any order, rewrites of
  // not-yet-committed bytes included. Segments of one call always target distinct
  // chunks and go out as one concurrent batch. `data` must point into `buffer`'s
  // registered memory (storage client convention).
  CoTryTask<void> write(uint64_t offset, uint8_t *data, size_t size, storage::client::IOBuffer *buffer);

  // Read this uncommitted generation, including buffered chunk 0 and sparse holes.
  // Does not publish or seal the session. Closed sessions reject reads; after a
  // successful publication use readBlob with this session's UUID and size instead.
  CoTryTask<uint64_t> read(uint64_t offset, uint8_t *data, uint64_t length, storage::client::IOBuffer *buffer);

  // Runs after the data phase completes (holes materialized, chunk 0 staged/flushed),
  // immediately before the first index write attempt. An error refuses the commit as a
  // definite pre-index failure: the index was never attempted, this generation's data is
  // cleaned up and the error surfaces to the caller (layer 1). FUSE re-verifies
  // directory liveness and the put deadline here — the data phase can stall long enough
  // (hole materialization, staging-pool wait) for a directory checked alive at commit
  // entry to be rmdir'd and GC'd meanwhile, and an index must never land in a reclaimed
  // directory's namespace.
  using PreIndexCheck = std::function<CoTryTask<void>()>;

  // The commit point: at most one commit per session; not retryable through the
  // session — on error the put failed (uncertain outcomes are reported as such by their
  // status code and the scene is preserved). Published carries the physical CAS's
  // predecessor (nullopt for a pure creation attempt). kReplace may instead complete as
  // Superseded after observing an existing generation change DURING this commit:
  // our put can be ordered immediately before that concurrent replacement/deletion.
  // This seals and cleans our generation without publishing it again. Callers must
  // not publish our UUID or invent a displaced-generation tombstone in that case.
  // With markers enabled, receipt AlreadyExists also returns Published: success
  // confirms publication, not that the name still refers to this generation.
  CoTryTask<CommitResult> commit(PreIndexCheck preIndexCheck = {});

  // write(0, data, size, buffer) + commit() on a fresh session, without any copy: chunk 0
  // joins the commit straight from `buffer` instead of the session buffer and a staging
  // lease, or, when it cannot join the index batch (another chain, or the blob backend's
  // direct-EC carve-out), is written with the other chunks. The caller keeps
  // [data, data + size) valid and unchanged until this returns.
  CoTryTask<CommitResult> commitWhole(uint8_t *data,
                                      size_t size,
                                      storage::client::IOBuffer *buffer,
                                      PreIndexCheck preIndexCheck = {});

  // Abandon an uncommitted session: best-effort removal of this generation's data
  // chunks, and free the local chunk-0 buffer. Terminal sessions have already
  // freed it; data is never removed (especially after an uncertain commit).
  CoTryTask<void> abort();

  // Max end offset written so far == the blob length at commit.
  uint64_t size() const { return length_; }
  PutMode mode() const { return mode_; }

  // Allocated generation identity; Superseded success need never publish this UUID.
  const Uuid &putUuid() const { return putUuid_; }

  // This generation's attributes, including the persisted mtime once published.
  BlobAttr attr() const {
    return BlobAttr{length_, putUuid_, publishedMtime_, dataLayout_, 0, publishedMtime_ != UtcTime{}};
  }

 private:
  friend class BlobDirectory;
  friend struct PutSessionTestAccess;

  PutSession(BlobDirectory &dir,
             flat::UserInfo userInfo,
             meta::InodeId dirId,
             meta::Layout layout,
             std::string name,
             PutMode mode,
             std::optional<BlobAttr> existingGeneration,
             bool enableCommitMarker,
             std::optional<meta::Layout> dataLayout);

  // Public entry points record the final Result; these helpers own the write/commit
  // control flow, including cleanup before returning an error.
  // deferChunk0 = false writes chunk 0 like any other chunk (commitWhole only).
  CoTryTask<void> writeImpl(uint64_t offset,
                            uint8_t *data,
                            size_t size,
                            storage::client::IOBuffer *buffer,
                            bool deferChunk0 = true);
  // chunk0View: commitWhole's chunk 0, in the caller's registered memory.
  CoTryTask<CommitResult> commitImpl(PreIndexCheck preIndexCheck, std::optional<storage::client::IOBuffer> chunk0View);
  CoTryTask<CommitResult> commitWholeImpl(uint8_t *data,
                                          size_t size,
                                          storage::client::IOBuffer *buffer,
                                          PreIndexCheck preIndexCheck);
  // Records a commit or commitWhole.
  CoTryTask<CommitResult> recordCommit(CoTryTask<CommitResult> commit);

  const meta::Layout &dataLayout() const { return dataLayout_ ? *dataLayout_ : layout_; }

  Result<std::pair<flat::ChainId, storage::ChunkId>> resolveData(uint32_t index) const {
    return dir_->resolveData(dirId_, layout_, dataLayout_, name_, putUuid_, index);
  }

  // Pre-commit data phase: zero-extend every data chunk >= 1 to its exact slice length.
  // Chunk 0 is not touched — it commits with the index. Any failure here is definite —
  // cleanup is safe.
  CoTryTask<void> completeDataChunks();

  /* commit() is split by phase; the pieces run in this order, each sealing the session
     in the right terminal state before returning an error. */

  // The data phase: complete chunks >= 1 (completeDataChunks), lease a staging buffer
  // from the pool and stage chunk 0 in it, and — when the commit cannot fuse it with the
  // index (the blob backend's direct-EC carve-out for a full chunk 0, or a non-fusable
  // client) — write it out here, exactly once: the index retry loop then never touches
  // data again, so a replace losing the CAS never re-puts chunk 0 (which on the blob
  // backend would demote the direct-EC write to a CR overwrite), and the lease is
  // already back in the pool while the loop runs. Failures are definite (the index was
  // never attempted): the session is closed and cleaned before the error returns.
  // A chunk 0 larger than one staging buffer is written here too, in buffer-sized merge
  // writes through the lease, so the pool's buffer size never bounds the chunkSize.
  // `chunk0View` replaces the staging lease (commitWhole). Returns the staged chunk only
  // when it must join the index batch; nullopt means an empty blob or a chunk 0 already
  // written (here, or by commitWhole's data batch).
  CoTryTask<std::optional<Chunk0Commit>> commitDataPhase(std::optional<storage::client::IOBuffer> chunk0View);

  // The commit point: the conditional index write (fused with chunk 0 when
  // present) and its conflict handling. Success seals the session; commit() then
  // cleans the physically displaced generation or our own superseded generation.
  // On error the session is sealed in the right terminal state: definite
  // rejections are cleaned, an uncertain outcome leaves the scene untouched.
  CoTryTask<CommitResult> commitIndex(std::optional<Chunk0Commit> &chunk0);

  // Run the index CAS loop; seal uncertain outcomes to prevent caller cleanup.
  CoTryTask<CommitResult> commitIndexWithRetry(std::optional<Chunk0Commit> &chunk0);

  // Best-effort marker removal after confirmed success; failures are only logged.
  CoTask<void> cleanupCommitMarker(flat::ChainId chainId, const storage::ChunkId &markerId);

  // Terminal sessions cannot read/write the head buffer. Release its allocation
  // immediately, independently of storage cleanup or the open handle's lifetime.
  void seal();

  // The definite-failure path: close the session and best-effort remove this
  // generation's data chunks (skipped when nothing was ever written). Only legal while
  // the index definitely did not land — never after an uncertain commit.
  CoTask<void> closeAndCleanup();

  BlobDirectory *dir_;
  flat::UserInfo userInfo_;
  meta::InodeId dirId_;
  meta::Layout layout_;                     // the index layout
  std::optional<meta::Layout> dataLayout_;  // recorded in the index; nullopt = layout_
  std::string name_;                        // owned across writes/commit/abort, including after session moves
  PutMode mode_;
  Uuid putUuid_ = Uuid::random();
  UtcTime publishedMtime_{};
  // The caller's kReplace hint (beginPut): the generation last observed under this name,
  // nullopt = last seen absent / unknown. Seeds only the first commit attempt's CAS arm;
  // conflicted attempts re-read the index to bind the next CAS token to its length.
  // For kReplaceIfMatchOrCreate this is required and fixed; conflicts never retry.
  std::optional<BlobAttr> existingGeneration_;
  bool enableCommitMarker_;

  // closed_ covers every terminal outcome (committed, failed, aborted, uncertain
  // commit): they differ only in what already happened, never in what the session
  // still allows — nothing.
  bool closed_ = false;
  // Max end offset written so far == the blob length at commit (what size() reports).
  uint64_t length_ = 0;
  // Chunk 0 coalescing buffer, plain (unregistered) memory grown to the written extent
  // (≤ chunkSize; value-initialized growth keeps unwritten holes zero). Every write()
  // to chunk 0 lands here (commitWhole bypasses it); commit() resizes it to the final
  // slice length (zero-filling any tail hole) and writes it as one whole-chunk put
  // alongside the index.
  std::vector<uint8_t> chunk0Buf_;
  std::map<uint32_t, uint32_t> dataEnds_;  // directly written chunk index → max written end
};

}  // namespace hf3fs::blobdir
