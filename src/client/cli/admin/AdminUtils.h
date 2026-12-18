#pragma once

#include <algorithm>
#include <chrono>
#include <folly/experimental/coro/Sleep.h>
#include <iostream>
#include <optional>
#include <vector>

#include "client/mgmtd/RoutingInfo.h"
#include "common/utils/Coroutine.h"
#include "common/utils/Result.h"
#include "common/utils/Size.h"
#include "common/utils/StringUtils.h"
#include "fbs/mgmtd/RoutingInfo.h"

namespace hf3fs::client::cli {

struct AdminEnv;

// The id ranges the EC worker draws recovery ("backup") target/chain ids from, as configured by
// server.service.ec_resync.{min,max}_resync_{target,chain}_id. Both ranges are half-open: [min, max).
// Fetched from the EC_WORKER config stored in mgmtd, rendered the way an EC worker would render it.
// Verifying candidates against these ranges guards cleanup commands against operating on a real EC
// data target/chain because of a mistyped id.
struct EcResyncIdRanges {
  uint64_t minTargetId = 0;
  uint64_t maxTargetId = 0;
  uint64_t minChainId = 0;
  uint64_t maxChainId = 0;
};

CoTryTask<EcResyncIdRanges> fetchEcResyncIdRanges(AdminEnv &env, const std::shared_ptr<RoutingInfo> &ri);

enum class Confirm { kYes, kNo, kQuit };

// Ask the user to confirm a destructive operation: y = proceed, n = skip, q = stop the whole run.
inline Confirm askConfirm(const String &prompt) {
  while (true) {
    std::cout << prompt << " [y/n/q] " << std::flush;
    String line;
    if (!std::getline(std::cin, line)) {
      return Confirm::kQuit;  // EOF: stop instead of assuming consent
    }
    if (line == "y" || line == "Y" || line == "yes") return Confirm::kYes;
    if (line == "n" || line == "N" || line == "no") return Confirm::kNo;
    if (line == "q" || line == "Q" || line == "quit") return Confirm::kQuit;
    std::cout << "please answer y(es), n(o) or q(uit)\n";
  }
}

// Format the targets of a chain as "targetId:STATE:usedSize" joined by ", ". `annotate(targetInfo)` may return
// an extra per-target suffix (e.g. "(backup)").
template <typename AnnotateFn>
inline String formatTargetStates(const std::shared_ptr<RoutingInfo> &ri,
                                 const flat::ChainInfo &ci,
                                 AnnotateFn &&annotate) {
  std::vector<String> states;
  for (const auto &t : ci.targets) {
    const auto ti = ri->getTarget(t.targetId);
    states.push_back(fmt::format("{}:{}:{}{}",
                                 t.targetId.toUnderType(),
                                 ti ? toStringView(ti->publicState) : std::string_view("UNKNOWN"),
                                 Size::around(ti ? ti->usedSize : 0),
                                 annotate(ti)));
  }
  return fmt::format("{}", fmt::join(states, ", "));
}

inline String formatTargetStates(const std::shared_ptr<RoutingInfo> &ri, const flat::ChainInfo &ci) {
  return formatTargetStates(ri, ci, [](const auto &) { return ""; });
}

// Poll `check` (a coroutine returning Result<bool>) until it reports true, fails, or the deadline passes.
// On timeout returns kTimeout with `timeoutMsg` plus the elapsed budget. The poll interval defaults to a fifth of
// the budget (at least 3s).
template <typename Fn>
inline CoTryTask<void> pollUntil(Fn check,
                                 String timeoutMsg,
                                 std::chrono::seconds timeout = std::chrono::seconds(30),
                                 std::optional<std::chrono::seconds> interval = std::nullopt) {
  const std::chrono::seconds pollInterval = interval.value_or(std::max(std::chrono::seconds(3), timeout / 5));
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (std::chrono::steady_clock::now() < deadline) {
    auto res = co_await check();
    CO_RETURN_ON_ERROR(res);
    if (*res) {
      co_return Void{};
    }
    co_await folly::coro::sleep(pollInterval);
  }
  co_return makeError(StorageClientCode::kTimeout, fmt::format("{} within {} s", timeoutMsg, timeout.count()));
}

// Whether the chain belongs to the EC chain table of any CR-EC mapping.
inline Result<bool> isEcChain(const std::shared_ptr<RoutingInfo> &ri, flat::ChainId chainId) {
  for (const auto &[_, mapping] : ri->raw()->crEcMappings) {
    const auto *table = ri->raw()->getChainTable(mapping.ecChainTableId, mapping.ecChainTableVersion);
    if (table == nullptr) {
      return makeError(StorageClientCode::kRoutingError,
                       fmt::format("chain table {}@{} in CrEcMapping, but not found",
                                   mapping.ecChainTableId.toUnderType(),
                                   mapping.ecChainTableVersion.toUnderType()));
    }
    if (std::find(table->chains.begin(), table->chains.end(), chainId) != table->chains.end()) {
      return true;
    }
  }
  return false;
}

}  // namespace hf3fs::client::cli
