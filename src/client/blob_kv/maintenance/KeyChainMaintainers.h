#pragma once

#include <algorithm>
#include <optional>
#include <span>
#include <vector>

#include "client/blob_kv/Metrics.h"
#include "client/blob_kv/TableScan.h"
#include "client/blob_kv/maintenance/MaintenanceLoop.h"

namespace hf3fs::blob_kv::maintenance {

// The loops whose round lists a range of every key chain: Pending collection, Candidate checks and reclamation, and
// Compaction.

// A round of Pending, Candidate, Reclaim or Compaction over a table: its Pending or Candidate range on every key chain,
// listed in steps with one cursor per key chain. Also remembers whether the last finished round listed nothing, for
// skipIdleTable and pendingRoundInterval.
class KeyChainRound {
 public:
  explicit KeyChainRound(size_t keyChains)
      : cursors_(keyChains) {}

  std::span<ChainScanCursor> cursors() { return cursors_; }
  bool complete() const { return scanComplete(cursors_); }
  bool hasChainToList() const {
    return std::any_of(cursors_.begin(), cursors_.end(), [](const auto &cursor) { return cursor.ready(); });
  }

  // At every step: the first one starts the round.
  void start() {
    if (!startedAt_) startedAt_ = SteadyClock::now();
  }
  void addListed(uint64_t records) { listed_ += records; }
  uint64_t listed() const { return listed_; }
  // The round is complete: the next one starts from the beginning.
  void finish() {
    std::fill(cursors_.begin(), cursors_.end(), ChainScanCursor{});
    if (startedAt_ && !listed_)
      lastEmpty_ = EmptyRound{.startedAt = *startedAt_, .completedAt = SteadyClock::now()};
    else
      lastEmpty_.reset();
    startedAt_.reset();
    listed_ = 0;
  }

  bool lastRoundEmpty() const { return lastEmpty_.has_value(); }
  // When the round under way started; nullopt between rounds.
  std::optional<SteadyClock::time_point> startedAt() const { return startedAt_; }
  // Whether a Candidate, Reclaim or Compaction step should run: some cursor is ready, and the table is not skipped as
  // idle (skipIdleTable; only between rounds: a started round finishes).
  bool shouldRunStep(const ServiceConfig &config, const TableActivity &activity, Uuid table) const {
    const bool idle =
        !startedAt_ && skipIdleTable(config, lastEmpty_, activity.lastActivity(table), SteadyClock::now());
    return !idle && hasChainToList();
  }

 private:
  std::vector<ChainScanCursor> cursors_;
  std::optional<SteadyClock::time_point> startedAt_;
  uint64_t listed_ = 0;
  std::optional<EmptyRound> lastEmpty_;
};

// A maintainer whose step is one pass on its KeyChainRound's cursors. The round is finished once every key chain is
// listed.
class KeyChainMaintainer : public TableMaintainer {
 public:
  KeyChainMaintainer(const MaintainerDeps &deps, size_t keyChains)
      : TableMaintainer(deps),
        round_(keyChains) {}

  CoTryTask<RoundProgress> runStep(const MaintainedTable &table,
                                   const ServiceConfig &config,
                                   const TableScanOptions &scan) final {
    round_.start();
    auto layout = tableLayout(table);
    CO_RETURN_ON_ERROR(layout);
    auto listed = co_await runRoundPass(table, config, *layout, scan);
    CO_RETURN_ON_ERROR(listed);
    round_.addListed(*listed);
    if (!round_.complete()) co_return RoundProgress::kInProgress;
    finishRound(table, config);
    round_.finish();
    co_return RoundProgress::kFinished;
  }

 protected:
  // One pass on the round's cursors. Returns how many records it listed.
  virtual CoTryTask<uint64_t> runRoundPass(const MaintainedTable &table,
                                           const ServiceConfig &config,
                                           const TableConfig &layout,
                                           const TableScanOptions &scan) = 0;
  // The round is finished: report its totals.
  virtual void finishRound(const MaintainedTable &, const ServiceConfig &) {}

  // What a Pending, Candidate or Reclaim pass shares.
  CandidatePassOptions candidatePassOptions(CandidatePassOptions::Mode mode,
                                            const ServiceConfig &config,
                                            const TableScanOptions &scan) const {
    const auto &client = deps_.runtime.config();
    return CandidatePassOptions{.mode = mode,
                                .scan = scan,
                                .pendingMinAge = 1_s * client.pending_timeout_s(),
                                .checkInterval = 1_s * client.gc_scan_interval_s(),
                                .compactUtilizationThreshold = config.compact_utilization_percent() / 100.0,
                                .removeUnpublished = config.reclaim(),
                                .settleUnclosedAfter = config.pending().settle_unclosed_after()};
  }

