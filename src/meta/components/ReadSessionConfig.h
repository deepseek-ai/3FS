#pragma once

#include "common/utils/ConfigBase.h"
#include "common/utils/Duration.h"

namespace hf3fs::meta::server {

// Best-effort read protection. Meta forwards client reports to the meta cache
// directory, which owns them, and GC asks the directory before reclaiming.
struct ReadSessionConfig : ConfigBase<ReadSessionConfig> {
  // Controls local GC checks only. Every Meta forwards reports and answers queries
  // so a reader routed here remains visible to nodes that enable protection.
  CONFIG_HOT_UPDATED_ITEM(enable, false);
  // Must equal the directory's read_session_ttl; GC refuses answers with another TTL.
  // Covers a 5min successful-report gap, control-record propagation and the bounded
  // query/commit interval.
  CONFIG_ITEM(ttl, 6_min, [](Duration v) { return v >= 6_min && v < 1_s * (1ull << 31); });
  CONFIG_ITEM(max_report_age, 30_s, [](Duration v) { return v > 0_s; });
};

}  // namespace hf3fs::meta::server
