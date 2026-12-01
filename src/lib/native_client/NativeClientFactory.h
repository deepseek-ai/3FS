#pragma once

#include <memory>
#include <string>

#include "client/meta/MetaClient.h"
#include "client/mgmtd/MgmtdClientForClient.h"
#include "client/storage/StorageClient.h"
#include "common/app/ClientId.h"
#include "common/net/Client.h"
#include "common/utils/Result.h"
#include "lib/native_client/NativeClientImpl.h"

namespace hf3fs::native {

/**
 * Owns the full client stack (net client + mgmtd + storage + meta) and builds
 * a ready-to-use NativeClientImpl. Mirrors the init sequence in
 * client/bin/admin_cli.cc so the Python binding can construct a client with a
 * single call — no FUSE, no mount, no privileged pod.
 *
 * Lifecycle: construct -> start() (blocking init) -> client() to use -> stop().
 */
class NativeClientFactory {
 public:
  struct Config {
    std::string clusterId;         // 3FS cluster id
    std::string mgmtdServerAddress;  // mgmtd service address
    std::string tokenFile;         // auth token file path (optional)
    bool forceTCP = false;        // TCP-only functional harness; RDMA remains default
    /** Staging pool size in bytes (USRBIO shm equivalent: entries * bytes_per_page).
     *  0 = default (8 entries * 512KB). Passed from Python via
     *  native_client_config.staging_bytes. */
    uint64_t stagingBytes = 0;
    /** Per-call bound for storage batchRead/batchWrite, in ms.
     *  USRBIO parity — the Python wrapper's client_timeout (default 5s). Bounds the
     *  StorageClientImpl retry loop (default config: 60s) so a dead target fails
     *  fast instead of holding the caller. 0 = default 5000. */
    uint32_t ioTimeoutMs = 5000;
    /** Circuit breaker cooldown, ms. After a storage call fails
     *  with an availability-class error, subsequent read/write calls fail fast
     *  (kNotAvailable, no storage round trip) until the cooldown expires, then
     *  one probe call goes through again — self-healing when the target returns.
     *  0 = default 30000. */
    uint32_t breakerCooldownMs = 30000;
  };

  static Result<std::unique_ptr<NativeClientFactory>> create(Config config);

  /** Blocking init: connect mgmtd, refresh routing info, create storage/meta
   *  clients. Returns error if the cluster is unreachable. */
  Result<Void> start();

  /** The ready NativeClient (valid only after start() succeeds). */
  NativeClient &client() { return *impl_; }

  void stop();

  ~NativeClientFactory();

 private:
  NativeClientFactory() = default;

  Config config_;
  bool ownsIBRuntime_ = false;
  ClientId clientId_;
  net::Client::Config netConfig_;
  client::MgmtdClientForClient::Config mgmtdConfig_;
  storage::client::StorageClient::Config storageConfig_;
  meta::client::MetaClient::Config metaConfig_;
  std::unique_ptr<net::Client> netClient_;
  std::shared_ptr<client::MgmtdClientForClient> mgmtdClient_;
  std::shared_ptr<storage::client::StorageClient> storageClient_;
  std::shared_ptr<meta::client::MetaClient> metaClient_;
  std::unique_ptr<NativeClientImpl> impl_;
};

}  // namespace hf3fs::native
