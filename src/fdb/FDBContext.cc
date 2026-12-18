#include "FDBContext.h"

#include <boost/core/ignore_unused.hpp>
#include <fmt/core.h>
#include <folly/logging/xlog.h>
#include <memory>
#include <mutex>
#include <utility>

#include "common/utils/String.h"
#include "foundationdb/fdb_c_options.g.h"

DECLARE_bool(in_unittest_env);

namespace hf3fs::kv::fdb {

#define CHECK_FDB_COND(condition, ...) XLOGF_IF(FATAL, !(condition), "FoundationDB error. " __VA_ARGS__)

#define CHECK_FDB_ERR(err, msg, ...) \
  XLOGF_IF(FATAL, (err) != 0, "FoundationDB error: {}. " msg, DB::errorMsg(err), #__VA_ARGS__)

#define CHECK_FDB_OP(cmd, ...)        \
  do {                                \
    auto err = (cmd);                 \
    CHECK_FDB_ERR(err, #__VA_ARGS__); \
  } while (false)

enum class NetworkState { Unguarded, Guarded, Stopped };

static std::once_flag gSelectVersionOnce;
static std::once_flag gStartNetworkOnce;
static std::mutex gNetworkMutex;  // Protects everything below.
static NetworkState gNetworkState = NetworkState::Unguarded;
static int64_t gNumContexts = 0;
static std::thread gNetworkThread;

static void selectAPIVersion() {
  XLOGF(CRITICAL, "Using API version: {}", FDB_API_VERSION);
  CHECK_FDB_OP(DB::selectAPIVersion(FDB_API_VERSION), "Failed to set API Version = {}.", FDB_API_VERSION);
}

static void setupNetwork() {
  CHECK_FDB_OP(DB::setupNetwork(), "Failed to setup network thread.");
  XLOGF(CRITICAL, "Starting fdb network thread");
  gNetworkThread = std::thread([] {
    pthread_setname_np(pthread_self(), "fdb_net");
    DB::runNetwork();
  });
}

FDBNetworkGuard::FDBNetworkGuard() {
  std::lock_guard lock(gNetworkMutex);
  CHECK_FDB_COND(gNetworkState == NetworkState::Unguarded, "A process declares only one FDBNetworkGuard.");
  gNetworkState = NetworkState::Guarded;
}

void FDBNetworkGuard::stop() {
  std::lock_guard lock(gNetworkMutex);
  if (std::exchange(gNetworkState, NetworkState::Stopped) == NetworkState::Stopped) return;
  CHECK_FDB_COND(gNumContexts == 0, "Cannot stop the network with {} live FDBContext", gNumContexts);
  if (gNetworkThread.joinable()) {
    XLOGF(INFO, "Stopping fdb network thread");
    CHECK_FDB_OP(DB::stopNetwork(), "Failed to stop network thread.");
    gNetworkThread.join();
  }
}

std::shared_ptr<FDBContext> FDBContext::create(const FDBConfig &config) {
  auto context = std::shared_ptr<FDBContext>(new FDBContext(config));
  return context;
}

FDBContext::FDBContext(const FDBConfig &config)
    : config_(config) {
  std::lock_guard lock(gNetworkMutex);
  CHECK_FDB_COND(gNetworkState == NetworkState::Guarded,
                 "FDBContext needs a live FDBNetworkGuard, declare one first in main.");
  std::call_once(gSelectVersionOnce, selectAPIVersion);

  if (config_.enableMultipleClient()) {
    XLOGF(INFO, "FoundationDB: enable externalClientDir");
    const String &externalDir = config_.externalClientDir();
    const String &externalPath = config_.externalClientPath();
    CHECK_FDB_COND((!externalDir.empty() || !externalPath.empty()),
                   "'externalClientDir' or 'externalClientPath' should not be empty when 'enableMultipleClient'.");

    // CHECK_FDB_OP(DB::setNetworkOption(FDB_NET_OPTION_DISABLE_LOCAL_CLIENT), "Failed to disable local client.");
    if (!externalPath.empty()) {
      CHECK_FDB_OP(DB::setNetworkOption(FDB_NET_OPTION_EXTERNAL_CLIENT_LIBRARY, externalPath),
                   "Failed to set FDB_NET_OPTION_EXTERNAL_CLIENT_LIBRARY = {}.",
                   externalPath);
    } else {
      CHECK_FDB_OP(DB::setNetworkOption(FDB_NET_OPTION_EXTERNAL_CLIENT_DIRECTORY, externalDir),
                   "Failed to set FDB_NET_OPTION_EXTERNAL_CLIENT_DIRECTORY = {}.",
                   externalDir);
    }

    auto threadCnt = config_.multipleClientThreadNum();
    auto threadCntOption = std::string_view{reinterpret_cast<const char *>(&threadCnt), sizeof(threadCnt)};
    CHECK_FDB_OP(DB::setNetworkOption(FDB_NET_OPTION_CLIENT_THREADS_PER_VERSION, threadCntOption),
                 "Failed to set FDB_NET_OPTION_CLIENT_THREADS_PER_VERSION = {}.",
                 threadCnt);

    CHECK_FDB_OP(DB::setNetworkOption(FDB_NET_OPTION_CALLBACKS_ON_EXTERNAL_THREADS),
                 "Failed to set FDB_NET_OPTION_CALLBACKS_ON_EXTERNAL_THREADS.");
  }

  if (!config_.trace_file().empty()) {
    CHECK_FDB_OP(DB::setNetworkOption(FDB_NET_OPTION_TRACE_ENABLE, config_.trace_file()),
                 "Failed to set FDB_NET_OPTION_TRACE_ENABLE to {}",
                 config_.trace_file());
    CHECK_FDB_OP(DB::setNetworkOption(FDB_NET_OPTION_TRACE_FORMAT, config_.trace_format()),
                 "Failed to set FDB_NET_OPTION_TRACE_FORMAT to {}",
                 config_.trace_format());
  }

  if (!config_.default_backoff_seconds() && config_.default_backoff()) {
    CHECK_FDB_OP(
        DB::setNetworkOption(FDB_NET_OPTION_KNOB, fmt::format("default_backoff={}", config_.default_backoff())),
        "Failed to set DEFAULT_BACKOFF to {}",
        config_.default_backoff());
  }

  if (config_.value_size_limit()) {
    CHECK_FDB_OP(
        DB::setNetworkOption(FDB_NET_OPTION_KNOB, fmt::format("value_size_limit={}", config_.value_size_limit())),
        "Failed to set VALUE_SIZE_LIMIT to {}",
        config_.value_size_limit());
  }

  // Network knobs must be configured before starting the FDB network.
  auto setKnob = [](std::string_view name, auto value) {
    CHECK_FDB_OP(DB::setNetworkOption(FDB_NET_OPTION_KNOB, fmt::format("{}={}", name, value)),
                 "Failed to set FDB knob {}",
                 name);
  };
  if (config_.default_backoff_seconds()) setKnob("default_backoff", *config_.default_backoff_seconds());
  if (config_.busy_wait_threshold()) setKnob("busy_wait_threshold", *config_.busy_wait_threshold());
  if (config_.grv_batch_timeout()) setKnob("grv_batch_timeout", *config_.grv_batch_timeout());
  if (config_.second_request_budget_growth())
    setKnob("second_request_budget_growth", *config_.second_request_budget_growth());
  if (config_.second_request_max_budget()) setKnob("second_request_max_budget", *config_.second_request_max_budget());
  if (config_.base_second_request_time()) setKnob("base_second_request_time", *config_.base_second_request_time());
  if (config_.reply_byte_limit()) setKnob("reply_byte_limit", *config_.reply_byte_limit());

  std::call_once(gStartNetworkOnce, setupNetwork);
  gNumContexts++;
}

FDBContext::~FDBContext() {
  std::lock_guard lock(gNetworkMutex);
  auto numContexts = --gNumContexts;
  XLOGF_IF(FATAL, numContexts < 0, "Num of FDBContext is negative: {}", numContexts);
}

DB FDBContext::getDB() const { return getDBImpl(false); }

DB FDBContext::getControlDB() const { return getDBImpl(true); }

DB FDBContext::getDBImpl(bool control) const {
  DB db(config_.clusterFile(), config_.readonly());
  CHECK_FDB_ERR(db.error(), "Failed to get fdb::DB instance.");
  if (!control && config_.casual_read_risky()) {
    CHECK_FDB_ERR(db.setOption(FDB_DB_OPTION_TRANSACTION_CAUSAL_READ_RISKY),
                  "Failed to set FDB_DB_OPTION_TRANSACTION_CAUSAL_READ_RISKY");
  }
  auto setIntOption = [&](FDBDatabaseOption option, int64_t value) {
    CHECK_FDB_ERR(db.setOption(option, {reinterpret_cast<const char *>(&value), sizeof(value)}),
                  "Failed to set FDB database option {}",
                  static_cast<int>(option));
  };
  setIntOption(FDB_DB_OPTION_LOCATION_CACHE_SIZE, config_.location_cache_size());
  if (config_.max_watches()) setIntOption(FDB_DB_OPTION_MAX_WATCHES, *config_.max_watches());
  if (config_.transaction_size_limit())
    setIntOption(FDB_DB_OPTION_TRANSACTION_SIZE_LIMIT, *config_.transaction_size_limit());
  if (config_.transaction_max_retry_delay_ms())
    setIntOption(FDB_DB_OPTION_TRANSACTION_MAX_RETRY_DELAY, *config_.transaction_max_retry_delay_ms());
  if (config_.datacenter_id())
    CHECK_FDB_ERR(db.setOption(FDB_DB_OPTION_DATACENTER_ID, *config_.datacenter_id()), "Failed to set datacenter ID");
  if (config_.machine_id())
    CHECK_FDB_ERR(db.setOption(FDB_DB_OPTION_MACHINE_ID, *config_.machine_id()), "Failed to set machine ID");

  // FDB exposes no database-level defaults for these transaction options.
  TransactionOptions options;
  if (config_.causal_write_risky().value_or(false)) options.push_back(FDB_TR_OPTION_CAUSAL_WRITE_RISKY);
  if (config_.transaction_priority() == "batch") options.push_back(FDB_TR_OPTION_PRIORITY_BATCH);
  if (config_.transaction_priority() == "system_immediate") options.push_back(FDB_TR_OPTION_PRIORITY_SYSTEM_IMMEDIATE);
  // Control permits must not be renewed from a cached read version. Keeping
  // this on the control handle also preserves it across reset and onError.
  if (control) options.push_back(FDB_TR_OPTION_SKIP_GRV_CACHE);
  if (!options.empty()) {
    db.setTransactionOptions(std::move(options));
    Transaction probe(db);
    CHECK_FDB_ERR(probe.error(), "Configured transaction options are not supported by this FDB client");
  }
  return db;
}

#undef CHECK_FDB_OP
#undef CHECK_FDB_COND
}  // namespace hf3fs::kv::fdb
