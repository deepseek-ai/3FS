#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <dlfcn.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <map>
#include <mutex>
#include <set>
#include <thread>
#include <vector>

#include "FDBTestBase.h"
#include "common/monitor/Monitor.h"
#include "fdb/FDBKVEngine.h"
#include "fdb/HybridKvEngine.h"
#include "tests/GtestHelpers.h"

namespace {
enum class NativeCallKind { CreateDatabase, DatabaseOption, CreateTransaction, TransactionOption };
struct NativeCall {
  NativeCallKind kind;
  FDBDatabase *database;
  FDBTransaction *transaction;
  int option;
  fdb_error_t error;
};
struct NativeTraceState {
  std::atomic<bool> enabled = false;
  std::mutex mutex;
  std::vector<NativeCall> calls;
  std::map<FDBTransaction *, FDBDatabase *> transactionDatabases;
};

NativeTraceState &nativeTraceState() {
  // FDB can outlive the test globals. Inactive hooks simply forward to the
  // shared client; the trace never owns database or transaction handles.
  static auto *state = new NativeTraceState;
  return *state;
}

template <typename Fn>
Fn nativeSymbol(const char *name) {
  auto symbol = dlsym(RTLD_NEXT, name);
  if (!symbol) std::abort();
  return reinterpret_cast<Fn>(symbol);
}

void record(NativeCall call) {
  auto &state = nativeTraceState();
  if (!state.enabled.load()) return;
  std::lock_guard lock(state.mutex);
  if (!state.enabled.load()) return;
  if (call.kind == NativeCallKind::CreateTransaction && !call.error) {
    state.transactionDatabases[call.transaction] = call.database;
  } else if (call.kind == NativeCallKind::TransactionOption) {
    auto found = state.transactionDatabases.find(call.transaction);
    if (found != state.transactionDatabases.end()) call.database = found->second;
  }
  state.calls.push_back(call);
}

class NativeTrace {
 public:
  NativeTrace() {
    auto &state = nativeTraceState();
    std::lock_guard lock(state.mutex);
    EXPECT_FALSE(state.enabled.load());
    state.calls.clear();
    state.transactionDatabases.clear();
    state.enabled.store(true);
  }
  ~NativeTrace() {
    auto &state = nativeTraceState();
    std::lock_guard lock(state.mutex);
    state.enabled.store(false);
    state.calls.clear();
    state.transactionDatabases.clear();
  }
  std::vector<NativeCall> calls() const {
    auto &state = nativeTraceState();
    std::lock_guard lock(state.mutex);
    return state.calls;
  }
  std::vector<FDBDatabase *> databases() const {
    std::vector<FDBDatabase *> databases;
    for (const auto &call : calls()) {
      if (call.kind == NativeCallKind::CreateDatabase && !call.error) databases.push_back(call.database);
    }
    return databases;
  }
  std::vector<NativeCall> transactions() const {
    std::vector<NativeCall> transactions;
    for (const auto &call : calls()) {
      if (call.kind == NativeCallKind::CreateTransaction) transactions.push_back(call);
    }
    return transactions;
  }
  size_t transactionOptions(FDBDatabase *database, FDBTransactionOption option) const {
    const auto all = calls();
    return std::count_if(all.begin(), all.end(), [&](const auto &call) {
      return call.kind == NativeCallKind::TransactionOption && call.database == database && call.option == option;
    });
  }
  void expectDatabaseRisky(FDBDatabase *database, bool expected) const {
    size_t risky = 0;
    for (const auto &call : calls()) {
      if (call.kind == NativeCallKind::DatabaseOption && call.database == database &&
          call.option == FDB_DB_OPTION_TRANSACTION_CAUSAL_READ_RISKY)
        ++risky;
    }
    EXPECT_EQ(risky, expected ? 1 : 0);
  }
  void expectSuccess() const {
    for (const auto &call : calls()) EXPECT_EQ(call.error, 0) << static_cast<int>(call.kind) << ':' << call.option;
  }
};
}  // namespace

