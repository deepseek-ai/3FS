#include "lib/native_client/NativeClientFactory.h"

#include <arpa/inet.h>
#include <netdb.h>

#include <folly/experimental/coro/BlockingWait.h>
#include <fmt/format.h>
#include <mutex>

#include "common/app/AppInfo.h"
#include "common/utils/SysResource.h"
#include "stubs/MetaService/MetaServiceStub.h"
#include "stubs/common/RealStubFactory.h"
#include "stubs/mgmtd/MgmtdServiceStub.h"

namespace hf3fs::native {
namespace {
std::mutex ibRuntimeMutex;
size_t ibRuntimeUsers = 0;

// Resolve "TYPE://host:port" (or bare "host:port") when host
// is a DNS name. Dotted-quad hosts pass through untouched. On resolution
// failure the original string is returned (the subsequent Address::fromString
// produces the same InvalidConfig as before, surfacing a clear boot error).
std::string resolveEndpointIfHostname(const std::string &endpoint) {
  constexpr std::string_view kDelim = "://";
  std::string scheme, hostport;
  auto pos = endpoint.find(kDelim);
  if (pos != std::string::npos) {
    scheme = endpoint.substr(0, pos + kDelim.size());
    hostport = endpoint.substr(pos + kDelim.size());
  } else {
    hostport = endpoint;
  }
  auto colon = hostport.rfind(':');
  if (colon == std::string::npos) return endpoint;
  auto host = hostport.substr(0, colon);
  auto port = hostport.substr(colon);
  if (host.empty() ||
      host.find_first_not_of("0123456789.") == std::string::npos) {
    return endpoint;  // already a dotted quad
  }
  addrinfo hints{};
  hints.ai_family = AF_INET;
  hints.ai_socktype = SOCK_STREAM;
  addrinfo *res = nullptr;
  if (getaddrinfo(host.c_str(), nullptr, &hints, &res) != 0 || res == nullptr) {
    XLOGF(WARN, "native client: cannot resolve mgmtd endpoint '{}' (DNS lookup failed) — passing through", endpoint);
    return endpoint;
  }
  char ip[INET_ADDRSTRLEN] = {};
  auto *sa = reinterpret_cast<sockaddr_in *>(res->ai_addr);
  inet_ntop(AF_INET, &sa->sin_addr, ip, sizeof(ip));
  freeaddrinfo(res);
  auto out = scheme + ip + port;
  XLOGF(INFO, "native client: mgmtd endpoint '{}' resolved to '{}'", endpoint, out);
  return out;
}
}  // namespace

Result<std::unique_ptr<NativeClientFactory>> NativeClientFactory::create(Config config) {
  if (config.clusterId.empty() || config.mgmtdServerAddress.empty()) {
    return makeError(StatusCode::kInvalidArg, "clusterId and mgmtdServerAddress are required");
  }
  auto factory = std::unique_ptr<NativeClientFactory>(new NativeClientFactory());
  factory->config_ = std::move(config);
  return factory;
}

Result<Void> NativeClientFactory::start() {
  if (netClient_) {
    return makeError(StatusCode::kInvalidArg, "client already started; stop before restarting");
  }
  // Force-create the folly timekeeper singleton BEFORE anything schedules a
  // coro::sleep (BackgroundRunner, mgmtd probes). In spawned worker
  // processes the binding's folly vault may still be non-Living when a
  // background task first sleeps, producing FutureNoTimekeeper FATAL aborts.
  // Eager creation here makes every later try_get() hit a Living instance.
  {
    auto tk = folly::detail::getTimekeeperSingleton();
    XLOGF_IF(FATAL, !tk, "failed to initialize folly timekeeper singleton");
  }
  if (!config_.forceTCP) {
    std::lock_guard lock(ibRuntimeMutex);
    if (ibRuntimeUsers == 0) {
      auto result = net::IBManager::start(net::IBDevice::Config{});
      RETURN_ON_ERROR(result);
    }
    ++ibRuntimeUsers;
    ownsIBRuntime_ = true;
  }
  // CPU-only functional verification uses TCP for all RPCs. force_use_tcp also
  // converts RDMA addresses returned in routing info to their TCP endpoints.
  netConfig_.set_force_use_tcp(config_.forceTCP);
  netClient_ = std::make_unique<net::Client>(netConfig_);
  RETURN_ON_ERROR(netClient_->start());

  auto ctxCreator = [this](net::Address addr) { return netClient_->serdeCtx(addr); };

  auto physicalHostname = SysResource::hostname(/*physicalMachineName=*/true);
  RETURN_ON_ERROR(physicalHostname);
  auto containerHostname = SysResource::hostname(/*physicalMachineName=*/false);
  RETURN_ON_ERROR(containerHostname);
  clientId_ = ClientId::random(*physicalHostname);

  auto mgmtdAddrStr = config_.mgmtdServerAddress;
  // The mgmtd endpoint may carry a DNS name (e.g. a Kubernetes headless
  // Service DNS name) — net::Address::fromString only parses dotted
  // quads (scn "{}.{}.{}.{}:{}"), a hostname parses to 0.0.0.0:0 ->
  // InvalidConfig. Resolve it first (boot time; a running client keeps
  // the resolved IP — restart to re-resolve).
  mgmtdAddrStr = resolveEndpointIfHostname(mgmtdAddrStr);
  auto mgmtdAddr = net::Address::fromString(mgmtdAddrStr);
  mgmtdConfig_.set_mgmtd_server_addresses({mgmtdAddr});
  if (config_.forceTCP) mgmtdConfig_.set_network_type(net::Address::TCP);
  mgmtdClient_ = std::make_shared<client::MgmtdClientForClient>(
      config_.clusterId,
      std::make_unique<stubs::RealStubFactory<mgmtd::MgmtdServiceStub>>(ctxCreator),
      mgmtdConfig_);

  mgmtdClient_->setClientSessionPayload({
      clientId_.uuid.toHexString(),
      flat::NodeType::CLIENT,
      flat::ClientSessionData::create(*physicalHostname,
                                      fmt::format("native-client: {}", *containerHostname),
                                      std::vector<flat::ServiceGroupInfo>{},
                                      flat::ReleaseVersion{}),
      flat::UserInfo{}});

  folly::coro::blockingWait(mgmtdClient_->start(&netClient_->tpg().bgThreadPool().randomPick()));
  auto routingRes = folly::coro::blockingWait(mgmtdClient_->refreshRoutingInfo(/*force=*/false));
  if (!routingRes) {
    return makeError(routingRes.error());
  }
  auto sessionRes = folly::coro::blockingWait(mgmtdClient_->extendClientSession());
  if (!sessionRes) {
    return makeError(sessionRes.error());
  }
  if (auto ri = mgmtdClient_->getRoutingInfo(); !ri || !ri->raw()) {
    return makeError(MgmtdClientCode::kRoutingInfoNotReady, "routing info not ready");
  }

  // Config objects are members, not temporaries: StorageClient/MetaClient keep
  // references to their Config instances for their full lifetime.
  storageConfig_.net_client().set_force_use_tcp(config_.forceTCP);
  storageConfig_.net_client_for_updates().set_force_use_tcp(config_.forceTCP);
  storageClient_ = storage::client::StorageClient::create(clientId_, storageConfig_, *mgmtdClient_);

  if (config_.forceTCP) metaConfig_.set_network_type(net::Address::TCP);
  metaClient_ = std::make_shared<meta::client::MetaClient>(
      clientId_,
      metaConfig_,
      std::make_unique<meta::client::MetaClient::StubFactory>(ctxCreator),
      mgmtdClient_,
      storageClient_,
      /*dynStripe=*/false);
  metaClient_->start(netClient_->tpg().bgThreadPool());

  auto metaOps = std::make_shared<MetaOpsAdapter>(metaClient_);
  // Staging pool sized like USRBIO's shm: entries * bytes_per_page.
  // Default 8 entries * 512KB page = 4MB floor; the Python binding
  // passes a larger value via staging_bytes when the working set is
  // known.
  size_t stagingBytes = config_.stagingBytes ? config_.stagingBytes : (8u * 512 * 1024);
  auto storageOps = std::make_shared<StorageOpsAdapter>(storageClient_, stagingBytes,
                                                        config_.ioTimeoutMs ? config_.ioTimeoutMs : 5000,
                                                        config_.breakerCooldownMs ? config_.breakerCooldownMs : 30000);
  auto stagingInit = storageOps->initStaging();
  RETURN_ON_ERROR(stagingInit);
  impl_ = std::make_unique<NativeClientImpl>(metaOps, storageOps);

  return Void{};
}

void NativeClientFactory::stop() {
  impl_.reset();
  if (metaClient_) {
    metaClient_->stop();
    metaClient_.reset();
  }
  if (storageClient_) {
    storageClient_->stop();
    storageClient_.reset();
  }
  if (mgmtdClient_) {
    folly::coro::blockingWait(mgmtdClient_->stop());
    mgmtdClient_.reset();
  }
  if (netClient_) {
    netClient_->stopAndJoin();
    netClient_.reset();
  }
  if (ownsIBRuntime_) {
    std::lock_guard lock(ibRuntimeMutex);
    if (--ibRuntimeUsers == 0) net::IBManager::stop();
    ownsIBRuntime_ = false;
  }
}

NativeClientFactory::~NativeClientFactory() { stop(); }

}  // namespace hf3fs::native
