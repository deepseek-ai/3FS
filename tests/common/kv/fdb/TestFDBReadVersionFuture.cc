#include <array>
#include <atomic>
#include <boost/thread/barrier.hpp>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <dlfcn.h>
#include <folly/CancellationToken.h>
#include <folly/executors/ManualExecutor.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "FDBTestBase.h"
#include "common/utils/Uuid.h"
#include "fdb/FDBTransaction.h"
#include "tests/GtestHelpers.h"

namespace {
template <typename Fn>
Fn nativeReadVersionSymbol(const char *name) {
  auto symbol = dlsym(RTLD_NEXT, name);
  if (!symbol) std::abort();
  return reinterpret_cast<Fn>(symbol);
}

struct DeferredReadVersionCallback {
  FDBFuture *future;
  FDBCallback callback;
  void *context;
};

struct ReadVersionTraceState {
  struct Pin {
    size_t callbacks = 0;
    bool destroyRequested = false;
  };
  std::atomic_bool enabled{false};
  std::mutex mutex;
  std::condition_variable changed;
  size_t calls = 0;
  size_t callbackCalls = 0;
  size_t deliveredCallbacks = 0;
  fdb_error_t nextCallbackError = 0;
  bool holdCallbacks = false;
  std::unordered_set<FDBFuture *> futures;
  std::vector<DeferredReadVersionCallback> callbacks;
  std::unordered_map<FDBFuture *, Pin> pins;
};

ReadVersionTraceState &readVersionTraceState() {
  // The FDB network may outlive test globals. Disabled hooks only forward.
  static auto *state = new ReadVersionTraceState;
  return *state;
}

void deliverReadVersionCallback(FDBFuture *future, void *context) {
  std::unique_ptr<DeferredReadVersionCallback> entry(static_cast<DeferredReadVersionCallback *>(context));
  entry->callback(future, entry->context);

  bool destroy = false;
  auto &state = readVersionTraceState();
  {
    std::lock_guard lock(state.mutex);
    auto &pin = state.pins.at(future);
    if (--pin.callbacks == 0) {
      destroy = pin.destroyRequested;
      state.pins.erase(future);
      if (destroy) state.futures.erase(future);
    }
    ++state.deliveredCallbacks;
    state.changed.notify_all();
  }
  if (destroy) {
    static const auto native = nativeReadVersionSymbol<decltype(&::fdb_future_destroy)>("fdb_future_destroy");
    native(future);
  }
}

class ReadVersionTrace {
 public:
  explicit ReadVersionTrace(bool holdCallbacks = false) {
    auto &state = readVersionTraceState();
    std::lock_guard lock(state.mutex);
    EXPECT_FALSE(state.enabled.load());
    state.calls = 0;
    state.callbackCalls = 0;
    state.deliveredCallbacks = 0;
    state.nextCallbackError = 0;
    state.holdCallbacks = holdCallbacks;
    state.futures.clear();
    state.callbacks.clear();
    EXPECT_TRUE(state.pins.empty());
    state.enabled.store(true);
  }

  ~ReadVersionTrace() {
    releaseCallbacks();
    auto &state = readVersionTraceState();
    std::unique_lock lock(state.mutex);
    EXPECT_TRUE(state.changed.wait_for(lock, std::chrono::seconds(10), [&] { return state.pins.empty(); }));
    state.enabled.store(false);
    state.futures.clear();
  }

  size_t callbackCalls() const {
    auto &state = readVersionTraceState();
    std::lock_guard lock(state.mutex);
    return state.callbackCalls;
  }

  void failNextCallback(fdb_error_t error) {
    auto &state = readVersionTraceState();
    std::lock_guard lock(state.mutex);
    state.nextCallbackError = error;
  }

  size_t calls() const {
    auto &state = readVersionTraceState();
    std::lock_guard lock(state.mutex);
    return state.calls;
  }

