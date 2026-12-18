#include "CheckEcMapping.h"

#include <folly/Conv.h>
#include <fstream>
#include <map>
#include <set>
#include <tuple>

#include "AdminEnv.h"
#include "client/cli/common/Dispatcher.h"
#include "client/cli/common/Utils.h"
#include "common/utils/RapidCsv.h"

namespace hf3fs::client::cli {
namespace {

// Read chain IDs from a CSV file (format: header "ChainId", one ID per row).
Result<std::vector<flat::ChainId>> readChainTableCsv(const std::string &path) {
  rapidcsv::Document doc(path);
  auto cols = doc.GetColumnNames();
  if (cols.size() != 1 || cols[0] != "ChainId") {
    return makeError(StatusCode::kInvalidFormat,
                     fmt::format("{}: expected single column 'ChainId', got '{}'", path, fmt::join(cols, ",")));
  }
  if (doc.GetRowCount() == 0) {
    return makeError(StatusCode::kInvalidFormat, fmt::format("{}: empty file", path));
  }
  std::vector<flat::ChainId> chains;
  for (size_t i = 0; i < doc.GetRowCount(); ++i) {
    auto row = doc.GetRow<int64_t>(i);
    if (row.size() != 1) {
      return makeError(StatusCode::kInvalidFormat,
                       fmt::format("{}: row {} has {} columns, expected 1", path, i, row.size()));
    }
    if (row[0] <= 0 || row[0] > static_cast<int64_t>(std::numeric_limits<uint32_t>::max())) {
      return makeError(StatusCode::kInvalidFormat, fmt::format("{}: invalid ChainId at row {}: {}", path, i, row[0]));
    }
    chains.emplace_back(static_cast<uint32_t>(row[0]));
  }
  return chains;
}

std::string formatBytes(uint64_t bytes) {
  const char *units[] = {"B", "KB", "MB", "GB", "TB"};
  int i = 0;
  double v = static_cast<double>(bytes);
  while (v >= 1024.0 && i < 4) {
    v /= 1024.0;
    i++;
  }
  return fmt::format("{:.1f} {}", v, units[i]);
}

// disk label: "nodeId/diskIdx"
using DiskLabel = std::string;
// (bucket_idx, is_cr, is_ec)
using BucketTag = std::tuple<uint32_t, bool, bool>;

using DiskInfo = std::pair<std::string, uint64_t>;  // (label, used_bytes)

auto getParser() {
  argparse::ArgumentParser parser("check-ec-mapping");
  // Offline mode: local CSV files
  parser.add_argument("--cr-csv").help("CR chain table CSV file (ChainId per row)");
  parser.add_argument("--ec-csv").help("EC chain table CSV file (ChainId per row)");
  // Mapping parameters (no default_value — required for offline mode, optional for online mode)
  parser.add_argument("--bucket-size").scan<'u', uint32_t>().help("CR chains per bucket (default: cr_group_size)");
  parser.add_argument("--cr-group-size").scan<'u', uint32_t>().help("CR chains per EC group");
  parser.add_argument("-k").scan<'u', uint32_t>().help("EC data fragments");
  parser.add_argument("-m", "--parity").scan<'u', uint32_t>().help("EC parity fragments");
  // Online mode: fetch from cluster
  parser.add_argument("--mapping-id").scan<'u', uint32_t>().help("CR/EC mapping ID to fetch from cluster");
  // Output options
  parser.add_argument("--focus-bucket")
      .scan<'u', uint32_t>()
      .help("Drill down into a specific bucket, showing all chain IDs");
  parser.add_argument("--view").default_value(std::string("buckets")).help("Output view: 'buckets' or 'disks'");
  return parser;
}

CoTryTask<Dispatcher::OutputTable> handleCheckEcMapping(IEnv &ienv,
                                                        const argparse::ArgumentParser &parser,
                                                        const Dispatcher::Args &args) {
  auto &env = dynamic_cast<AdminEnv &>(ienv);
  ENSURE_USAGE(args.empty());
  Dispatcher::OutputTable table;

  auto crCsv = parser.present<std::string>("--cr-csv");
  auto ecCsv = parser.present<std::string>("--ec-csv");
  auto mappingId = parser.present<uint32_t>("--mapping-id");
  auto bucketSizeOpt = parser.present<uint32_t>("--bucket-size");
  auto crGroupSizeOpt = parser.present<uint32_t>("--cr-group-size");
  auto kOpt = parser.present<uint32_t>("-k");
  auto mOpt = parser.present<uint32_t>("-m");
  auto focusBucket = parser.present<uint32_t>("--focus-bucket");
  auto view = parser.get<std::string>("--view");

  uint32_t bucketSize = bucketSizeOpt.value_or(0);
  uint32_t crGroupSize = crGroupSizeOpt.value_or(0);
  uint32_t k = kOpt.value_or(0);
  uint32_t m = mOpt.value_or(0);

  bool offline = crCsv.has_value() || ecCsv.has_value();
  if (offline && mappingId.has_value()) {
    co_return makeError(StatusCode::kInvalidArg, "Cannot specify both --cr-csv/--ec-csv and --mapping-id");
  }
  if (!offline && !mappingId.has_value()) {
    co_return makeError(StatusCode::kInvalidArg, "Either --mapping-id or --cr-csv/--ec-csv is required");
  }
  if (offline && (!crCsv.has_value() || !ecCsv.has_value())) {
    co_return makeError(StatusCode::kInvalidArg, "Both --cr-csv and --ec-csv are required for offline mode");
  }

  std::vector<flat::ChainId> crChains;
  std::vector<flat::ChainId> ecChains;
  uint32_t ecGroupSize = k + m;

  if (mappingId.has_value()) {
    // Online mode: fetch mapping from cluster.
    CO_RETURN_ON_ERROR(co_await env.mgmtdClientGetter()->refreshRoutingInfo(/*force=*/true));
    auto routingInfo = env.mgmtdClientGetter()->getRoutingInfo();
    auto raw = routingInfo->raw();

    auto it = raw->crEcMappings.find(flat::CrEcMappingId(*mappingId));
    if (it == raw->crEcMappings.end()) {
      co_return makeError(StatusCode::kInvalidArg, fmt::format("Mapping {} not found", *mappingId));
    }
    const auto &mapping = it->second;

    auto *crCt = raw->getChainTable(mapping.crChainTableId, mapping.crChainTableVersion);
    if (!crCt) {
      co_return makeError(
          StatusCode::kInvalidArg,
          fmt::format("CR chain table {}@{} not found", mapping.crChainTableId, mapping.crChainTableVersion));
    }
    auto *ecCt = raw->getChainTable(mapping.ecChainTableId, mapping.ecChainTableVersion);

    crChains = crCt->chains;
    if (ecCt) ecChains = ecCt->chains;

    // Use mapping defaults for parameters not explicitly passed.
    if (!bucketSizeOpt.has_value()) bucketSize = mapping.crGroupSize;
    if (!crGroupSizeOpt.has_value()) crGroupSize = mapping.crGroupSize;
    if (!kOpt.has_value()) k = mapping.encodingArgs.dataFragments;
    if (!mOpt.has_value()) m = mapping.encodingArgs.parityFragments;
    ecGroupSize = k + m;
  } else {
    // Offline mode: read CSV files.
    auto crResult = readChainTableCsv(*crCsv);
    CO_RETURN_ON_ERROR(crResult);
    crChains = std::move(*crResult);

    auto ecResult = readChainTableCsv(*ecCsv);
    CO_RETURN_ON_ERROR(ecResult);
    ecChains = std::move(*ecResult);

    if (bucketSize == 0) bucketSize = crGroupSize;
  }

  // Validate parameters.
  if (bucketSize == 0) {
    co_return makeError(StatusCode::kInvalidArg, "bucket-size is required (or set cr-group-size)");
  }
  if (crChains.size() % bucketSize != 0) {
    co_return makeError(
        StatusCode::kInvalidArg,
        fmt::format("CR chain count ({}) not divisible by bucket_size ({})", crChains.size(), bucketSize));
  }
  if (crGroupSize > 0 && crChains.size() % crGroupSize != 0) {
    co_return makeError(
        StatusCode::kInvalidArg,
        fmt::format("CR chain count ({}) not divisible by cr_group_size ({})", crChains.size(), crGroupSize));
  }
  if (ecGroupSize > 0 && !ecChains.empty()) {
    auto expectedEcCount = (crChains.size() / crGroupSize) * ecGroupSize;
    if (ecChains.size() != expectedEcCount) {
      co_return makeError(StatusCode::kInvalidArg,
                          fmt::format("EC chain count ({}) != expected ({} = {} / {} * {})",
                                      ecChains.size(),
                                      expectedEcCount,
                                      crChains.size(),
                                      crGroupSize,
                                      ecGroupSize));
    }
  }

  auto bucketCount = crChains.size() / bucketSize;

  // Precompute per-disk total used size from RoutingInfo targets (online or offline with cluster).
  // disk_label -> total_used_bytes
  std::map<DiskLabel, uint64_t> diskTotalUsed;
  bool hasClusterData = false;

  if (env.mgmtdClientGetter()) {
    auto routingInfo = env.mgmtdClientGetter()->getRoutingInfo();
    if (routingInfo) {
      auto raw = routingInfo->raw();
      for (const auto &[tid, ti] : raw->targets) {
        if (ti.nodeId.has_value() && ti.diskIndex.has_value()) {
          auto label = fmt::format("{}/{}", ti.nodeId->toUnderType(), *ti.diskIndex);
          diskTotalUsed[label] += ti.usedSize;
        }
      }
      hasClusterData = true;
    }
  }

  if (view == "disks" || view == "disk") {
    // ── Disk view ────────────────────────────────────────────────────────
    if (!hasClusterData) {
      co_return makeError(StatusCode::kInvalidArg,
                          "Disk view requires cluster connection. Use --mapping-id or configure cluster access.");
    }
    auto routingInfo = env.mgmtdClientGetter()->getRoutingInfo();
    auto raw = routingInfo->raw();

    // disk_label -> {set of (bucket_idx, is_cr, is_ec)}
    std::map<DiskLabel, std::set<BucketTag>> diskBucketTags;

    for (uint32_t bi = 0; bi < bucketCount; bi++) {
      uint32_t crStart = bi * bucketSize;
      uint32_t crEnd = std::min(crStart + bucketSize, static_cast<uint32_t>(crChains.size()));

      for (uint32_t ci = crStart; ci < crEnd; ci++) {
        auto *chain = raw->getChain(crChains[ci]);
        if (!chain) continue;
        for (const auto &t : chain->targets) {
          auto *ti = raw->getTarget(t.targetId);
          if (ti && ti->nodeId.has_value() && ti->diskIndex.has_value()) {
            auto label = fmt::format("{}/{}", ti->nodeId->toUnderType(), *ti->diskIndex);
            diskBucketTags[label].insert({bi, true, false});
          }
        }
      }

      if (!ecChains.empty() && ecGroupSize > 0 && crGroupSize > 0) {
        uint32_t firstGroup = crStart / crGroupSize;
        uint32_t lastGroup = (crEnd - 1) / crGroupSize;
        for (uint32_t g = firstGroup; g <= lastGroup; g++) {
          uint32_t ecStart = g * ecGroupSize;
          uint32_t ecEnd = std::min(ecStart + ecGroupSize, static_cast<uint32_t>(ecChains.size()));
          for (uint32_t ei = ecStart; ei < ecEnd; ei++) {
            auto *chain = raw->getChain(ecChains[ei]);
            if (!chain) continue;
            for (const auto &t : chain->targets) {
              auto *ti = raw->getTarget(t.targetId);
              if (ti && ti->nodeId.has_value() && ti->diskIndex.has_value()) {
                auto label = fmt::format("{}/{}", ti->nodeId->toUnderType(), *ti->diskIndex);
                diskBucketTags[label].insert({bi, false, true});
              }
            }
          }
        }
      }
    }

    // Merge CR+EC tags for same bucket: (bi, cr, ec) -> (bi, cr|ec)
    std::map<DiskLabel, std::map<uint32_t, std::pair<bool, bool>>> merged;
    for (const auto &[label, tags] : diskBucketTags) {
      for (const auto &[bi, cr, ec] : tags) {
        auto &entry = merged[label][bi];
        entry.first |= cr;
        entry.second |= ec;
      }
    }

    table.push_back({"Disk (Node/DiskIdx)", "Total Used", "# Buckets", "Buckets"});
    for (const auto &[label, buckets] : merged) {
      uint64_t used = diskTotalUsed[label];
      std::vector<std::string> bucketStrs;
      for (const auto &[bi, flags] : buckets) {
        bool cr = flags.first, ec = flags.second;
        const char *tag = (cr && ec) ? "CR+EC" : (cr ? "CR" : "EC");
        bucketStrs.push_back(fmt::format("{}({})", bi, tag));
      }
      table.push_back(
          {label, formatBytes(used), std::to_string(buckets.size()), fmt::format("{}", fmt::join(bucketStrs, ", "))});
    }
  } else if (focusBucket.has_value()) {
    // ── Focus bucket ─────────────────────────────────────────────────────
    uint32_t bi = *focusBucket;
    if (bi >= bucketCount) {
      co_return makeError(StatusCode::kInvalidArg,
                          fmt::format("focus-bucket {} out of range [0, {})", bi, bucketCount));
    }

    uint32_t crStart = bi * bucketSize;
    uint32_t crEnd = std::min(crStart + bucketSize, static_cast<uint32_t>(crChains.size()));

    table.push_back({fmt::format("Bucket {} — CR Chain Range: {}-{}", bi, crStart + 1, crEnd)});
    table.push_back({"#", "CR Chain ID"});
    for (uint32_t ci = crStart; ci < crEnd; ci++) {
      table.push_back({std::to_string(ci - crStart + 1), std::to_string(crChains[ci].toUnderType())});
    }

    if (!ecChains.empty() && ecGroupSize > 0 && crGroupSize > 0) {
      uint32_t firstGroup = crStart / crGroupSize;
      uint32_t lastGroup = (crEnd - 1) / crGroupSize;
      uint32_t ecStart = firstGroup * ecGroupSize;
      uint32_t ecEnd = std::min((lastGroup + 1) * ecGroupSize, static_cast<uint32_t>(ecChains.size()));

      table.push_back({""});
      table.push_back(
          {fmt::format("EC Groups: {}-{}, EC Chain Range: {}-{}", firstGroup, lastGroup, ecStart + 1, ecEnd)});
      table.push_back({"#", "EC Chain ID"});
      for (uint32_t ei = ecStart; ei < ecEnd; ei++) {
        table.push_back({std::to_string(ei - ecStart + 1), std::to_string(ecChains[ei].toUnderType())});
      }
    }
  } else {
    // ── Bucket view ──────────────────────────────────────────────────────
    auto routingInfo = env.mgmtdClientGetter() ? env.mgmtdClientGetter()->getRoutingInfo() : nullptr;
    auto raw = routingInfo ? routingInfo->raw() : nullptr;

    if (hasClusterData) {
      table.push_back({"Bucket",
                       "CR Chain Range",
                       "# CR",
                       "EC Chain Range",
                       "# EC",
                       "Disks",
                       "Max Used",
                       "Min Used",
                       "Heaviest Disk",
                       "Lightest Disk"});
    } else {
      table.push_back({"Bucket", "CR Chain Range", "# CR", "EC Chain Range", "# EC"});
    }

    for (uint32_t bi = 0; bi < bucketCount; bi++) {
      uint32_t crStart = bi * bucketSize;
      uint32_t crEnd = std::min(crStart + bucketSize, static_cast<uint32_t>(crChains.size()));

      std::string ecRange = "-";
      std::string ecCount = "0";

      if (!ecChains.empty() && ecGroupSize > 0 && crGroupSize > 0) {
        uint32_t firstGroup = crStart / crGroupSize;
        uint32_t lastGroup = (crEnd - 1) / crGroupSize;
        uint32_t ecStart = firstGroup * ecGroupSize;
        uint32_t ecEnd = std::min((lastGroup + 1) * ecGroupSize, static_cast<uint32_t>(ecChains.size()));
        ecRange = fmt::format("{}-{}", ecStart + 1, ecEnd);
        ecCount = std::to_string(ecEnd - ecStart);
      }

      if (hasClusterData) {
        // Collect disks in this bucket and their total used size.
        std::set<DiskLabel> bucketDisks;

        auto collectTargets = [&](const std::vector<flat::ChainId> &chains, uint32_t start, uint32_t end) {
          for (uint32_t ci = start; ci < end; ci++) {
            auto *chain = raw->getChain(chains[ci]);
            if (!chain) continue;
            for (const auto &t : chain->targets) {
              auto *ti = raw->getTarget(t.targetId);
              if (ti && ti->nodeId.has_value() && ti->diskIndex.has_value()) {
                bucketDisks.insert(fmt::format("{}/{}", ti->nodeId->toUnderType(), *ti->diskIndex));
              }
            }
          }
        };

        collectTargets(crChains, crStart, crEnd);

        if (!ecChains.empty() && ecGroupSize > 0 && crGroupSize > 0) {
          uint32_t firstGroup = crStart / crGroupSize;
          uint32_t lastGroup = (crEnd - 1) / crGroupSize;
          for (uint32_t g = firstGroup; g <= lastGroup; g++) {
            uint32_t ecStart = g * ecGroupSize;
            uint32_t ecEnd = std::min(ecStart + ecGroupSize, static_cast<uint32_t>(ecChains.size()));
            collectTargets(ecChains, ecStart, ecEnd);
          }
        }

        if (bucketDisks.empty()) {
          table.push_back({
              std::to_string(bi),
              fmt::format("{}-{}", crStart + 1, crEnd),
              std::to_string(crEnd - crStart),
              ecRange,
              ecCount,
              "0",
              "-",
              "-",
              "-",
              "-",
          });
        } else {
          std::vector<DiskInfo> disks;
          for (const auto &d : bucketDisks) {
            disks.emplace_back(d, diskTotalUsed[d]);
          }
          std::sort(disks.begin(), disks.end(), [](const DiskInfo &a, const DiskInfo &b) {
            return a.second < b.second;
          });

          auto &lightest = disks.front();
          auto &heaviest = disks.back();
          bool showLabels = disks.size() >= 2 && heaviest.second > lightest.second;

          table.push_back({
              std::to_string(bi),
              fmt::format("{}-{}", crStart + 1, crEnd),
              std::to_string(crEnd - crStart),
              ecRange,
              ecCount,
              std::to_string(disks.size()),
              formatBytes(heaviest.second),
              formatBytes(lightest.second),
              showLabels ? heaviest.first : "-",
              showLabels ? lightest.first : "-",
          });
        }
      } else {
        table.push_back({
            std::to_string(bi),
            fmt::format("{}-{}", crStart + 1, crEnd),
            std::to_string(crEnd - crStart),
            ecRange,
            ecCount,
        });
      }
    }
  }

  // Append summary row.
  table.push_back({""});
  table.push_back(
      {fmt::format("Summary: {} buckets, {} CR chains, {} EC chains, bucket_size={}, cr_group_size={}, k={}, m={}",
                   bucketCount,
                   crChains.size(),
                   ecChains.size(),
                   bucketSize,
                   crGroupSize,
                   k,
                   m)});

  co_return table;
}

}  // namespace

CoTryTask<void> registerCheckEcMappingHandler(Dispatcher &dispatcher) {
  co_return co_await dispatcher.registerHandler(getParser, handleCheckEcMapping);
}

}  // namespace hf3fs::client::cli
