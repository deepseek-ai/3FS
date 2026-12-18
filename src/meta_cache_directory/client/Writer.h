#pragma once

#include <mutex>
#include <optional>
#include <vector>

#include "common/utils/ConfigBase.h"
#include "fdb/FDBTransaction.h"
#include "meta_cache_directory/client/ControlView.h"
#include "meta_cache_directory/client/Directory.h"

namespace hf3fs::meta_cache_directory {

using kv::CommitOutcome;

namespace client {

// Registers each transaction before its business commit. Known outcomes send
// finish once in the foreground. Unknown outcomes and failed finishes are
// recovered by the server using the CommitFence fixed before begin.
// There is no background finish, retry queue or client-side fence recovery.
// Directory, ControlView and Config must outlive stop().
class Writer {
 public:
  struct Config : ConfigBase<Config> {
    // Named after FDB MAX_WRITE_TRANSACTION_LIFE_VERSIONS: the version distance
    // from an attempt's fixed read version to its maximum possible commit
    // version, used as a Version commit fence. 0 uses a random Token fence.
    // Enable only when the deployed FDB implementation and knobs guarantee
    // this bound for every protected write; this is not a wall-clock timeout.
    CONFIG_HOT_UPDATED_ITEM(max_write_transaction_life_versions, uint64_t{0});
    // DANGEROUS. Drops the read conflicts every write declares on the shards'
    // lifecycle fences and on the commit fence token, so BYPASS writes add
    // nothing to the business transaction. Those fences are what stop a later
    // activation from serving stale reads against unregistered writes still in
    // flight, so operators must guarantee no shard leaves BYPASS while any
    // writer may commit with this on. A write whose permit is not BYPASS is
    // fatal; holders of a ControlView should also install
    // ControlView::requireBypassWhen with this config, which catches a serving
    // shard at refresh time even when nothing writes to it.
    CONFIG_HOT_UPDATED_ITEM(unsafe_skip_bypass_write_fences, false);
    // Queue settings supported by the previous released Writer are ignored.
    CONFIG_DEPRECATED(batch_size, interval, max_age, max_pending, stop_timeout);
  };
  static const Config kDefaultConfig;

  // Owns this transaction's registrations and permits. An unfinished Attempt
  // is conservatively left to server recovery; destruction never sends RPCs.
  class Attempt {
   public:
    Attempt() = default;
    Attempt(Attempt &&other) noexcept { *this = std::move(other); }
    Attempt &operator=(Attempt &&other) noexcept;
    ~Attempt();
    bool permitsValid() const;
    // Every touched shard must register with an ACTIVE directory advertising
    // the equal-version finish rule. Legacy descriptors and BYPASS forbid direct
    // mutation-value caching even when the business commit succeeds. So does
    // WRITE_ONLY: an unregistered BYPASS writer may still commit at the version
    // of the activation that follows, the shard's floor, which validation
    // accepts. A permit that was ACTIVE at prepare puts this commit above it.
    bool allowsCommitValueCache() const;

   private:
    friend class Writer;
    Writer *writer_ = nullptr;
    std::vector<Completion> completions_;
    std::vector<Permit> permits_;
  };

  Writer(Directory &directory, ControlView &view, const Config &config = kDefaultConfig);
  ~Writer();
  // Ready after construction. Refuses new attempts and waits for accepted
  // commits and their foreground finish before dependencies can be destroyed.
  CoTask<void> stop();

  // Whether prepare() currently needs the transaction's read version: only
  // while the fences are declared (see unsafe_skip_bypass_write_fences).
  bool needsReadVersion() const { return !config_.unsafe_skip_bypass_write_fences(); }
  CoTryTask<Attempt> prepare(kv::IReadWriteTransaction &transaction, std::span<const Dependency> dependencies);
  // Finish errors never replace the business commit's outcome.
  CoTask<CommitOutcome> complete(Attempt attempt,
                                 kv::IReadWriteTransaction &transaction,
                                 const Result<Void> &committed);
  CoTask<void> abandon(Attempt attempt);

 private:
  CoTryTask<void> prepareImpl(kv::IReadWriteTransaction &transaction,
                              std::span<const Dependency> dependencies,
                              Attempt &attempt);
  void release(Attempt &attempt);
  CoTask<void> finish(Attempt &attempt);
  CoTask<void> stopImpl();

  Directory &directory_;
  ControlView &view_;
  const Config &config_;
  const Uuid clientId_ = Uuid::random();
  uint64_t nextAttempt_ = 0;
  std::mutex mutex_;
  size_t activeCommits_ = 0;
  bool accepting_ = true;
};

}  // namespace client
}  // namespace hf3fs::meta_cache_directory
