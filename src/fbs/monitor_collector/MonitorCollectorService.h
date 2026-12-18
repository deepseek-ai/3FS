#pragma once

#include "common/monitor/Sample.h"
#include "common/serde/Serde.h"
#include "common/serde/Service.h"

namespace hf3fs::monitor {

struct MonitorCollectorRsp {
  SERDE_STRUCT_FIELD(dummy, Void{});
};

SERDE_SERVICE(MonitorCollector, 194) {
  // Access control off (full bypass): write() ingests metric samples from every
  // client, including read-only ones; blocking metric reporting is never useful.
  static constexpr bool kAccessControl = false;
  SERDE_SERVICE_METHOD(write, 1, std::vector<Sample>, MonitorCollectorRsp);
};

}  // namespace hf3fs::monitor