  size_t heldCallbacks() const {
    auto &state = readVersionTraceState();
    std::lock_guard lock(state.mutex);
    return state.callbacks.size();
  }

  bool waitForDeliveredCallbacks(size_t count) const {
    auto &state = readVersionTraceState();
    std::unique_lock lock(state.mutex);
    return state.changed.wait_for(lock, std::chrono::seconds(10), [&] { return state.deliveredCallbacks >= count; });
  }

  void releaseOldestCallback() {
    std::optional<DeferredReadVersionCallback> callback;
    auto &state = readVersionTraceState();
    {
      std::lock_guard lock(state.mutex);
      if (!state.callbacks.empty()) {
        callback = state.callbacks.front();
        state.callbacks.erase(state.callbacks.begin());
      }
    }
    ASSERT_TRUE(callback.has_value());
    release(*callback);
  }

  void releaseCallbacks() {
    std::vector<DeferredReadVersionCallback> callbacks;
    auto &state = readVersionTraceState();
    {
      std::lock_guard lock(state.mutex);
      state.holdCallbacks = false;
      callbacks.swap(state.callbacks);
    }
    // FDB may invoke a ready callback synchronously; never hold the trace lock.
    for (const auto &entry : callbacks) release(entry);
  }

 private:
  static void release(const DeferredReadVersionCallback &entry) {
    static const auto native = nativeReadVersionSymbol<decltype(&::fdb_future_set_callback)>("fdb_future_set_callback");
    EXPECT_EQ(native(entry.future, deliverReadVersionCallback, new DeferredReadVersionCallback(entry)), 0);
  }
};
}  // namespace

// Count actual C API requests. GRV still runs in the real FDB client: holding
// its callback registrations only makes pending-waiter tests deterministic.
extern "C" FDBFuture *fdb_transaction_get_read_version(FDBTransaction *transaction) {
  static const auto native =
      nativeReadVersionSymbol<decltype(&::fdb_transaction_get_read_version)>("fdb_transaction_get_read_version");
  auto *future = native(transaction);
  auto &state = readVersionTraceState();
  if (state.enabled.load()) {
    std::lock_guard lock(state.mutex);
    if (state.enabled.load()) {
      ++state.calls;
      state.futures.insert(future);
    }
  }
  return future;
}

extern "C" void fdb_future_destroy(FDBFuture *future) {
  auto &state = readVersionTraceState();
  if (state.enabled.load()) {
    std::lock_guard lock(state.mutex);
    if (state.enabled.load()) {
      if (auto pin = state.pins.find(future); pin != state.pins.end()) {
        // Holding registration artificially extends a callback's borrowed
        // native handle. Keep it alive only until the last delayed callback
        // returns; production destruction still happens exactly once.
        pin->second.destroyRequested = true;
        return;
      }
      state.futures.erase(future);
    }
  }
  static const auto native = nativeReadVersionSymbol<decltype(&::fdb_future_destroy)>("fdb_future_destroy");
  native(future);
}

extern "C" fdb_error_t fdb_future_set_callback(FDBFuture *future, FDBCallback callback, void *context) {
  auto &state = readVersionTraceState();
  if (state.enabled.load()) {
    std::lock_guard lock(state.mutex);
    if (state.enabled.load() && state.futures.contains(future)) {
      ++state.callbackCalls;
      if (state.nextCallbackError) {
        const auto error = state.nextCallbackError;
        state.nextCallbackError = 0;
        return error;
      }
      if (state.holdCallbacks) {
        ++state.pins[future].callbacks;
        state.callbacks.push_back({future, callback, context});
        return 0;
      }
    }
  }
  static const auto native = nativeReadVersionSymbol<decltype(&::fdb_future_set_callback)>("fdb_future_set_callback");
  return native(future, callback, context);
}

