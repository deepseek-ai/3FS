#pragma once

#include <functional>

#include "client/blob_kv/CandidateMaintenance.h"
#include "common/utils/Duration.h"

namespace hf3fs::blob_kv::maintenance {

struct CompactionOptions {
  // Where a pass finds the chunks it works on, and how far it goes with them. Every mode reads each chunk's Footer and
  // the current KeyRecords of its keys to tell which entries are still referenced.
  //
  // The HDD modes list every Blob of the table (cursors over ChunkStore::allVersionChains), so they also find chunks
  // that never got a Candidate, and only chunks at least minChunkAge old. They never delete a Blob themselves:
  // deletion stays with Candidate reclamation of full bitmaps. Only kCandidates and kHddReconcile run regularly; the
  // other two are one-off CLI repairs, kept for now and candidates for removal once every table counts by the stats
  // journal.
  enum class Source {
    // The service's Compaction loop and the CLI default: chunks registered as Candidates; the sparse ones (below
    // sourceUtilizationThreshold) have their live values relocated.
    kCandidates,
    // CLI --scan_hdd: relocate like kCandidates, from every HDD Blob. Equivalent to kHddInventory followed by a
    // Candidate pass, one round sooner.
    kHddRelocate,
    // CLI --scan_hdd --inventory_only: register sparse and unreferenced chunks as Candidates, without reading values,
    // relocating keys or setting bitmap bits; Candidate checks then decide on reclamation. A subset of kHddReconcile.
    kHddInventory,
    // Leak sweeps of journaled tables, and CLI --retire_unreferenced (one-off reconciliation of a table upgraded to the
    // journal, or after lost RemoveRefs): kHddInventory, and also retire, in the same observation CAS, the entries
    // whose key has no KeyRecord, a tombstone, or a KeyRecord pointing elsewhere. Retiring trusts age instead of a
    // fence: safe only for chunks older than every publication that could still land (minChunkAge); see the
    // maintenance README.
    kHddReconcile,
  };

  // timeoutUs covers the entire scan; each source read/output publication also obeys ClientConfig::max_timeout_us.
  TableScanOptions scan;
  Source source = Source::kCandidates;
  // Candidate scans only: also retire, the same way, the unreferenced entries of every source whose Footer time (its
  // writer's batch clock) is at least this old, while relocating its live entries. Unset checks no source. For tables
  // whose sources wait for a full bitmap (reclaim=false): an entry nobody references and nothing will send a RemoveRef
  // for would keep the bitmap short. Safe from the same age as settling an unclosed Allocation.
  std::optional<Duration> retireUnreferencedAfter{};
  // Both live payload / payload capacity and live Footer bytes / Footer budget must be below this ratio (0, 1].
  // A Footer-limited pack is not sparse merely because its values are tiny.
  // This is a source-selection threshold, not a target fill ratio for output chunks.
  double sourceUtilizationThreshold = 0.5;
  // HDD scans only: minimum physical metadata age at call start; zero includes newly written chunks.
  Duration minChunkAge = 20_min;
  // Shared packing window target in bytes, including values, keys and serialized KeyRecords.
  // Workers publish full windows concurrently; not a process-memory cap. Must hold at least one physical chunk.
  uint64_t windowBytes = 64 * 1024 * 1024;
  // Maximum sources admitted for relocation across all workers in this call; 0 means unlimited.
  uint64_t maxSourceChunks = 0;
  // Wait after a complete zero-reference observation before reclamation; minimum 10 minutes.
  Duration reclaimGrace = kCandidateReclaimGrace;
  // Allow physical deletion on the Candidate path after reader grace and a fresh reference check.
  bool reclaim = false;
  // With reclaim: delete only sources whose bitmap is full, never on a zero observation. For tables counted by the
  // journal, whose chunks are deleted on evidence alone.
  bool reclaimFullyRetiredOnly = false;
  // Service only: populate `CompactionResult::reclaimHints` for in-process FastReclaim. CLI leaves this false so
  // whole-table scans never accumulate unconsumed hints.
  bool collectReclaimHints = false;
  // Borrowed Candidate IDs returned by the previous step; re-read their current references and values.
  // Candidate scans only. Keep the input alive until this call completes.
  std::span<const ChunkId> tailSources;

  // TEST ONLY: callbacks must outlive the pass and support concurrent invocation.
  // Observe publication-slot entry/exit, and suspend/fail after HDD write before KeyRecord CAS.
  std::function<void(bool)> TEST_publicationActive;
  std::function<CoTryTask<void>()> TEST_beforeKeyPublish;
  // Invoked while holding one source-read slot, before any source IO.
  std::function<CoTryTask<void>()> TEST_beforeSourceRead;

  bool scansHdd() const { return source != Source::kCandidates; }
  bool inventoryOnly() const { return source == Source::kHddInventory || source == Source::kHddReconcile; }
  Result<Void> validate(const TableConfig &config, size_t cursorCount, size_t chainCount) const;
};

struct CompactionResult {
  uint64_t scanned = 0;
  uint64_t selected = 0;
  uint64_t chunksWritten = 0;
  uint64_t keysMoved = 0;
  uint64_t bytesMoved = 0;
  uint64_t conflicts = 0;
  uint64_t skipped = 0;
  uint64_t errors = 0;
  uint64_t blobsRemoved = 0;
  uint64_t candidatesRemoved = 0;
  uint64_t candidatesUpdated = 0;
  uint64_t entriesRetired = 0;  // Reconciliation and old sources: unreferenced entries whose bits were newly set.
  uint64_t movedRetired = 0;    // Moved entries whose bits were newly set in their sources' Candidates.
  uint64_t movedFallback = 0;   // Moved entries left to RemoveRef hints: their source could not be updated directly.
  uint64_t entriesChecked = 0;  // Reconciliation: Footer entries whose references were checked.
  // Blobs reclaimed and moved entries retired in sources; always empty in run()'s result: Client::compactTable adds it
  // to its statsDelta argument.
  TableStatsDelta statsDelta{};
  std::vector<ChunkId> tailSources;  // Only IDs cross steps, never old ETags or value buffers.
  // Candidates that became fullyRetired or zeroObserved during this pass (waiting out reader grace in ReclaimQueue).
  std::vector<ReclaimCandidateHint> reclaimHints;

  CompactionResult &operator+=(const CompactionResult &other) {
    scanned += other.scanned;
    selected += other.selected;
    chunksWritten += other.chunksWritten;
    keysMoved += other.keysMoved;
    bytesMoved += other.bytesMoved;
    conflicts += other.conflicts;
    skipped += other.skipped;
    errors += other.errors;
    blobsRemoved += other.blobsRemoved;
    candidatesRemoved += other.candidatesRemoved;
    candidatesUpdated += other.candidatesUpdated;
    entriesRetired += other.entriesRetired;
    movedRetired += other.movedRetired;
    movedFallback += other.movedFallback;
    entriesChecked += other.entriesChecked;
    statsDelta += other.statsDelta;
    tailSources.insert(tailSources.end(), other.tailSources.begin(), other.tailSources.end());
    reclaimHints.insert(reclaimHints.end(), other.reclaimHints.begin(), other.reclaimHints.end());
    return *this;
  }
};

}  // namespace hf3fs::blob_kv::maintenance
