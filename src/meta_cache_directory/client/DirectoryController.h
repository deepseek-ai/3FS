#pragma once
#include <atomic>
#include <map>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "common/utils/ConfigBase.h"
#include "meta_cache_directory/client/ControlView.h"
#include "meta_cache_directory/client/Directory.h"

namespace hf3fs::meta_cache_directory::client {

// Meta Server side failure detection and retirement helper. Observes the
// control records through the ControlView refresh snapshot (no extra FDB
// reads per round); only control transitions open their own transactions.
// Only continuous periodic RPC probe failures can initiate retirement; business
// errors do not influence this decision. Once a shard is
// observed in BYPASS the permits are refreshed at once; writers then see the
// BYPASS permit on their next attempt.
class DirectoryController final {
 public:
  struct Config : ConfigBase<Config> {
    // Control round period (jittered by up to 25%).
    CONFIG_HOT_UPDATED_ITEM(poll_interval, 100_ms, [](Duration v) { return v > 0_ns; });
    // Liveness probe period per shard.
    CONFIG_HOT_UPDATED_ITEM(probe_interval, 500_ms, [](Duration v) { return v > 0_ns; });
    // Retire after probes have failed continuously for this long, measured
    // from the first failed response. Success resets the timer. This starts
    // DRAIN; the safety wait before BYPASS is separate from this timeout.
    CONFIG_HOT_UPDATED_ITEM(retire_after_probe_failure, 10_s, [](Duration v) { return v > 0_ns; });
    // Backoff (plus up to 100% jitter) after a failed control transition.
    CONFIG_HOT_UPDATED_ITEM(retry_backoff, 100_ms, [](Duration v) { return v > 0_ns; });
  };
  static const Config kDefaultConfig;

  // `config` must outlive this object.
  DirectoryController(ControlStore &store,
                      Directory &directory,
                      ControlView &view,
                      const Config &config = kDefaultConfig);
  ~DirectoryController();
  bool start(CPUExecutorGroup &executor);
  CoTask<void> stop();
  CoTryTask<void> pollOnce();

 private:
  struct State {
    ShardDescriptor descriptor;
    std::optional<BootTime> failedSince;
    BootTime nextProbe{}, retryAt{};
    bool submitted = false;
    std::optional<ControlStore::Deactivation> deactivation;
  };
  // One shard whose probe is due in the serialized pollOnce round.
  struct DueProbe {
    uint32_t shard = 0;
    ShardDescriptor descriptor;
  };
  // One per-shard control I/O step. `deactivate` confirms an observed DRAIN
  // or completes its elapsed safety wait; otherwise submit a DRAIN.
  struct Transition {
    uint32_t shard = 0;
    ShardDescriptor descriptor;
    bool deactivate = false;
  };
  // A round advances every shard to its next I/O point (prepare), batches all
  // due probes into one RPC per server (applyProbes), then runs the rare
  // per-shard control transactions. A successful probe RPC is the liveness
  // signal; the RDMA path is not probed.
  void prepare(uint32_t shard, std::vector<DueProbe> &probes, std::vector<Transition> &transitions);
  void applyProbes(const std::vector<DueProbe> &probes,
                   const Result<std::vector<Result<Void>>> &rpc,
                   std::vector<Transition> &transitions);
  CoTryTask<bool> runTransition(const Transition &transition);
  void backoff(uint32_t shard);
  ControlStore &store_;
  Directory &directory_;
  ControlView &view_;
  const Config &config_;
  // Structural changes are serialized by pollOnce; parallel I/O steps only
  // advance their own shard's continuation and return results to the round.
  std::map<uint32_t, State> states_;
  // A shard reached BYPASS this round: refresh permits before the round ends so
  // blocked writers re-route without waiting for the periodic refresh.
  bool refreshPending_ = false;
  std::atomic_flag polling_ = ATOMIC_FLAG_INIT;
  std::unique_ptr<BackgroundRunner> runner_;
};

}  // namespace hf3fs::meta_cache_directory::client
