#pragma once

#include <folly/logging/xlog.h>

#include "meta_cache_directory/client/ControlView.h"
#include "meta_cache_directory/client/Directory.h"
#include "meta_cache_directory/client/DirectoryController.h"
#include "meta_cache_directory/client/ReadSessions.h"
#include "meta_cache_directory/client/Validator.h"
#include "meta_cache_directory/client/Writer.h"

namespace hf3fs::meta_cache_directory::client {

// Everything a process needs to take part in the cache protocol, with one
// lifecycle: control view, RPC/RDMA directory, failure controller, writer and
// validator. `controlEngine` must provide safe, fresh read versions: Meta uses
// HybridKvEngine::controlEngine(), whose FDB database has causal_read_risky off.
// MemKV uses the same store as business transactions. ControlStore also uses
// this engine for lifecycle transitions and recovery fences; it must outlive
// this object, together with `rpc` and `config`.
class CacheClient {
 public:
  struct Config : ConfigBase<Config> {
    CONFIG_OBJ(directory, RpcDirectory::Config);
    CONFIG_OBJ(controller, DirectoryController::Config);
    CONFIG_OBJ(writer, Writer::Config);
  };

  CacheClient(kv::IKVEngine &controlEngine, net::Client &rpc, const Config &config)
      : store_(controlEngine),
        view_(store_),
        directory_(rpc, config.directory()),
        controller_(store_, directory_, view_, config.controller()),
        writer_(directory_, view_, config.writer()),
        validator_(directory_, view_),
        readSessions_(directory_, view_) {
    // `config` outlives this object, and with it every refresh.
    view_.requireBypassWhen([&config] { return config.writer().unsafe_skip_bypass_write_fences(); });
  }
  // Callers must co_await stop() first.
  ~CacheClient() { XLOGF_IF(DFATAL, started_, "CacheClient destroyed without stop()"); }

  // Takes the first control snapshot synchronously so permits exist before the
  // first transaction, then starts the refresh/controller.
  CoTryTask<void> start(CPUExecutorGroup &executor) {
    if (started_) co_return Void{};
    if (stopped_) co_return makeError(StatusCode::kInvalidConfig, "cache client is stopped");
    CO_RETURN_ON_ERROR(co_await view_.refresh());
    if (!view_.start(executor) || !controller_.start(executor)) {
      co_await view_.stop();
      co_await controller_.stop();
      co_return makeError(StatusCode::kInvalidConfig, "cache client components refused to start");
    }
    started_ = true;
    co_return Void{};
  }

  CoTask<void> stop() {
    if (!started_) co_return;
    started_ = false;
    stopped_ = true;
    // Drain accepted writers while their directory and permits are still alive.
    co_await writer_.stop();
    co_await controller_.stop();
    co_await view_.stop();
  }

  Writer &writer() { return writer_; }
  Validator &validator() { return validator_; }
  ReadSessionClient &readSessions() { return readSessions_; }

 private:
  ControlStore store_;
  ControlView view_;
  RpcDirectory directory_;
  DirectoryController controller_;
  Writer writer_;
  Validator validator_;
  ReadSessionClient readSessions_;
  bool started_ = false;
  bool stopped_ = false;
};

}  // namespace hf3fs::meta_cache_directory::client
