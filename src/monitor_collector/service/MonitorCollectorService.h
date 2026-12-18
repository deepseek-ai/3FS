#pragma once

#include <condition_variable>
#include <folly/MPMCQueue.h>
#include <mutex>
#include <thread>
#include <vector>

#include "common/monitor/Monitor.h"
#include "common/serde/Service.h"
#include "common/utils/ConfigBase.h"
#include "fbs/monitor_collector/MonitorCollectorService.h"

namespace hf3fs::monitor {
class MonitorCollectorOperator;
class MonitorCollectorService : public serde::ServiceWrapper<MonitorCollectorService, MonitorCollector> {
 public:
  class Config : public ConfigBase<Config> {
    CONFIG_OBJ(reporter, hf3fs::monitor::Monitor::ReporterConfig, [](hf3fs::monitor::Monitor::ReporterConfig &c) {
      c.set_type("clickhouse");
    });
    CONFIG_ITEM(conn_threads, 8, [](auto value) { return value > 0; });
    CONFIG_ITEM(queue_capacity, 204800, [](auto value) { return value > 0; });
    // Retained as an additional RPC-batch limit, not a row count.
    CONFIG_ITEM(batch_commit_size, 4096, [](auto value) { return value > 0; });
    CONFIG_ITEM(batch_rows, 50000u, [](auto value) { return value > 0; });
    CONFIG_ITEM(batch_bytes, 16_MB, [](auto value) { return value > 0; });
    CONFIG_ITEM(batch_wait, 200_ms, [](auto value) { return value >= Duration::zero(); });
    CONFIG_ITEM(batch_queue_capacity, 1u, [](auto value) { return value > 0; });
    CONFIG_ITEM(blacklisted_metric_names, std::set<std::string>{});
  };

  MonitorCollectorService(MonitorCollectorOperator &monitorCollectorOperator)
      : monitorCollectorOperator_(monitorCollectorOperator) {}

  CoTryTask<MonitorCollectorRsp> write(serde::CallContext &ctx, std::vector<Sample> &samples);

 private:
  MonitorCollectorOperator &monitorCollectorOperator_;
};

}  // namespace hf3fs::monitor