// Observe the actual C API boundary, including which DB each native transaction
// came from. All calls still execute against the real shared FoundationDB client.
extern "C" fdb_error_t fdb_create_database(const char *clusterFile, FDBDatabase **database) {
  static const auto native = nativeSymbol<decltype(&::fdb_create_database)>("fdb_create_database");
  const auto error = native(clusterFile, database);
  record({NativeCallKind::CreateDatabase, error ? nullptr : *database, nullptr, 0, error});
  return error;
}

extern "C" fdb_error_t fdb_database_set_option(FDBDatabase *database,
                                               FDBDatabaseOption option,
                                               const uint8_t *value,
                                               int length) {
  static const auto native = nativeSymbol<decltype(&::fdb_database_set_option)>("fdb_database_set_option");
  const auto error = native(database, option, value, length);
  record({NativeCallKind::DatabaseOption, database, nullptr, option, error});
  return error;
}

extern "C" fdb_error_t fdb_database_create_transaction(FDBDatabase *database, FDBTransaction **transaction) {
  static const auto native =
      nativeSymbol<decltype(&::fdb_database_create_transaction)>("fdb_database_create_transaction");
  const auto error = native(database, transaction);
  record({NativeCallKind::CreateTransaction, database, error ? nullptr : *transaction, 0, error});
  return error;
}

extern "C" fdb_error_t fdb_transaction_set_option(FDBTransaction *transaction,
                                                  FDBTransactionOption option,
                                                  const uint8_t *value,
                                                  int length) {
  static const auto native = nativeSymbol<decltype(&::fdb_transaction_set_option)>("fdb_transaction_set_option");
  const auto error = native(transaction, option, value, length);
  record({NativeCallKind::TransactionOption, nullptr, transaction, option, error});
  return error;
}