  KeyChainRound round_;
};

// Pending collection: consumes a table's Pendings into Candidates. Runs on every table, including one whose mode is
// not known yet, and is the service's activity detector: listing a Pending marks the table (notePending), which the
// other loops' idle skipping and Stats scheduling read. A table whose last round listed none waits longer
// (pendingRoundInterval).
class PendingCollector final : public KeyChainMaintainer {
 public:
  using KeyChainMaintainer::KeyChainMaintainer;

  Duration roundInterval(const ServiceConfig &config) const override {
    return pendingRoundInterval(config.pending(), round_.lastRoundEmpty());
  }

  bool shouldRunStep(const MaintainedTable &, const ServiceConfig &) const override { return round_.hasChainToList(); }

 private:
  CoTryTask<uint64_t> runRoundPass(const MaintainedTable &table,
                                   const ServiceConfig &config,
                                   const TableConfig &layout,
                                   const TableScanOptions &scan) override {
    const auto options = candidatePassOptions(CandidatePassOptions::Mode::kCollect, config, scan);
    auto result = co_await runPass(table, layout, options, round_.cursors());
    CO_RETURN_ON_ERROR(result);
    if (result->scanned) deps_.activity.notePending(table.record.id);
    backlog_ += result->pendingBacklog;
    co_return result->scanned;
  }

  void finishRound(const MaintainedTable &table, const ServiceConfig &) override {
    recordPendingBacklog(table.record.id, backlog_);
    backlog_ = {};
  }

  PendingBacklog backlog_;  // Of the current round, reported when it finishes.
};

// Candidate checks (MaintenanceLoop::kCandidate) or due reclamation (kReclaim) of a table's Candidates. With reclaim
// on and a single Candidate slot, the Candidate loop checks and reclaims in one pass and the Reclaim loop is disabled
// (ServiceConfig::candidateReclaimConcurrency). A table counted by the stats journal is only reclaimed, and only its
// full bitmaps.
class CandidateMaintainer final : public KeyChainMaintainer {
 public:
  CandidateMaintainer(const MaintainerDeps &deps, size_t keyChains, MaintenanceLoop loop)
      : KeyChainMaintainer(deps, keyChains),
        loop_(loop) {}

  Duration roundInterval(const ServiceConfig &config) const override { return loopSchedule(config, loop_).interval; }

  bool shouldRunStep(const MaintainedTable &table, const ServiceConfig &config) const override {
    if (table.mode == TableMode::kUnknown) return false;
    // A single Candidate slot reclaims in this loop; a journaled table has nothing else to do here.
    const bool reclaimsHere = config.reclaim() && !config.candidateReclaimConcurrency();
    if (loop_ == MaintenanceLoop::kCandidate && table.mode == TableMode::kJournaled && !reclaimsHere) return false;
    // Between rounds, skip a table whose previous round deferred every Candidate under the same rule.
    if (!round_.startedAt() && shouldSkipDeferredTable(table, config)) return false;
    return round_.shouldRunStep(config, deps_.activity, table.record.id);
  }

 private:
  // CandidatePassOptions fields that `inspectionDueUs` depends on. A deferred round's wait is invalidated if a config
  // reload or table mode switch changes any of them.
  struct DueRule {
    CandidatePassOptions::Mode mode;
    CandidatePassOptions::Selection selection;
    Duration checkInterval;
    Duration reclaimGrace;

    bool operator==(const DueRule &) const = default;
  };
  static DueRule dueRule(const CandidatePassOptions &options) {
    return DueRule{.mode = options.mode,
                   .selection = options.selection,
                   .checkInterval = options.checkInterval,
                   .reclaimGrace = options.reclaimGrace};
  }

  bool shouldSkipDeferredTable(const MaintainedTable &table, const ServiceConfig &config) const {
    if (!lastDeferredRound_) return false;
    const DueRule currentRule = dueRule(passOptions(table, config, TableScanOptions{}));
    if (lastDeferredRound_->rule != currentRule) return false;
    const auto nowUs = static_cast<uint64_t>(UtcTime::now().toMicroseconds());
    return skipUntilDue(config,
                        lastDeferredRound_->round,
                        deps_.activity.lastCandidatesWritten(table.record.id),
                        SteadyClock::now(),
                        nowUs);
  }