namespace hf3fs::kv {
class TestFDBReadVersionFuture : public FDBTestBase {
 protected:
  std::shared_ptr<fdb::DB> takeDB() { return std::make_shared<fdb::DB>(std::move(db_)); }
};

TEST_F(TestFDBReadVersionFuture, ConcurrentExplicitRequestsShareOneNativeFuture) {
  FDBTransaction txn(takeDB());
  ReadVersionTrace trace(/*holdCallbacks=*/true);
  constexpr size_t count = 8;
  boost::barrier start(count);
  boost::barrier waiting(count + 1);
  std::array<int64_t, count> versions{};
  std::vector<std::thread> workers;
  for (size_t index = 0; index < count; ++index) {
    workers.emplace_back([&, index] {
      folly::ManualExecutor executor;
      start.wait();
      auto future = txn.getReadVersion().scheduleOn(&executor).start();
      executor.drain();
      EXPECT_FALSE(future.isReady());
      waiting.wait();
      while (!future.isReady()) executor.makeProgress();
      auto result = std::move(future).get();
      EXPECT_TRUE(result);
      if (result) versions[index] = *result;
    });
  }
  // All eight calls have run and suspended before the shared result is posted.
  waiting.wait();
  EXPECT_EQ(trace.calls(), 1);
  EXPECT_EQ(trace.callbackCalls(), 1);
  EXPECT_EQ(trace.heldCallbacks(), 1);
  trace.releaseCallbacks();
  for (auto &worker : workers) worker.join();
  EXPECT_GT(versions[0], 0);
  for (auto version : versions) EXPECT_EQ(version, versions[0]);
  EXPECT_EQ(trace.calls(), 1);
  EXPECT_EQ(trace.callbackCalls(), 1);
}

TEST_F(TestFDBReadVersionFuture, ReadsWithoutPrefetchDoNotRequestReadVersion) {
  FDBTransaction txn(takeDB());
  ReadVersionTrace trace;
  const String key = "unittest.lazy.read-version.no-prefetch";
  ASSERT_OK(folly::coro::blockingWait(txn.snapshotGet(key)));
  ASSERT_OK(folly::coro::blockingWait(txn.snapshotGetRange({key, true}, {key, true}, 1)));
  EXPECT_EQ(trace.calls(), 0);
  EXPECT_EQ(trace.callbackCalls(), 0);
  // An explicit request still starts one shared request for the attempt.
  auto version = folly::coro::blockingWait(txn.getReadVersion());
  ASSERT_OK(version);
  ASSERT_RESULT_EQ(*version, folly::coro::blockingWait(txn.getReadVersion()));
  EXPECT_EQ(trace.calls(), 1);
  EXPECT_EQ(trace.callbackCalls(), 1);
}

TEST_F(TestFDBReadVersionFuture, PrefetchWaitersShareFutureAndCancellationIsIndependent) {
  FDBTransaction txn(takeDB());
  txn.prefetchReadVersionOnRead();
  folly::ManualExecutor executor;
  ReadVersionTrace trace(/*holdCallbacks=*/true);
  ASSERT_OK(folly::coro::blockingWait(txn.snapshotGet("unittest.lazy.read-version.pending")));
  ASSERT_EQ(trace.calls(), 1);
  ASSERT_EQ(trace.callbackCalls(), 1);
  ASSERT_EQ(trace.heldCallbacks(), 1);

  folly::CancellationSource cancellation;
  auto first =
      folly::coro::co_withCancellation(cancellation.getToken(), txn.getReadVersion()).scheduleOn(&executor).start();
  auto second = txn.getReadVersion().scheduleOn(&executor).start();
  executor.drain();
  EXPECT_FALSE(first.isReady());
  EXPECT_FALSE(second.isReady());
  EXPECT_EQ(trace.heldCallbacks(), 1);
  EXPECT_EQ(trace.calls(), 1);
  EXPECT_EQ(trace.callbackCalls(), 1);

  cancellation.requestCancellation();
  executor.drain();
  const bool canceledBeforeCallback = first.isReady();
  EXPECT_TRUE(canceledBeforeCallback);
  if (canceledBeforeCallback) EXPECT_THROW(std::move(first).get(), folly::OperationCancelled);
  EXPECT_FALSE(second.isReady());
  EXPECT_EQ(trace.calls(), 1);

  // The canceled coroutine is gone before the shared FDB callback is delivered.
  // Cancellation must not complete or cancel the result used by other waiters.
  trace.releaseCallbacks();
  while (!second.isReady()) executor.makeProgress();
  auto result = std::move(second).get();
  if (!canceledBeforeCallback) {
    while (!first.isReady()) executor.makeProgress();
    EXPECT_THROW(std::move(first).get(), folly::OperationCancelled);
  }
  ASSERT_OK(result);
  ASSERT_RESULT_EQ(*result, folly::coro::blockingWait(txn.getReadVersion()));
  EXPECT_EQ(trace.calls(), 1);
  EXPECT_EQ(trace.callbackCalls(), 1);
}

TEST_F(TestFDBReadVersionFuture, ResetAndRetryRefreshSnapshotWithOneNativeFuturePerAttempt) {
  auto db = takeDB();
  const auto key = "unittest.lazy.read-version." + Uuid::random().toHexString();
  FDBTransaction reader(db);
  reader.prefetchReadVersionOnRead();
  ReadVersionTrace trace;
  auto initial = folly::coro::blockingWait(reader.snapshotGet(key));
  ASSERT_OK(initial);
  ASSERT_FALSE(initial->has_value());
  auto previousVersion = folly::coro::blockingWait(reader.getReadVersion());
  ASSERT_OK(previousVersion);
  EXPECT_EQ(trace.calls(), 1);
  EXPECT_EQ(trace.callbackCalls(), 1);

  for (bool retry : {false, true}) {
    SCOPED_TRACE(retry);
    const String value = retry ? "after-retry" : "after-reset";
    FDBTransaction writer(db);
    ASSERT_OK(folly::coro::blockingWait(writer.set(key, value)));
    ASSERT_OK(folly::coro::blockingWait(writer.commit()));
    auto committedVersion = writer.getCommittedVersionResult();
    ASSERT_OK(committedVersion);
    ASSERT_GT(*committedVersion, *previousVersion);

    ASSERT_RESULT_EQ(*previousVersion, folly::coro::blockingWait(reader.getReadVersion()));
    if (retry) {
      ASSERT_TRUE(folly::coro::blockingWait(reader.onError(1020)));  // not_committed
    } else {
      reader.reset();
    }
    const size_t previousAttempts = retry ? 2 : 1;
    EXPECT_EQ(trace.calls(), previousAttempts);
    EXPECT_EQ(trace.callbackCalls(), previousAttempts);
    auto loaded = folly::coro::blockingWait(reader.snapshotGet(key));
    ASSERT_OK(loaded);
    ASSERT_EQ(*loaded, std::optional<String>{value});
    // The opt-in outlives reset and retry: the read already started the request.
    EXPECT_EQ(trace.calls(), previousAttempts + 1);
    auto version = folly::coro::blockingWait(reader.getReadVersion());
    ASSERT_OK(version);
    EXPECT_GE(*version, *committedVersion);
    EXPECT_GT(*version, *previousVersion);
    ASSERT_RESULT_EQ(*version, folly::coro::blockingWait(reader.getReadVersion()));
    EXPECT_EQ(trace.calls(), previousAttempts + 1);
    EXPECT_EQ(trace.callbackCalls(), previousAttempts + 1);
    previousVersion = std::move(version);
  }

  FDBTransaction cleanup(db);
  ASSERT_OK(folly::coro::blockingWait(cleanup.clear(key)));
  ASSERT_OK(folly::coro::blockingWait(cleanup.commit()));
}

TEST_F(TestFDBReadVersionFuture, CallbackRegistrationErrorIsSharedUntilReset) {
  FDBTransaction txn(takeDB());
  ReadVersionTrace trace;
  constexpr fdb_error_t callbackError = 2000;  // invalid_operation
  trace.failNextCallback(callbackError);
  for (size_t request = 0; request < 3; ++request) {
    ASSERT_ERROR(folly::coro::blockingWait(txn.getReadVersion()), TransactionCode::kFailed);
    EXPECT_EQ(txn.errcode(), callbackError);
    EXPECT_EQ(trace.calls(), 1);
    EXPECT_EQ(trace.callbackCalls(), 1);
  }
  txn.reset();
  auto version = folly::coro::blockingWait(txn.getReadVersion());
  ASSERT_OK(version);
  ASSERT_RESULT_EQ(*version, folly::coro::blockingWait(txn.getReadVersion()));
  EXPECT_EQ(trace.calls(), 2);
  EXPECT_EQ(trace.callbackCalls(), 2);
}

TEST_F(TestFDBReadVersionFuture, LateCallbackFromResetCannotCompleteTheNewAttempt) {
  auto db = takeDB();
  FDBTransaction txn(db);
  txn.prefetchReadVersionOnRead();
  folly::ManualExecutor executor;
  ReadVersionTrace trace(/*holdCallbacks=*/true);
  const auto key = "unittest.lazy.read-version.reset." + Uuid::random().toHexString();
  ASSERT_OK(folly::coro::blockingWait(txn.snapshotGet(key)));
  ASSERT_EQ(trace.heldCallbacks(), 1);
  txn.reset();

  FDBTransaction writer(db);
  ASSERT_OK(folly::coro::blockingWait(writer.set(key, "new")));
  ASSERT_OK(folly::coro::blockingWait(writer.commit()));
  auto committedVersion = writer.getCommittedVersionResult();
  ASSERT_OK(committedVersion);
  auto loaded = folly::coro::blockingWait(txn.snapshotGet(key));
  ASSERT_OK(loaded);
  ASSERT_EQ(*loaded, std::optional<String>{"new"});
  ASSERT_EQ(trace.calls(), 2);
  ASSERT_EQ(trace.callbackCalls(), 2);
  ASSERT_EQ(trace.heldCallbacks(), 2);

  auto current = txn.getReadVersion().scheduleOn(&executor).start();
  executor.drain();
  EXPECT_FALSE(current.isReady());
  trace.releaseOldestCallback();
  EXPECT_TRUE(trace.waitForDeliveredCallbacks(1));
  executor.drain();
  EXPECT_FALSE(current.isReady());

  trace.releaseCallbacks();
  while (!current.isReady()) executor.makeProgress();
  auto version = std::move(current).get();
  ASSERT_OK(version);
  EXPECT_GE(*version, *committedVersion);
  ASSERT_RESULT_EQ(*version, folly::coro::blockingWait(txn.getReadVersion()));
  EXPECT_EQ(trace.calls(), 2);
  EXPECT_EQ(trace.callbackCalls(), 2);
  FDBTransaction cleanup(db);
  ASSERT_OK(folly::coro::blockingWait(cleanup.clear(key)));
  ASSERT_OK(folly::coro::blockingWait(cleanup.commit()));
}

TEST_F(TestFDBReadVersionFuture, CallbackCanArriveAfterTransactionDestruction) {
  auto txn = std::make_unique<FDBTransaction>(takeDB());
  txn->prefetchReadVersionOnRead();
  ReadVersionTrace trace(/*holdCallbacks=*/true);
  ASSERT_OK(folly::coro::blockingWait(txn->snapshotGet("unittest.lazy.read-version.destroy")));
  ASSERT_EQ(trace.heldCallbacks(), 1);
  txn.reset();
  trace.releaseCallbacks();
  EXPECT_TRUE(trace.waitForDeliveredCallbacks(1));
  EXPECT_EQ(trace.calls(), 1);
  EXPECT_EQ(trace.callbackCalls(), 1);
}
}  // namespace hf3fs::kv
