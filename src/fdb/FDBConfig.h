#pragma once

#include <cmath>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>

#include "common/utils/ConfigBase.h"

namespace hf3fs::kv::fdb {
struct FDBConfig : public ConfigBase<FDBConfig> {
  CONFIG_ITEM(clusterFile, "", [](auto &c) -> bool { return !c.empty(); });
  CONFIG_ITEM(enableMultipleClient, false);
  CONFIG_ITEM(externalClientDir, "");
  CONFIG_ITEM(externalClientPath, "");
  CONFIG_ITEM(multipleClientThreadNum, 4L, ConfigCheckers::checkPositive);
  CONFIG_ITEM(trace_file, "");
  CONFIG_ITEM(trace_format, "json");
  CONFIG_ITEM(casual_read_risky, false);
  // Existing settings keep their legacy types and zero = no override semantics.
  CONFIG_ITEM(default_backoff, 0);

  // Absent optional values do not override FDB defaults and are omitted from TOML dumps.
  // Network knobs are process-wide and require restart. Duration knobs use seconds.
  static bool checkNonnegativeDouble(std::optional<double> v) { return !v || (std::isfinite(*v) && *v >= 0.0); }
  static bool checkNonnegativeInt32(std::optional<int64_t> v) {
    return !v || (*v >= 0 && *v <= std::numeric_limits<int32_t>::max());
  }
  // When present this overrides legacy default_backoff, including an explicit zero.
  CONFIG_ITEM(default_backoff_seconds, std::optional<double>{}, checkNonnegativeDouble);
  CONFIG_ITEM(busy_wait_threshold, std::optional<double>{}, checkNonnegativeDouble);
  CONFIG_ITEM(grv_batch_timeout, std::optional<double>{}, checkNonnegativeDouble);
  CONFIG_ITEM(second_request_budget_growth, std::optional<double>{}, checkNonnegativeDouble);
  CONFIG_ITEM(second_request_max_budget, std::optional<double>{}, checkNonnegativeDouble);
  CONFIG_ITEM(base_second_request_time, std::optional<double>{}, checkNonnegativeDouble);
  CONFIG_ITEM(reply_byte_limit, std::optional<int64_t>{}, [](std::optional<int64_t> v) {
    return !v || (*v > 0 && checkNonnegativeInt32(v));
  });
  CONFIG_ITEM(location_cache_size, int64_t{2000000}, [](int64_t v) { return checkNonnegativeInt32(v); });
  CONFIG_ITEM(datacenter_id, std::optional<std::string>{});
  CONFIG_ITEM(machine_id, std::optional<std::string>{});
  CONFIG_ITEM(max_watches, std::optional<int64_t>{}, [](std::optional<int64_t> v) {
    return !v || (*v >= 0 && *v <= 1000000);
  });
  // FDB 7.1.11 accepts [32, CLIENT_KNOBS->TRANSACTION_SIZE_LIMIT], whose default is 10 MB.
  CONFIG_ITEM(transaction_size_limit, std::optional<int64_t>{}, [](std::optional<int64_t> v) {
    return !v || (*v >= 32 && *v <= 10000000);
  });
  // A transaction-specific FDBRetryStrategy maxBackoff takes precedence over this DB default.
  CONFIG_ITEM(transaction_max_retry_delay_ms, std::optional<int64_t>{}, checkNonnegativeInt32);
  // These change transaction semantics; absent or false does not enable the flag.
  CONFIG_ITEM(causal_write_risky, std::optional<bool>{});
  // Transactions never use the GRV cache (use_grv_cache). 3FS transactions rely on
  // read-your-writes, so read_your_writes_disable is accepted and ignored.
  CONFIG_DEPRECATED(use_grv_cache, read_your_writes_disable);
  CONFIG_ITEM(transaction_priority, std::optional<std::string>{}, [](const std::optional<std::string> &v) {
    return !v || *v == "default" || *v == "batch" || *v == "system_immediate";
  });
  CONFIG_ITEM(readonly, false);
  CONFIG_ITEM(value_size_limit, 0);
};

}  // namespace hf3fs::kv::fdb