  CandidatePassOptions passOptions(const MaintainedTable &table,
                                   const ServiceConfig &config,
                                   const TableScanOptions &scan) const {
    using Options = CandidatePassOptions;
    TableScanOptions candidateScan = scan;
    candidateScan.pagesPerChain = config.candidate().pages_per_chain();
    if (table.mode == TableMode::kJournaled || loop_ == MaintenanceLoop::kReclaim) {
      // Journaled tables only reclaim full bitmaps; kReclaim sweeps use the same options as FastReclaim.
      return reclaimPassOptions(table.mode, candidateScan);
    }
    auto options = candidatePassOptions(Options::Mode::kCheck, config, candidateScan);
    if (config.reclaim()) {
      if (config.candidateReclaimConcurrency()) {
        options.selection = Options::Selection::kNeedsObservation;
      } else {
        options.mode = Options::Mode::kReclaim;  // A single slot keeps the combined pass.
      }
    }
    return options;
  }

  CoTryTask<uint64_t> runRoundPass(const MaintainedTable &table,
                                   const ServiceConfig &config,
                                   const TableConfig &layout,
                                   const TableScanOptions &scan) override {
    const CandidatePassOptions options = passOptions(table, config, scan);
    auto result = co_await runPass(table, layout, options, round_.cursors());
    CO_RETURN_ON_ERROR(result);
    passName_ = options.workName();
    // If a hot reload changes `DueRule` mid-round, the round's `nextDueUs` was not computed under a single rule.
    const DueRule rule = dueRule(options);
    if (!roundRule_) roundRule_ = rule;
    if (*roundRule_ != rule) ruleChangedMidRound_ = true;
    totals_ += *result;
    co_return result->scanned;
  }

  void finishRound(const MaintainedTable &table, const ServiceConfig &) override {
    recordReclaimBacklog(table.record.id, passName_, totals_);
    lastDeferredRound_.reset();
    // Empty tables (scanned == 0) are governed by KeyChainRound::lastEmpty_ and skipIdleTable instead.
    const bool allDeferred = totals_.scanned > 0 && totals_.deferred == totals_.scanned && !totals_.skipped;
    if (allDeferred && roundRule_ && !ruleChangedMidRound_ && round_.startedAt()) {
      lastDeferredRound_ = DeferredRoundState{
          .round = {.startedAt = *round_.startedAt(), .completedAt = SteadyClock::now(), .dueUs = totals_.nextDueUs},
          .rule = *roundRule_};
      const auto nowUs = static_cast<uint64_t>(UtcTime::now().toMicroseconds());
      const std::string nextDue = totals_.nextDueUs
                                      ? fmt::format("{}s", (std::max(*totals_.nextDueUs, nowUs) - nowUs) / 1'000'000)
                                      : std::string("on_write");
      XLOGF(INFO,
            "Candidate table={} work={} deferred={} none due; next_due={}",
            table.record.name,
            passName_,
            totals_.deferred,
            nextDue);
    }
    totals_ = {};
    roundRule_.reset();
    ruleChangedMidRound_ = false;
  }

  struct DeferredRoundState {
    DeferredRound round;
    DueRule rule;
  };

  const MaintenanceLoop loop_;        // kCandidate or kReclaim.
  CandidatePassResult totals_;        // Accumulated across steps of the current round.
  std::string_view passName_;         // Metric/log work name of the current round.
  std::optional<DueRule> roundRule_;  // Rule of the current round's first step.
  bool ruleChangedMidRound_ = false;  // True if a later step in the same round ran under a different DueRule.
  std::optional<DeferredRoundState> lastDeferredRound_;
};

// Compaction of a table's sparse Chunks, listed from its Candidates. Reclaims empty sources itself only when no
// Candidate loop does (ServiceConfig::reclaimInCompaction). The pass that lists the last key chain flushes the packing
// tail; a tail left then failed to flush (an issue already), and like any other error it waits compaction.interval
// and the next round starts with it.
class Compactor final : public KeyChainMaintainer {
 public:
  using KeyChainMaintainer::KeyChainMaintainer;

  Duration roundInterval(const ServiceConfig &config) const override { return config.compaction().interval(); }

