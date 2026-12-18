#include <folly/Random.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <gtest/gtest.h>
#include <sstream>

#include "FDBTestBase.h"
#include "fdb/FDBConfig.h"

namespace hf3fs::kv {
namespace {
auto loadConfig(fdb::FDBConfig &config, const std::string &text) {
  std::istringstream input(text);
  return config.update(toml::parse(input), false);
}
}  // namespace

TEST(FDBConfigOptions, UnsetAndExplicitValuesRoundTrip) {
  fdb::FDBConfig defaults;
  EXPECT_FALSE(defaults.default_backoff_seconds().has_value());
  EXPECT_EQ(defaults.toToml().get("default_backoff_seconds"), nullptr);
  EXPECT_FALSE(defaults.busy_wait_threshold().has_value());
  EXPECT_EQ(defaults.toToml().get("busy_wait_threshold"), nullptr);
  EXPECT_FALSE(defaults.grv_batch_timeout().has_value());
  EXPECT_EQ(defaults.toToml().get("grv_batch_timeout"), nullptr);
  EXPECT_FALSE(defaults.second_request_budget_growth().has_value());
  EXPECT_EQ(defaults.toToml().get("second_request_budget_growth"), nullptr);
  EXPECT_FALSE(defaults.second_request_max_budget().has_value());
  EXPECT_EQ(defaults.toToml().get("second_request_max_budget"), nullptr);
  EXPECT_FALSE(defaults.base_second_request_time().has_value());
  EXPECT_EQ(defaults.toToml().get("base_second_request_time"), nullptr);
  EXPECT_FALSE(defaults.reply_byte_limit().has_value());
  EXPECT_EQ(defaults.toToml().get("reply_byte_limit"), nullptr);
  EXPECT_FALSE(defaults.datacenter_id().has_value());
  EXPECT_EQ(defaults.toToml().get("datacenter_id"), nullptr);
  EXPECT_FALSE(defaults.machine_id().has_value());
  EXPECT_EQ(defaults.toToml().get("machine_id"), nullptr);
  EXPECT_FALSE(defaults.max_watches().has_value());
  EXPECT_EQ(defaults.toToml().get("max_watches"), nullptr);
  EXPECT_FALSE(defaults.transaction_size_limit().has_value());
  EXPECT_EQ(defaults.toToml().get("transaction_size_limit"), nullptr);
  EXPECT_FALSE(defaults.transaction_max_retry_delay_ms().has_value());
  EXPECT_EQ(defaults.toToml().get("transaction_max_retry_delay_ms"), nullptr);
  EXPECT_FALSE(defaults.causal_write_risky().has_value());
  EXPECT_EQ(defaults.toToml().get("causal_write_risky"), nullptr);
  EXPECT_FALSE(defaults.transaction_priority().has_value());
  EXPECT_EQ(defaults.toToml().get("transaction_priority"), nullptr);
  EXPECT_EQ(defaults.location_cache_size(), 2000000);
  EXPECT_EQ(defaults.default_backoff(), 0);
  EXPECT_FALSE(defaults.casual_read_risky());
  fdb::FDBConfig explicitValues;
  ASSERT_TRUE(loadConfig(explicitValues, R"(
clusterFile = "test.cluster"
default_backoff = 0
default_backoff_seconds = 0.0
busy_wait_threshold = 0.0
grv_batch_timeout = 0.0
second_request_budget_growth = 0.0
second_request_max_budget = 0.0
base_second_request_time = 0.0
reply_byte_limit = 1
datacenter_id = ""
machine_id = ""
max_watches = 0
transaction_size_limit = 32
transaction_max_retry_delay_ms = 0
causal_write_risky = false
transaction_priority = "default"
)"));
  fdb::FDBConfig restored;
  ASSERT_TRUE(loadConfig(restored, explicitValues.toString()));
  EXPECT_EQ(restored, explicitValues);
  EXPECT_TRUE(restored.default_backoff_seconds().has_value());
  EXPECT_TRUE(restored.busy_wait_threshold().has_value());
  EXPECT_TRUE(restored.grv_batch_timeout().has_value());
  EXPECT_TRUE(restored.second_request_budget_growth().has_value());
  EXPECT_TRUE(restored.second_request_max_budget().has_value());
  EXPECT_TRUE(restored.base_second_request_time().has_value());
  EXPECT_TRUE(restored.reply_byte_limit().has_value());
  EXPECT_TRUE(restored.datacenter_id().has_value());
  EXPECT_TRUE(restored.machine_id().has_value());
  EXPECT_TRUE(restored.max_watches().has_value());
  EXPECT_TRUE(restored.transaction_size_limit().has_value());
  EXPECT_TRUE(restored.transaction_max_retry_delay_ms().has_value());
  EXPECT_TRUE(restored.causal_write_risky().has_value());
  EXPECT_TRUE(restored.transaction_priority().has_value());
  EXPECT_EQ(restored.max_watches().value(), 0);
}

TEST(FDBConfigOptions, DeprecatedOptionsAreAcceptedAndIgnored) {
  for (const auto *key : {"use_grv_cache", "read_your_writes_disable"}) {
    for (const auto *value : {"true", "false", "1"}) {
      fdb::FDBConfig config;
      const auto text = std::string(key) + " = " + value;
      EXPECT_TRUE(loadConfig(config, text)) << text;
      EXPECT_EQ(config.toToml().get(key), nullptr) << text;
    }
  }
}

TEST(FDBConfigOptions, ValidateEveryOverride) {
  struct Case {
    std::string key;
    std::vector<std::string> valid;
    std::vector<std::string> invalid;
  };
  const std::vector<Case> cases = {
      {"default_backoff_seconds", {"0.0", "0.00005", "1.0"}, {"-1.0", "inf", "-inf", "nan", "true", "\"bad\""}},
      {"busy_wait_threshold", {"0.0", "0.00005", "1.0"}, {"-1.0", "inf", "-inf", "nan", "true", "\"bad\""}},
      {"grv_batch_timeout", {"0.0", "0.00005", "1.0"}, {"-1.0", "inf", "-inf", "nan", "true", "\"bad\""}},
      {"second_request_budget_growth", {"0.0", "0.00005", "1.0"}, {"-1.0", "inf", "-inf", "nan", "true", "\"bad\""}},
      {"second_request_max_budget", {"0.0", "0.00005", "1.0"}, {"-1.0", "inf", "-inf", "nan", "true", "\"bad\""}},
      {"base_second_request_time", {"0.0", "0.00005", "1.0"}, {"-1.0", "inf", "-inf", "nan", "true", "\"bad\""}},
      {"reply_byte_limit", {"1", "80000", "2147483647"}, {"0", "-1", "2147483648", "\"bad\""}},
      {"location_cache_size", {"0", "2000000", "2147483647"}, {"-1", "2147483648", "\"bad\""}},
      {"max_watches", {"0", "10000", "1000000"}, {"-1", "1000001", "\"bad\""}},
      {"transaction_size_limit", {"32", "1000000", "10000000"}, {"0", "31", "10000001", "\"bad\""}},
      {"transaction_max_retry_delay_ms", {"0", "1000", "2147483647"}, {"-1", "2147483648", "\"bad\""}},
      {"datacenter_id", {"\"\"", "\"dc1\""}, {"1", "false"}},
      {"machine_id", {"\"\"", "\"machine1\""}, {"1", "false"}},
      {"transaction_priority", {"\"default\"", "\"batch\"", "\"system_immediate\""}, {"\"high\"", "\"\"", "1", "true"}},
      {"causal_write_risky", {"false", "true"}, {"0", "1", "\"true\""}},
  };
  for (const auto &entry : cases) {
    for (const auto &value : entry.valid) {
      fdb::FDBConfig config;
      const auto text = entry.key + " = " + value;
      auto result = loadConfig(config, text);
      EXPECT_TRUE(result) << text << (result ? "" : result.error().describe());
    }
    for (const auto &value : entry.invalid) {
      fdb::FDBConfig config;
      const auto text = entry.key + " = " + value;
      EXPECT_FALSE(loadConfig(config, text)) << text;
    }
  }
}

class TestFDBOptions : public FDBTestBase {
 protected:
  static std::shared_ptr<fdb::FDBContext> &context() {
    static std::shared_ptr<fdb::FDBContext> instance;
    return instance;
  }
  static void SetUpTestSuite() {
    const auto *cluster = std::getenv("FDB_UNITTEST_CLUSTER");
    if (!cluster) return;
    // Share the suite network without changing process-wide knobs for other tests.
    FDBTestBase::SetUpTestSuite();
    fdb::FDBConfig config;
    config.set_clusterFile(cluster);
    config.set_max_watches(20000);
    config.set_transaction_size_limit(1000000);
    config.set_transaction_max_retry_delay_ms(10);
    context() = fdb::FDBContext::create(config);
  }
  static void TearDownTestSuite() { context().reset(); }

  void SetUp() override {
    if (!context()) GTEST_SKIP() << "FDB_UNITTEST_CLUSTER not set";
    db_ = context()->getDB();
  }
};

TEST_F(TestFDBOptions, DatabaseAndTransactionOverridesAcceptedByFDB) {
  const std::vector<std::string> overrides = {
      "location_cache_size = 0",
      "location_cache_size = 2147483647",
      "max_watches = 0",
      "max_watches = 1000000",
      "transaction_size_limit = 32",
      "transaction_size_limit = 10000000",
      "transaction_max_retry_delay_ms = 0",
      "transaction_max_retry_delay_ms = 2147483647",
      "datacenter_id = \"dc1\"",
      "datacenter_id = \"\"",
      "machine_id = \"machine1\"",
      "machine_id = \"\"",
      "causal_write_risky = true",
      "causal_write_risky = false",
      "transaction_priority = \"default\"",
      "transaction_priority = \"batch\"",
      "transaction_priority = \"system_immediate\"",
  };
  for (const auto &override : overrides) {
    SCOPED_TRACE(override);
    fdb::FDBConfig config;
    config.set_clusterFile(std::getenv("FDB_UNITTEST_CLUSTER"));
    ASSERT_TRUE(loadConfig(config, override));
    auto context = fdb::FDBContext::create(config);
    auto db = context->getDB();
    fdb::Transaction txn(db);
    ASSERT_EQ(txn.error(), 0);
    int64_t timeout = 5000;
    ASSERT_EQ(txn.setOption(FDB_TR_OPTION_TIMEOUT, {reinterpret_cast<const char *>(&timeout), sizeof(timeout)}), 0);
    auto result = folly::coro::blockingWait(txn.getReadVersion());
    EXPECT_EQ(result.error(), 0);
  }
}

TEST_F(TestFDBOptions, TransactionDefaultsSurviveResetAndRetry) {
  // Use an observable DB-level transaction option to check that defaults survive reset and onError.
  fdb::DB db(std::getenv("FDB_UNITTEST_CLUSTER"), false);
  ASSERT_EQ(db.error(), 0);
  db.setTransactionOptions({FDB_TR_OPTION_READ_YOUR_WRITES_DISABLE});
  fdb::Transaction txn(db);
  ASSERT_EQ(txn.error(), 0);
  const auto key = "test.fdb.options." + std::to_string(folly::Random::rand64());
  folly::coro::blockingWait([&]() -> folly::coro::Task<void> {
    for (int round = 0; round < 3; ++round) {
      txn.set(key, "uncommitted");
      auto value = co_await txn.get(key);
      EXPECT_EQ(value.error(), 0);
      if (value.error()) co_return;
      EXPECT_FALSE(value.value().has_value());
      if (round == 0) {
        txn.reset();
      } else if (round == 1) {
        auto result = co_await txn.onError(1020 /* not_committed */);
        EXPECT_EQ(result.error(), 0);
        if (result.error()) co_return;
      }
    }
  }());
}

TEST_F(TestFDBOptions, ReadYourWritesCannotBeDisabled) {
  fdb::FDBConfig config;
  config.set_clusterFile(std::getenv("FDB_UNITTEST_CLUSTER"));
  ASSERT_TRUE(loadConfig(config, "read_your_writes_disable = true"));
  auto context = fdb::FDBContext::create(config);
  for (bool control : {false, true}) {
    auto db = control ? context->getControlDB() : context->getDB();
    fdb::Transaction txn(db);
    ASSERT_EQ(txn.error(), 0);
    const auto key = "test.fdb.options." + std::to_string(folly::Random::rand64());
    txn.set(key, "visible");
    auto value = folly::coro::blockingWait(txn.get(key));
    ASSERT_EQ(value.error(), 0);
    ASSERT_TRUE(value.value().has_value());
    EXPECT_EQ(*value.value(), "visible");
  }
}
}  // namespace hf3fs::kv
