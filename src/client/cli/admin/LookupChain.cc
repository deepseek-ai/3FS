#include "LookupChain.h"

#include <algorithm>
#include <fmt/format.h>
#include <set>
#include <vector>

#include "AdminEnv.h"
#include "client/cli/common/Dispatcher.h"
#include "client/cli/common/Utils.h"

namespace hf3fs::client::cli {
namespace {

auto getParser() {
  argparse::ArgumentParser parser("lookup-chain");
  parser.add_argument("chain_id").scan<'u', uint32_t>().help("The chain ID to look up");
  return parser;
}

CoTryTask<Dispatcher::OutputTable> handleLookupChain(IEnv &ienv,
                                                     const argparse::ArgumentParser &parser,
                                                     const Dispatcher::Args &args) {
  auto &env = dynamic_cast<AdminEnv &>(ienv);
  ENSURE_USAGE(args.empty());
  Dispatcher::OutputTable table;

  auto chainId = flat::ChainId(parser.get<uint32_t>("chain_id"));

  CO_RETURN_ON_ERROR(co_await env.mgmtdClientGetter()->refreshRoutingInfo(/*force=*/true));
  auto routingInfo = env.mgmtdClientGetter()->getRoutingInfo();
  const auto &ri = *routingInfo->raw();

  // 1. Print chain info if it exists in routing info.
  const auto *chainInfo = ri.getChain(chainId);
  if (chainInfo) {
    table.push_back({"=== Chain Info ==="});
    table.push_back({"ChainId", "ChainVersion", "NumTargets", "Status", "Targets"});

    Dispatcher::OutputRow row;
    row.push_back(std::to_string(chainId.toUnderType()));
    row.push_back(std::to_string(chainInfo->chainVersion.toUnderType()));
    row.push_back(std::to_string(chainInfo->targets.size()));

    // Compute status.
    size_t serving = 0, syncing = 0;
    for (const auto &t : chainInfo->targets) {
      const auto &ti = ri.targets.at(t.targetId);
      using PS = flat::PublicTargetState;
      if (ti.publicState == PS::SERVING) ++serving;
      if (ti.publicState == PS::SYNCING) ++syncing;
    }
    if (syncing > 0) {
      row.push_back("SYNCING");
    } else if (serving == chainInfo->targets.size()) {
      row.push_back("SERVING");
    } else if (serving == 0) {
      row.push_back("UNAVAILABLE");
    } else {
      row.push_back(fmt::format("SERVING({}/{})", serving, chainInfo->targets.size()));
    }

    // Targets.
    std::string targetsStr;
    for (size_t i = 0; i < chainInfo->targets.size(); ++i) {
      if (i > 0) targetsStr += " ";
      const auto &t = chainInfo->targets[i];
      const auto &ti = ri.targets.at(t.targetId);
      targetsStr += fmt::format("{}({}-{})",
                                t.targetId.toUnderType(),
                                magic_enum::enum_name(ti.publicState),
                                magic_enum::enum_name(ti.localState));
    }
    row.push_back(targetsStr);
    table.push_back(std::move(row));
  } else {
    table.push_back({fmt::format("Chain {} not found in routing info (may still appear in chain tables)", chainId)});
  }

  table.push_back({""});

  // 2. Find all chain tables containing this chain.
  struct ChainTableEntry {
    uint32_t ctId;
    uint32_t ctVersion;
    size_t numChains;
    std::string type;
    std::string desc;
  };

  // Build CR/EC chain table ID sets from ec_mappings.
  std::set<uint32_t> crCtIds, ecCtIds;
  for (const auto &[_, m] : ri.crEcMappings) {
    crCtIds.insert(m.crChainTableId.toUnderType());
    ecCtIds.insert(m.ecChainTableId.toUnderType());
  }

  std::vector<ChainTableEntry> containingTables;
  for (const auto &[ctid, versionMap] : ri.chainTables) {
    // Get the latest version (version 0 means latest).
    const auto *ct = ri.getChainTable(ctid);
    if (!ct) continue;
    bool found = false;
    for (const auto &cid : ct->chains) {
      if (cid == chainId) {
        found = true;
        break;
      }
    }
    if (!found) continue;

    auto ctIdVal = ctid.toUnderType();
    bool isCr = crCtIds.count(ctIdVal) > 0;
    bool isEc = ecCtIds.count(ctIdVal) > 0;
    std::string type;
    if (isCr && isEc) {
      type = "!!CONFIG_ERROR(CR+EC)!!";
    } else if (isCr) {
      type = "CR";
    } else if (isEc) {
      type = "EC";
    } else {
      type = "-";
    }

    containingTables.push_back({ctIdVal, ct->chainTableVersion.toUnderType(), ct->chains.size(), type, ct->desc});
  }

  std::sort(containingTables.begin(), containingTables.end(), [](const auto &a, const auto &b) {
    return a.ctId < b.ctId;
  });

  table.push_back({"=== Chain Tables ==="});
  if (containingTables.empty()) {
    table.push_back({"(not found in any chain table)"});
  } else {
    table.push_back({"ChainTableId", "Version", "NumChains", "Type", "Description"});
    for (const auto &e : containingTables) {
      table.push_back(
          {std::to_string(e.ctId), std::to_string(e.ctVersion), std::to_string(e.numChains), e.type, e.desc});
    }
  }

  table.push_back({""});

  // 3. Find related CR-EC mappings.
  //    A chain is related if the chain table it belongs to is either
  //    the CR table or EC table of a mapping.
  std::set<uint32_t> containingCtIds;
  for (const auto &e : containingTables) containingCtIds.insert(e.ctId);

  struct RelatedMapping {
    uint32_t mappingId;
    const flat::CrEcMappingInfo *mapping;
    std::string chainRole;  // "CR" or "EC" or "!!CONFIG_ERROR!!"
  };

  std::vector<RelatedMapping> relatedMappings;
  for (const auto &[mid, m] : ri.crEcMappings) {
    bool isCrSide = containingCtIds.count(m.crChainTableId.toUnderType()) > 0;
    bool isEcSide = containingCtIds.count(m.ecChainTableId.toUnderType()) > 0;
    if (!isCrSide && !isEcSide) continue;

    std::string role;
    if (isCrSide && isEcSide) {
      role = "!!CONFIG_ERROR(CR+EC)!!";
    } else if (isCrSide) {
      role = "CR";
    } else {
      role = "EC";
    }
    relatedMappings.push_back({mid.toUnderType(), &m, role});
  }
  std::sort(relatedMappings.begin(), relatedMappings.end(), [](const auto &a, const auto &b) {
    return a.mappingId < b.mappingId;
  });

  table.push_back({"=== CR-EC Mappings ==="});
  if (relatedMappings.empty()) {
    table.push_back({"(not part of any CR-EC mapping)"});
  } else {
    for (const auto &rm : relatedMappings) {
      const auto *m = rm.mapping;
      table.push_back({fmt::format("--- Mapping {} (chain {} is on {} side) ---",
                                   rm.mappingId,
                                   chainId.toUnderType(),
                                   rm.chainRole)});
      table.push_back({"MappingId", "CrChainTable", "EcChainTable", "CrGroupSize", "Encoding"});
      table.push_back({std::to_string(rm.mappingId),
                       fmt::format("{} @ v{}", m->crChainTableId, m->crChainTableVersion),
                       fmt::format("{} @ v{}", m->ecChainTableId, m->ecChainTableVersion),
                       std::to_string(m->crGroupSize),
                       fmt::format("{}+{}", m->encodingArgs.dataFragments, m->encodingArgs.parityFragments)});

      // Resolve chains from both CR and EC chain tables.
      const auto *crCt = ri.getChainTable(m->crChainTableId);
      const auto *ecCt = ri.getChainTable(m->ecChainTableId);

      if (!crCt || !ecCt) {
        table.push_back({"(cannot resolve chain tables)"});
        continue;
      }

      uint32_t groupSize = std::max(m->crGroupSize, 1u);
      size_t numGroups = (crCt->chains.size() + groupSize - 1) / groupSize;
      size_t ecPerGroup = numGroups > 0 ? ecCt->chains.size() / numGroups : ecCt->chains.size();

      // Find which group the target chain belongs to.
      std::optional<size_t> highlightGroup;
      for (size_t i = 0; i < crCt->chains.size(); ++i) {
        if (crCt->chains[i] == chainId) {
          highlightGroup = i / groupSize;
          break;
        }
      }
      if (!highlightGroup && ecPerGroup > 0) {
        for (size_t i = 0; i < ecCt->chains.size(); ++i) {
          if (ecCt->chains[i] == chainId) {
            highlightGroup = i / ecPerGroup;
            break;
          }
        }
      }

      if (!highlightGroup) {
        table.push_back({""});
        table.push_back({"(chain not found in CR or EC chain table of this mapping)"});
      } else {
        size_t g = *highlightGroup;
        size_t crStart = g * groupSize;
        size_t crEnd = std::min((g + 1) * static_cast<size_t>(groupSize), crCt->chains.size());
        size_t ecStart = g * ecPerGroup;
        size_t ecEnd = std::min((g + 1) * ecPerGroup, ecCt->chains.size());

        table.push_back({""});
        table.push_back(
            {fmt::format("Group {} (of {} groups, {} CR/group, {} EC/group):", g, numGroups, groupSize, ecPerGroup)});

        table.push_back({""});
        table.push_back({"CR Chains:"});
        for (size_t i = crStart; i < crEnd; ++i) {
          auto cid = crCt->chains[i].toUnderType();
          if (crCt->chains[i] == chainId) {
            table.push_back({fmt::format("  [{}]  <--", cid)});
          } else {
            table.push_back({fmt::format("  {}", cid)});
          }
        }

        table.push_back({""});
        table.push_back({"EC Chains:"});
        for (size_t i = ecStart; i < ecEnd; ++i) {
          auto cid = ecCt->chains[i].toUnderType();
          if (ecCt->chains[i] == chainId) {
            table.push_back({fmt::format("  [{}]  <--", cid)});
          } else {
            table.push_back({fmt::format("  {}", cid)});
          }
        }
      }
      table.push_back({""});
    }
  }

  co_return table;
}

}  // namespace

CoTryTask<void> registerLookupChainHandler(Dispatcher &dispatcher) {
  co_return co_await dispatcher.registerHandler(getParser, handleLookupChain);
}
}  // namespace hf3fs::client::cli
