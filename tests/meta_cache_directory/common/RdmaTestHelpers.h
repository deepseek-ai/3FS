#pragma once

#include "common/net/IfAddrs.h"
#include "common/net/Server.h"
#include "common/net/ib/IBDevice.h"
#include "common/utils/Result.h"

namespace hf3fs::meta_cache_directory::test {

// The RDMA environment of a test process: the IB stack (started here if no one
// else did) and the Ethernet interface the directory listens on. Fixtures that
// tolerate missing hardware skip on a failed start(); fixtures that require it
// assert.
class RdmaTestEnvironment {
 public:
  RdmaTestEnvironment() = default;
  ~RdmaTestEnvironment() { stop(); }
  RdmaTestEnvironment(const RdmaTestEnvironment &) = delete;
  RdmaTestEnvironment &operator=(const RdmaTestEnvironment &) = delete;

  Result<Void> start() {
    if (!net::IBManager::initialized()) {
      auto started = net::IBManager::start(net::IBConfig{});
      if (!started) return makeError(started.error().code(), "RDMA is unavailable: " + started.error().describe());
      ownsIb_ = true;
    }
    auto interfaces = net::IfAddrs::load();
    RETURN_ON_ERROR(interfaces);
    for (const auto &[name, info] : *interfaces) {
      if (info.up && (name.starts_with("en") || name.starts_with("eth"))) {
        interface_ = name;
        break;
      }
    }
    if (interface_.empty()) return makeError(StatusCode::kInvalidArg, "No Ethernet control interface for RDMA");
    return Void{};
  }
  void stop() {
    if (ownsIb_) net::IBManager::stop();
    ownsIb_ = false;
  }

  const String &interface() const { return interface_; }

  // A server exposing the directory RPC service over RDMA on an ephemeral port.
  // net::Server keeps a reference to its config: store the result somewhere
  // that outlives the server instead of passing the temporary directly.
  net::Server::Config serverConfig() const {
    net::Server::Config config;
    config.set_groups_length(1);
    config.groups(0).set_network_type(net::Address::RDMA);
    config.groups(0).set_services({"MetaCacheDirectorySerde"});
    config.groups(0).listener().set_filter_list({interface_});
    config.groups(0).listener().set_listen_port(0);
    return config;
  }

 private:
  bool ownsIb_ = false;
  String interface_;
};

}  // namespace hf3fs::meta_cache_directory::test
