#pragma once

#include <memory>

#include "FDB.h"
#include "FDBConfig.h"
#include "common/utils/ConfigBase.h"

namespace hf3fs::kv::fdb {
// Scopes the process-wide FDB network to main. Declare the only one first in
// main, in every executable that uses FDB. Contexts can only be created while
// it is alive; destroying it stops and joins the network thread for good, after
// everything declared later in main, and thus every FDB user, is gone.
//
// FDB keeps lazily initialized statics that its network thread still uses while
// stopping, so the stop must precede static destruction: an atexit handler or a
// static destructor is too late.
class FDBNetworkGuard {
 public:
  FDBNetworkGuard();
  ~FDBNetworkGuard() { stop(); }
  FDBNetworkGuard(const FDBNetworkGuard &) = delete;
  FDBNetworkGuard &operator=(const FDBNetworkGuard &) = delete;

  // What the destructor does. exit() skips the guard, so a path that leaves
  // through exit() after using FDB calls this first.
  static void stop();
};

// FDBContext applies one FDBConfig to the network shared by all contexts. The
// first context starts the network; releasing the last one leaves it running.
class FDBContext {
 public:
  static std::shared_ptr<FDBContext> create(const FDBConfig &config);

  ~FDBContext();

  DB getDB() const;
  // Shares this context's database configuration and client threads. Only this
  // handle omits risky reads and requires uncached GRV for its transactions.
  DB getControlDB() const;

  int64_t maxDbCount() const { return config_.enableMultipleClient() ? config_.multipleClientThreadNum() : 1; }

 private:
  explicit FDBContext(const FDBConfig &config);
  DB getDBImpl(bool control) const;
  FDBConfig config_;  // don't support hot update config
};
}  // namespace hf3fs::kv::fdb
