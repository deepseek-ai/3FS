-- monitor_collector writes counters and distributions via hf3fs::monitor::ClickHouseClient.
-- See src/common/monitor/ClickHouseClient.cc and src/common/monitor/MetricTags.h.
-- Create the database configured in [server.monitor_collector.reporter.clickhouse].db,
-- then run the native client (TCP port 9000 by default) from the repository root.
-- clickhouse-client --database <db> --multiquery < deploy/sql/monitor_tables.sql
--
-- Use plain String to match clickhouse::ColumnString blocks on the native protocol.
-- Keep DEFAULT '' on all nine tags because createTagColumns omits tags absent from a batch.
-- For retention, add a TTL clause after ORDER BY, e.g. TTL TIMESTAMP + INTERVAL 30 DAY.

CREATE TABLE IF NOT EXISTS counters
(
    TIMESTAMP DateTime,
    metricName String,
    val Int64,
    host String DEFAULT '',
    pod String DEFAULT '',
    instance String DEFAULT '',
    tag String DEFAULT '',
    thread String DEFAULT '',
    uid String DEFAULT '',
    statusCode String DEFAULT '',
    mount_name String DEFAULT '',
    io String DEFAULT ''
)
ENGINE = MergeTree
PARTITION BY toYYYYMMDD(TIMESTAMP)
ORDER BY (metricName, TIMESTAMP, host, instance, tag);

CREATE TABLE IF NOT EXISTS distributions
(
    TIMESTAMP DateTime,
    metricName String,
    count Float64,
    mean Float64,
    min Float64,
    max Float64,
    p50 Float64,
    p90 Float64,
    p95 Float64,
    p99 Float64,
    host String DEFAULT '',
    pod String DEFAULT '',
    instance String DEFAULT '',
    tag String DEFAULT '',
    thread String DEFAULT '',
    uid String DEFAULT '',
    statusCode String DEFAULT '',
    mount_name String DEFAULT '',
    io String DEFAULT ''
)
ENGINE = MergeTree
PARTITION BY toYYYYMMDD(TIMESTAMP)
ORDER BY (metricName, TIMESTAMP, host, instance, tag);
