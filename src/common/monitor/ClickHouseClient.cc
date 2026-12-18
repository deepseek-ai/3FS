#include "common/monitor/ClickHouseClient.h"

#include <clickhouse/client.h>
#include <folly/sorted_vector_types.h>

#include "common/monitor/Recorder.h"

namespace hf3fs::monitor {

namespace {

DistributionRecorder insertRows{"clickhouse.insert_rows"};
CountRecorder inserts{"clickhouse.inserts"};
CountRecorder insertFailures{"clickhouse.insert_failures"};
LatencyRecorder insertLatency{"clickhouse.insert_latency"};
const TagSet countersTag{{TagKey::kTag, "counters"}};
const TagSet distributionsTag{{TagKey::kTag, "distributions"}};

}  // namespace

ClickHouseClient::ClickHouseClient(const Config &config)
    : config_(config) {}

ClickHouseClient::~ClickHouseClient() = default;

Result<Void> ClickHouseClient::init() {
  Result<Void> initResult = Void{};
  try {
    client_ = std::make_unique<clickhouse::Client>(clickhouse::ClientOptions()
                                                       .SetHost(config_.host())
                                                       .SetPort(std::stoi(config_.port()))
                                                       .SetUser(config_.user())
                                                       .SetPassword(config_.passwd())
                                                       .SetDefaultDatabase(config_.db())
                                                       .SetPingBeforeQuery(false)
                                                       .SetCompressionMethod(clickhouse::CompressionMethod::LZ4));
  } catch (const std::exception &e) {
    XLOGF(ERR, "Failed to initialize ClickHouse: {}", e.what());
    initResult = makeError(StatusCode::kMonitorInitFailed);
  }

  return initResult;
}

// Build tag columns by scanning only samples that match the predicate.
// Uses a two-pass approach:
//   Pass 1: collect the union of all tag keys.
//   Pass 2: for each matching sample, fill every tag column (empty string for missing tags).
template <typename Pred>
static folly::sorted_vector_map<std::string, std::shared_ptr<clickhouse::ColumnString>> createTagColumns(
    const std::vector<Sample> &samples,
    Pred &&pred) {
  folly::sorted_vector_set<std::string> tag_key_set;
  for (auto &sample : samples) {
    if (!pred(sample)) continue;
    for (auto &[key, value] : sample.tags) {
      if (key.empty()) {
        XLOGF(ERR, "Empty tag: {}", sample.name);
      } else {
        tag_key_set.insert(key);
      }
    }
  }

  folly::sorted_vector_map<std::string, std::shared_ptr<clickhouse::ColumnString>> tag_columns;
  for (auto &key : tag_key_set) {
    tag_columns.insert(std::make_pair(key, std::make_shared<clickhouse::ColumnString>()));
  }

  for (auto &sample : samples) {
    if (!pred(sample)) continue;
    for (auto &[key, col] : tag_columns) {
      auto it = sample.tags.find(key);
      if (it != sample.tags.end()) {
        col->Append(it->second);
      } else {
        col->Append("");
      }
    }
  }

  return tag_columns;
}

Result<Void> ClickHouseClient::commit(const std::vector<Sample> &samples) {
  Result<Void> commitResult = Void{};
  // Count types to avoid building empty blocks.
  size_t numCounters = 0;
  size_t numDistributions = 0;
  for (auto &sample : samples) {
    if (sample.isNumber()) {
      ++numCounters;
    } else {
      ++numDistributions;
    }
  }

  if (numCounters > 0) {
    auto timestamp_col = std::make_shared<clickhouse::ColumnDateTime>();
    auto metric_name_col = std::make_shared<clickhouse::ColumnString>();
    auto val_col = std::make_shared<clickhouse::ColumnInt64>();
    for (auto &sample : samples) {
      if (!sample.isNumber()) continue;
      timestamp_col->Append(hf3fs::UtcClock::to_time_t(sample.timestamp));
      metric_name_col->Append(sample.name);
      val_col->Append(sample.number());
    }

    clickhouse::Block block;
    block.AppendColumn("TIMESTAMP", timestamp_col);
    block.AppendColumn("metricName", metric_name_col);
    block.AppendColumn("val", val_col);

    auto tag_cols = createTagColumns(samples, [](const Sample &s) { return s.isNumber(); });
    for (auto &[name, col] : tag_cols) {
      block.AppendColumn(name, col);
    }

    insertRows.addSample(numCounters, countersTag);
    inserts.addSample(1, countersTag);
    const auto start = SteadyClock::now();
    try {
      if (UNLIKELY(errorHappened_)) {
        client_->ResetConnection();
        errorHappened_ = false;
      }
      client_->Insert("counters", block);
    } catch (const std::exception &e) {
      XLOGF(ERR, "ClickHouse insert counters failed: {}", e.what());
      errorHappened_ = true;
      insertFailures.addSample(1, countersTag);
      commitResult = makeError(StatusCode::kMonitorWriteFailed);
    }
    insertLatency.addSample(SteadyClock::now() - start, countersTag);
  }

  if (numDistributions > 0) {
    auto timestamp_col = std::make_shared<clickhouse::ColumnDateTime>();
    auto metric_name_col = std::make_shared<clickhouse::ColumnString>();
    auto count_col = std::make_shared<clickhouse::ColumnFloat64>();
    auto mean_col = std::make_shared<clickhouse::ColumnFloat64>();
    auto min_col = std::make_shared<clickhouse::ColumnFloat64>();
    auto max_col = std::make_shared<clickhouse::ColumnFloat64>();
    auto p50_col = std::make_shared<clickhouse::ColumnFloat64>();
    auto p90_col = std::make_shared<clickhouse::ColumnFloat64>();
    auto p95_col = std::make_shared<clickhouse::ColumnFloat64>();
    auto p99_col = std::make_shared<clickhouse::ColumnFloat64>();
    for (auto &sample : samples) {
      if (!sample.isDistribution()) continue;
      auto &dist = sample.dist();
      timestamp_col->Append(hf3fs::UtcClock::to_time_t(sample.timestamp));
      metric_name_col->Append(sample.name);
      count_col->Append(dist.cnt);
      mean_col->Append(dist.mean());
      min_col->Append(dist.min);
      max_col->Append(dist.max);
      p50_col->Append(dist.p50);
      p90_col->Append(dist.p90);
      p95_col->Append(dist.p95);
      p99_col->Append(dist.p99);
    }
    clickhouse::Block block;
    block.AppendColumn("TIMESTAMP", timestamp_col);
    block.AppendColumn("metricName", metric_name_col);
    block.AppendColumn("count", count_col);
    block.AppendColumn("mean", mean_col);
    block.AppendColumn("min", min_col);
    block.AppendColumn("max", max_col);
    block.AppendColumn("p50", p50_col);
    block.AppendColumn("p90", p90_col);
    block.AppendColumn("p95", p95_col);
    block.AppendColumn("p99", p99_col);

    auto tag_cols = createTagColumns(samples, [](const Sample &s) { return s.isDistribution(); });
    for (auto &[name, col] : tag_cols) {
      block.AppendColumn(name, col);
    }

    insertRows.addSample(numDistributions, distributionsTag);
    inserts.addSample(1, distributionsTag);
    const auto start = SteadyClock::now();
    try {
      if (UNLIKELY(errorHappened_)) {
        client_->ResetConnection();
        errorHappened_ = false;
      }
      client_->Insert("distributions", block);
    } catch (const std::exception &e) {
      XLOGF(ERR, "ClickHouse insert distributions failed: {}", e.what());
      errorHappened_ = true;
      insertFailures.addSample(1, distributionsTag);
      commitResult = makeError(StatusCode::kMonitorWriteFailed);
    }
    insertLatency.addSample(SteadyClock::now() - start, distributionsTag);
  }

  return commitResult;
}

}  // namespace hf3fs::monitor