  bool shouldRunStep(const MaintainedTable &table, const ServiceConfig &config) const override {
    if (table.mode == TableMode::kUnknown) {
      return false;
    }
    if (!tail_.empty()) {
      return true;
    }
    if (!round_.startedAt() && lastNoProgress_ && lastNoProgress_->rule == compactionRule(table, config) &&
        skipIdleTable(config,
                      lastNoProgress_->round,
                      deps_.activity.lastActivity(table.record.id),
                      SteadyClock::now())) {
      return false;
    }
    return round_.shouldRunStep(config, deps_.activity, table.record.id);
  }

 private:
  struct CompactionRule {
    uint32_t compactUtilizationPercent = 0;
    bool reclaimInCompaction = false;
    TableMode mode = TableMode::kUnknown;

    bool operator==(const CompactionRule &) const = default;
  };
  static CompactionRule compactionRule(const MaintainedTable &table, const ServiceConfig &config) {
    return CompactionRule{.compactUtilizationPercent = config.compact_utilization_percent(),
                          .reclaimInCompaction = config.reclaimInCompaction(),
                          .mode = table.mode};
  }

  CoTryTask<uint64_t> runRoundPass(const MaintainedTable &table,
                                   const ServiceConfig &config,
                                   const TableConfig &layout,
                                   const TableScanOptions &scan) override {
    const bool journaled = table.mode == TableMode::kJournaled;
    const CompactionRule rule = compactionRule(table, config);
    if (!roundRule_) {
      roundRule_ = rule;
    } else if (*roundRule_ != rule) {
      roundMadeProgress_ = true;  // Mid-round rule change: do not mark the round idle under a single rule.
    }
    CompactionOptions options{.scan = scan,
                              .sourceUtilizationThreshold = config.compact_utilization_percent() / 100.0,
                              .windowBytes = config.compaction().window_bytes(),
                              .reclaim = config.reclaimInCompaction(),
                              // A journaled table's chunks are deleted on evidence alone: full bitmaps only.
                              .reclaimFullyRetiredOnly = journaled,
                              .tailSources = tail_};
    // Entries of an old enough source that nobody references would keep its bitmap from filling: retire them too,
    // from the same age as settling an unclosed Allocation.
    if (journaled) {
      options.retireUnreferencedAfter =
          std::max(1_s * deps_.runtime.config().pending_timeout_s(), config.pending().settle_unclosed_after());
    }
    auto result = co_await runPass(table, layout, options, round_.cursors());
    CO_RETURN_ON_ERROR(result);
    tail_ = std::move(result->tailSources);
    if (result->keysMoved > 0 || result->blobsRemoved > 0 || result->entriesRetired > 0 || result->errors > 0) {
      roundMadeProgress_ = true;
    }
    XLOGF_IF(INFO,
             result->scanned || result->errors || result->keysMoved || result->blobsRemoved,
             "Compaction table={} scanned={} selected={} moved={} bytes={} chunks={} conflicts={} errors={} "
             "blobs_removed={} entries_retired={}",
             table.record.name,
             result->scanned,
             result->selected,
             result->keysMoved,
             result->bytesMoved,
             result->chunksWritten,
             result->conflicts,
             result->errors,
             result->blobsRemoved,
             result->entriesRetired);
    co_return result->scanned;
  }

  void finishRound(const MaintainedTable &table, const ServiceConfig &config) override {
    lastNoProgress_.reset();
    // Empty tables (round_.listed() == 0) are governed by KeyChainRound::lastEmpty_ and skipIdleTable instead.
    // When reclaimInCompaction is true, grace-deferred Candidates become due by time alone, so do not skip.
    const CompactionRule rule = compactionRule(table, config);
    if (round_.listed() > 0 && !roundMadeProgress_ && !config.reclaimInCompaction() && roundRule_ == rule &&
        round_.startedAt()) {
      lastNoProgress_ = NoProgressRound{
          .round = {.startedAt = *round_.startedAt(), .completedAt = SteadyClock::now()},
          .rule = rule,
      };
      XLOGF(INFO,
            "Compaction table={} scanned={} no progress; skipping until activity",
            table.record.name,
            round_.listed());
    }
    roundMadeProgress_ = false;
    roundRule_.reset();
  }

  struct NoProgressRound {
    EmptyRound round;
    CompactionRule rule;
  };

  std::vector<ChunkId> tail_;  // Sources of the unfinished packing window, re-read by the next step or round.
  bool roundMadeProgress_ = false;
  std::optional<CompactionRule> roundRule_;
  std::optional<NoProgressRound> lastNoProgress_;
};

}  // namespace hf3fs::blob_kv::maintenance
