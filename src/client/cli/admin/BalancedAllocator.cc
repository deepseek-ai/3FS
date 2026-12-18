#include "client/cli/admin/BalancedAllocator.h"

#include <cstddef>
#include <cstdint>
#include <folly/Conv.h>
#include <folly/ScopeGuard.h>
#include <folly/container/Enumerate.h>
#include <folly/dynamic.h>
#include <folly/json.h>
#include <map>
#include <memory>
#include <string>

#include "AdminEnv.h"
#include "client/cli/common/Dispatcher.h"
#include "client/cli/common/Utils.h"
#include "common/utils/Result.h"
#include "fbs/mgmtd/MgmtdTypes.h"
#include "fmt/core.h"
#include "meta/components/BalancedChainAllocator.h"

namespace hf3fs::client::cli {

namespace {

auto getParser() {
  argparse::ArgumentParser parser("balanced-allocator");
  parser.add_argument("-c", "--config");
  parser.add_argument("--files").scan<'u', uint32_t>().default_value(1000u);
  return parser;
}

CoTryTask<Dispatcher::OutputTable> handleChainAllocator(IEnv &ienv,
                                                        const argparse::ArgumentParser &parser,
                                                        const Dispatcher::Args &args) {
  auto &env = dynamic_cast<AdminEnv &>(ienv);
  ENSURE_USAGE(args.empty());

  Dispatcher::OutputTable table;
  auto config = parser.get<std::string>("--config");
  auto files = parser.get<uint32_t>("--files");

  auto storage = env.storageClientGetter();
  auto mgmtd = env.mgmtdClientGetter();
  if (!storage || !mgmtd) {
    co_return makeError(StorageClientCode::kInitFailed);
  }

  auto cfg = hf3fs::meta::server::BalancedChainAllocator::Config{};
  CO_RETURN_ON_ERROR(cfg.atomicallyUpdate(Path(config), false));

  auto allocator = hf3fs::meta::server::BalancedChainAllocator(mgmtd, storage, cfg);
  co_await allocator.update(true);

  if (!files) {
    co_return table;
  }

  auto routing = mgmtd->getRoutingInfo();

  for (const auto &entry : hf3fs::meta::server::BalancedChainAllocator::buildEntries(cfg)) {
    std::map<size_t, size_t> bucketCnts;
    size_t crossBuckets = 0;
    std::map<flat::ChainId, size_t> chainCnts;

    fmt::println("");
    fmt::println(
        "==================== entry {}: allocate {} files, table {}, bucket {}, stripe {} ====================",
        entry.display(),
        files,
        entry.tableId,
        entry.bucketSize,
        entry.stripeSize);

    for (uint32_t idx = 0; idx < files; idx++) {
      auto layout = meta::Layout::newEmpty(entry.tableId, 512 << 10, entry.stripeSize);
      CO_RETURN_ON_ERROR(co_await allocator.allocateChainsForLayout(layout));
      CO_RETURN_ON_ERROR(layout.valid(false));
      CO_RETURN_ON_ERROR(co_await allocator.checkLayoutValid(layout));

      auto range = std::get<meta::Layout::ChainRange>(layout.chains);
      auto bucketId = (range.baseIndex - 1) / entry.bucketSize;
      bucketCnts[bucketId]++;
      auto crossBucket = ((range.baseIndex - 1 + entry.stripeSize - 1) / entry.bucketSize) != bucketId;
      if (crossBucket) {
        crossBuckets++;
      }

      for (auto index : layout.getChainIndexList()) {
        auto ref = flat::ChainRef(layout.tableId, layout.tableVersion, index);
        auto id = routing->raw()->getChainId(ref);
        chainCnts[*id]++;
      }
    }

    fmt::println("cross bucket = {}", crossBuckets);
    for (auto &[bucketId, cnt] : bucketCnts) {
      fmt::println("bucket {} = {} files", bucketId, cnt);
    }
    size_t min = 0, max = 0;
    bool hasAllocated = false;
    std::vector<flat::ChainId> zeroChains;
    auto chainTable = routing->raw()->getChainTable(entry.tableId);
    if (chainTable) {
      for (const auto &cid : chainTable->chains) {
        auto it = chainCnts.find(cid);
        if (it == chainCnts.end()) {
          zeroChains.push_back(cid);
        } else {
          if (!hasAllocated) {
            min = max = it->second;
            hasAllocated = true;
          } else {
            min = std::min(it->second, min);
            max = std::max(it->second, max);
          }
        }
      }
    }
    if (!zeroChains.empty()) {
      fmt::println("zero chains ({}):", zeroChains.size());
      for (auto cid : zeroChains) {
        fmt::println("  chain {} = 0", cid);
      }
    }
    fmt::println("min chain {}, max chain {}", min, max);
  }

  co_return table;
}

}  // namespace

CoTryTask<void> registerBalancedAllocatorHandler(Dispatcher &dispatcher) {
  co_return co_await dispatcher.registerHandler(getParser, handleChainAllocator);
}

}  // namespace hf3fs::client::cli