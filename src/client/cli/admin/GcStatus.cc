#include "GcStatus.h"

#include <folly/Conv.h>

#include "AdminEnv.h"
#include "client/cli/common/Dispatcher.h"
#include "client/cli/common/Utils.h"
#include "common/utils/StringUtils.h"
#include "fbs/gc_worker/SerdeService.h"

namespace hf3fs::client::cli {
namespace {

using GcWorkerBase = gc_worker::GcWorkerSerde<>;

auto getParser() {
  argparse::ArgumentParser parser("gc-status");
  parser.add_argument("-n", "--node-id").scan<'u', uint32_t>().required().help("NodeId of the GC worker to query");
  parser.add_argument("-c", "--chain-id")
      .scan<'u', uint32_t>()
      .nargs(argparse::nargs_pattern::any)
      .help("Optional: only show status for these chain IDs");
  return parser;
}

/// Returns a formatted UTC time string, or "N/A" if the time is zero.
std::string fmtTime(UtcTime t) { return t.toMicroseconds() ? t.YmdHMS() : "N/A"; }

/// Returns a human-readable string for GcChainState.
std::string fmtState(gc_worker::GcChainState state) {
  switch (state) {
    case gc_worker::GcChainState::IDLE:
      return "IDLE";
    case gc_worker::GcChainState::LISTING:
      return "LISTING";
    case gc_worker::GcChainState::MERGING:
      return "MERGING";
    case gc_worker::GcChainState::EVICTING:
      return "EVICTING";
    default:
      return fmt::format("UNKNOWN({})", static_cast<int>(state));
  }
}

/// Returns a formatted duration string from milliseconds, or "N/A" if zero.
std::string fmtDurationMs(int64_t ms) { return ms == 0 ? "N/A" : fmt::format("{}ms", ms); }

CoTryTask<Dispatcher::OutputTable> handleGcStatus(IEnv &ienv,
                                                  const argparse::ArgumentParser &parser,
                                                  const Dispatcher::Args &args) {
  auto &env = dynamic_cast<AdminEnv &>(ienv);
  ENSURE_USAGE(args.empty());
  Dispatcher::OutputTable table;

  auto nodeId = flat::NodeId{parser.get<uint32_t>("-n")};

  // Collect optional chain ID filter.
  robin_hood::unordered_set<flat::ChainId> chainFilter;
  auto chainIds = parser.present<std::vector<uint32_t>>("-c");
  if (chainIds) {
    for (auto id : *chainIds) {
      chainFilter.insert(flat::ChainId(id));
    }
  }

  // Build getDiskStatus request (empty nodeIds = all disks).
  gc_worker::GetDiskStatusReq req;

  // Resolve GC worker address via routing info.
  auto routingInfo = env.mgmtdClientGetter()->getRoutingInfo();
  auto node = routingInfo->getNode(nodeId);
  if (!node) {
    co_return makeError(MgmtdCode::kNodeNotFound, fmt::format("node {} not found", nodeId));
  }
  auto addrs = node->extractAddresses("GcWorkerSerde");
  if (addrs.empty()) {
    co_return makeError(StatusCode::kInvalidArg, fmt::format("node {} has no GcWorkerSerde service addresses", nodeId));
  }

  // Call getDiskStatus RPC and extract per-chain summaries from all disks.
  for (auto addr : addrs) {
    auto ctx = env.clientGetter()->serdeCtx(addr);
    auto rsp = co_await GcWorkerBase::getDiskStatus(ctx, req, nullptr, nullptr);
    if (rsp.hasError()) {
      table.push_back({"Error", fmt::format("{}: {}", addr.toString(), rsp.error().describe())});
      continue;
    }

    table.push_back({"ChainId",
                     "State",
                     "ScanStart",
                     "TotalBlobs",
                     "TotalSize",
                     "CapacityLimit",
                     "ListDuration",
                     "MergeDuration",
                     "LastGcStart",
                     "GcDuration",
                     "EvictedBlobs",
                     "EvictedSize",
                     "SkippedBlobs",
                     "Boost",
                     "LastGcTime",
                     "LastError",
                     "LastErrorTime"});

    // Flatten chain summaries across all disks, applying the optional filter.
    for (const auto &disk : rsp->disks) {
      for (const auto &s : disk.chains) {
        if (!chainFilter.empty() && !chainFilter.count(s.chainId)) {
          continue;
        }
        table.push_back({
            fmt::format("{}", s.chainId.toUnderType()),
            fmtState(s.state),
            fmtTime(s.scanStartTime),
            fmt::format("{}", s.totalBlobs),
            fmt::format("{}", s.totalSize),
            fmt::format("{}", s.capacityLimit),
            fmtDurationMs(s.lastListDurationMs),
            fmtDurationMs(s.lastMergeDurationMs),
            fmtTime(s.lastGcStartTime),
            fmtDurationMs(s.lastGcDurationMs),
            fmt::format("{}", s.evictedBlobs),
            fmt::format("{}", s.evictedSize),
            fmt::format("{}", s.skippedBlobs),
            s.deleteBoostActive ? fmt::format("batch={},concurrency={},ratio_cap={:.2f},limit={}",
                                              s.deleteBoostBatchSize,
                                              s.deleteBoostConcurrency,
                                              s.deleteBoostMaxBatchRatio,
                                              s.deleteBoostEvictSizeLimit)
                                : std::string{"N/A"},
            fmtTime(s.lastGcTime),
            s.lastError.empty() ? "N/A" : std::string{s.lastError},
            fmtTime(s.lastErrorTime),
        });
      }
    }
    break;  // Success on first address.
  }

  co_return table;
}

}  // namespace

CoTryTask<void> registerGcStatusHandler(Dispatcher &dispatcher) {
  co_return co_await dispatcher.registerHandler(getParser, handleGcStatus);
}

}  // namespace hf3fs::client::cli