namespace hf3fs::kv {
namespace {

// Instance tag -> per-mille busyness of every `fdb.network_busyness` sample reported for `name`.
std::map<std::string, int64_t> busynessSamples(std::string_view name) {
  std::vector<monitor::Sample> samples;
  monitor::Monitor::getDefaultInstance().getCollector().collectAll(0, samples, false);
  std::map<std::string, int64_t> result;
  for (const auto &sample : samples) {
    if (sample.name != "fdb.network_busyness") continue;
    auto tag = sample.tags.find("tag");
    auto instance = sample.tags.find("instance");
    if (tag == sample.tags.end() || tag->second != name || instance == sample.tags.end()) continue;
    EXPECT_TRUE(sample.isNumber());
    EXPECT_TRUE(result.emplace(instance->second, sample.number()).second) << instance->second;
  }
  return result;
}

void expectBusynessInstances(std::string_view name, size_t count) {
  auto samples = busynessSamples(name);
  ASSERT_EQ(samples.size(), count);
  for (size_t i = 0; i < count; ++i) {
    auto found = samples.find(std::to_string(i));
    ASSERT_NE(found, samples.end()) << i;
    EXPECT_GE(found->second, 0);
    EXPECT_LE(found->second, 1000);
  }
}

void checkDatabasePool(const fdb::FDBConfig &config, size_t businessCount, std::string_view name = {}) {
  NativeTrace trace;
  auto engine = HybridKvEngine::fromFdb(config, name);
  const auto business = trace.databases();
  ASSERT_EQ(business.size(), businessCount);
  const std::set<FDBDatabase *> businessSet(business.begin(), business.end());
  ASSERT_EQ(businessSet.size(), businessCount);
  if (!name.empty()) expectBusynessInstances(name, businessCount);
  for (auto *database : business) trace.expectDatabaseRisky(database, true);

  // Concurrent first access must create exactly one additional safe DB. Its
  // creation follows every business DB, and it never joins their random pool.
  std::array<IKVEngine *, 8> controls{};
  std::vector<std::thread> callers;
  for (size_t index = 0; index < controls.size(); ++index) {
    callers.emplace_back([&, index] { controls[index] = &engine->controlEngine(); });
  }
  for (auto &caller : callers) caller.join();
  const auto all = trace.databases();
  ASSERT_EQ(all.size(), businessCount + 1);
  EXPECT_TRUE(std::equal(business.begin(), business.end(), all.begin()));
  auto *safeDatabase = all.back();
  EXPECT_FALSE(businessSet.contains(safeDatabase));
  for (auto *control : controls) ASSERT_EQ(control, controls.front());
  trace.expectDatabaseRisky(safeDatabase, false);

  // getControlDB validates its SKIP_GRV_CACHE default with one native probe.
  // Exclude that probe before observing the business workload's selections.
  const auto beforeBusiness = trace.transactions().size();
  for (size_t index = 0; index < 128; ++index) {
    // Both public business factories must stay on the ordinary pool. Cancel
    // and set materialize native transactions without depending on GRV latency
    // or committing any test data, including in the isolated multiclient test.
    if (index % 2) {
      auto transaction = engine->createReadonlyTransaction();
      ASSERT_TRUE(transaction);
      ASSERT_OK(folly::coro::blockingWait(transaction->cancel()));
    } else {
      auto transaction = engine->createReadWriteTransaction();
      ASSERT_TRUE(transaction);
      ASSERT_OK(folly::coro::blockingWait(transaction->set("control-engine/uncommitted", "value")));
    }
  }
  const auto afterBusiness = trace.transactions();
  ASSERT_EQ(afterBusiness.size(), beforeBusiness + 128);
  for (size_t index = beforeBusiness; index < afterBusiness.size(); ++index) {
    EXPECT_TRUE(businessSet.contains(afterBusiness[index].database));
    EXPECT_NE(afterBusiness[index].database, safeDatabase);
  }
  for (auto *database : business) {
    EXPECT_EQ(trace.transactionOptions(database, FDB_TR_OPTION_CAUSAL_READ_RISKY), 0);
    EXPECT_EQ(trace.transactionOptions(database, FDB_TR_OPTION_SKIP_GRV_CACHE), 0);
  }

  const auto beforeControl = afterBusiness.size();
  for (size_t index = 0; index < 16; ++index) {
    EXPECT_EQ(&engine->controlEngine(), controls.front());
    auto transaction = engine->controlEngine().createReadWriteTransaction();
    ASSERT_OK(folly::coro::blockingWait(transaction->set("control-engine/uncommitted", "control")));
  }
  const auto afterControl = trace.transactions();
  ASSERT_EQ(afterControl.size(), beforeControl + 16);
  for (size_t index = beforeControl; index < afterControl.size(); ++index)
    EXPECT_EQ(afterControl[index].database, safeDatabase);
  EXPECT_EQ(trace.databases(), all);
  EXPECT_EQ(trace.transactionOptions(safeDatabase, FDB_TR_OPTION_CAUSAL_READ_RISKY), 0);
  EXPECT_EQ(trace.transactionOptions(safeDatabase, FDB_TR_OPTION_USE_GRV_CACHE), 0);
  EXPECT_EQ(trace.transactionOptions(safeDatabase, FDB_TR_OPTION_SKIP_GRV_CACHE), beforeBusiness + 16);
  trace.expectDatabaseRisky(safeDatabase, false);
  trace.expectSuccess();
}

// Exercises the same protected move constructor used by tracked transactions.
class MovedFDBTransaction : public FDBTransaction {
 public:
  explicit MovedFDBTransaction(FDBTransaction &&other)
      : FDBTransaction(std::move(other)) {}
};

class TestFDBControlEngine : public FDBTestBase {};

TEST_F(TestFDBControlEngine, SingleBusinessDatabaseAndOneReusableControlDatabase) {
  fdb::FDBConfig config;
  config.set_clusterFile(std::getenv("FDB_UNITTEST_CLUSTER"));
  config.set_casual_read_risky(true);
  checkDatabasePool(config, 1);
}

TEST(FDBControlEngineIsolated, MultipleBusinessDatabasesPrecedeTheControlDatabase) {
  const auto *cluster = std::getenv("FDB_UNITTEST_CLUSTER");
  if (!cluster) GTEST_SKIP() << "FDB_UNITTEST_CLUSTER not set";
  Dl_info library{};
  auto createDatabase = dlsym(RTLD_NEXT, "fdb_create_database");
  if (!createDatabase || !dladdr(createDatabase, &library) || !library.dli_fname)
    GTEST_SKIP() << "Cannot locate the shared FDB client for the isolated multiclient test";

  fdb::FDBConfig config;
  config.set_clusterFile(cluster);
  config.set_casual_read_risky(true);
  config.set_enableMultipleClient(true);
  config.set_externalClientPath(library.dli_fname);
  config.set_multipleClientThreadNum(3);
  // External client configuration must precede setup_network. This suite does
  // not inherit SetupFDB, and the threadsafe child re-executes this test alone.
  GTEST_FLAG_SET(death_test_style, "threadsafe");
  EXPECT_EXIT(
      {
        // Network options are set once per process, so the busyness series are checked on
        // the same engine: one per business DB, which round-robin covers every client thread.
        checkDatabasePool(config, 3, "busyness_multiclient");
        std::_Exit(::testing::Test::HasFailure() ? 1 : 0);
      },
      ::testing::ExitedWithCode(0),
      "");
}

TEST_F(TestFDBControlEngine, BusinessRiskyDefaultStaysOnTheDatabaseDuringResetAndRetry) {
  fdb::FDBConfig config;
  config.set_clusterFile(std::getenv("FDB_UNITTEST_CLUSTER"));
  config.set_casual_read_risky(true);
  auto context = fdb::FDBContext::create(config);
  NativeTrace trace;
  auto database = context->getDB();
  ASSERT_EQ(trace.databases().size(), 1);
  auto *handle = trace.databases().front();
  FDBTransaction transaction{fdb::Transaction(database)};
  ASSERT_OK(folly::coro::blockingWait(transaction.getReadVersion()));
  transaction.reset();
  ASSERT_OK(folly::coro::blockingWait(transaction.getReadVersion()));
  ASSERT_TRUE(folly::coro::blockingWait(transaction.onError(1020 /* not_committed */)));
  ASSERT_OK(folly::coro::blockingWait(transaction.getReadVersion()));
  trace.expectDatabaseRisky(handle, true);
  EXPECT_EQ(trace.transactionOptions(handle, FDB_TR_OPTION_CAUSAL_READ_RISKY), 0);
  EXPECT_EQ(trace.transactionOptions(handle, FDB_TR_OPTION_SKIP_GRV_CACHE), 0);
  trace.expectSuccess();
}

TEST_F(TestFDBControlEngine, ControlDatabaseRemainsSafeAcrossLazyEagerMovesResetAndRetry) {
  fdb::FDBConfig config;
  config.set_clusterFile(std::getenv("FDB_UNITTEST_CLUSTER"));
  config.set_casual_read_risky(true);
  auto context = fdb::FDBContext::create(config);
  NativeTrace trace;
  auto database = std::make_shared<fdb::DB>(context->getControlDB());
  ASSERT_EQ(trace.databases().size(), 1);
  auto *handle = trace.databases().front();
  size_t expectedSkip = 1;  // getControlDB's option-validation probe.
  for (bool eager : {false, true}) {
    const auto before = trace.transactions().size();
    auto original = eager ? std::make_unique<FDBTransaction>(fdb::Transaction(*database))
                          : std::make_unique<FDBTransaction>(database);
    EXPECT_EQ(trace.transactions().size(), before + (eager ? 1 : 0));
    auto moved = std::make_unique<MovedFDBTransaction>(std::move(*original));
    original.reset();
    // The lazy move must not materialize a native transaction.
    EXPECT_EQ(trace.transactions().size(), before + (eager ? 1 : 0));
    ASSERT_OK(folly::coro::blockingWait(moved->getReadVersion()));
    EXPECT_EQ(trace.transactionOptions(handle, FDB_TR_OPTION_SKIP_GRV_CACHE), ++expectedSkip);
    moved->reset();
    EXPECT_EQ(trace.transactionOptions(handle, FDB_TR_OPTION_SKIP_GRV_CACHE), ++expectedSkip);
    ASSERT_TRUE(folly::coro::blockingWait(moved->onError(1020 /* not_committed */)));
    EXPECT_EQ(trace.transactionOptions(handle, FDB_TR_OPTION_SKIP_GRV_CACHE), ++expectedSkip);
    MovedFDBTransaction materialized(std::move(*moved));
    materialized.reset();
    EXPECT_EQ(trace.transactionOptions(handle, FDB_TR_OPTION_SKIP_GRV_CACHE), ++expectedSkip);
    ASSERT_OK(folly::coro::blockingWait(materialized.getReadVersion()));
    EXPECT_EQ(trace.transactions().size(), before + 1);
  }
  for (const auto &transaction : trace.transactions()) EXPECT_EQ(transaction.database, handle);
  trace.expectDatabaseRisky(handle, false);
  EXPECT_EQ(trace.transactionOptions(handle, FDB_TR_OPTION_CAUSAL_READ_RISKY), 0);
  EXPECT_EQ(trace.transactionOptions(handle, FDB_TR_OPTION_USE_GRV_CACHE), 0);
  trace.expectSuccess();
}

TEST_F(TestFDBControlEngine, NamedEngineReportsNetworkBusynessUnderAUniqueName) {
  fdb::FDBConfig config;
  config.set_clusterFile(std::getenv("FDB_UNITTEST_CLUSTER"));
  constexpr std::string_view kName = "busyness_test";

  auto unnamed = HybridKvEngine::fromFdb(config);
  auto memkv = HybridKvEngine::from(true, config, kName);
  EXPECT_TRUE(busynessSamples(kName).empty());

  auto first = HybridKvEngine::fromFdb(config, kName);
  expectBusynessInstances(kName, 1);
  // A duplicate name neither aborts nor adds a second series.
  auto duplicate = HybridKvEngine::fromFdb(config, kName);
  expectBusynessInstances(kName, 1);
  first.reset();
  EXPECT_TRUE(busynessSamples(kName).empty());
  // Destroying the reporter releases the name.
  auto reused = HybridKvEngine::fromFdb(config, kName);
  expectBusynessInstances(kName, 1);
}

TEST(FDBControlEngineMemKV, BusinessAndControlShareDataVersionsAndConflictFences) {
  auto engine = HybridKvEngine::fromMem();
  auto &control = engine->controlEngine();
  EXPECT_EQ(&control, &engine->controlEngine());
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto business = engine->createReadWriteTransaction();
    CO_ASSERT_OK(co_await business->set("shared", "business"));
    CO_ASSERT_OK(co_await business->commit());
    auto controlRead = control.createReadonlyTransaction();
    const auto first = co_await controlRead->get("shared");
    CO_ASSERT_OK(first);
    EXPECT_EQ(*first, std::optional<String>("business"));

    auto controlWrite = control.createReadWriteTransaction();
    CO_ASSERT_OK(co_await controlWrite->set("shared", "control"));
    CO_ASSERT_OK(co_await controlWrite->commit());
    auto oldBusiness = engine->createReadWriteTransaction();
    const auto second = co_await oldBusiness->get("shared");
    CO_ASSERT_OK(second);
    EXPECT_EQ(*second, std::optional<String>("control"));
    const auto version = co_await oldBusiness->getReadVersion();
    CO_ASSERT_OK(version);
    EXPECT_EQ(*version, controlWrite->getCommittedVersion());

    auto barrier = control.createReadWriteTransaction();
    CO_ASSERT_OK(co_await barrier->addWriteConflictRange("shared", TransactionHelper::keyAfter("shared")));
    CO_ASSERT_OK(co_await barrier->commit());
    CO_ASSERT_OK(co_await oldBusiness->set("another", "must-conflict"));
    CO_ASSERT_ERROR(co_await oldBusiness->commit(), TransactionCode::kConflict);
  }());
}
}  // namespace
}  // namespace hf3fs::kv
