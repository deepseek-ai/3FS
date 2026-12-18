// Standalone diagnostic server: never register these services in production servers.
#include "client/cli/admin/AclProbe.h"

#include <array>
#include <csignal>
#include <folly/experimental/coro/BlockingWait.h>
#include <future>
#include <iostream>
#include <map>
#include <mutex>
#include <sstream>
#include <thread>
#include <unistd.h>

#include "client/cli/common/Dispatcher.h"
#include "common/net/Client.h"
#include "common/net/Server.h"
#include "common/net/ib/IBDevice.h"
#include "common/serde/Service.h"
#include "common/utils/MagicEnum.hpp"

namespace hf3fs::net::aclprobe {
namespace {
volatile std::sig_atomic_t stopped = 0;
std::mutex outputMutex;
std::atomic<uint64_t> probeSequence{0};
void printBlock(const std::string &text) {
  std::lock_guard lock(outputMutex);
  std::cout << text << std::endl;
}
void stop(int) { stopped = 1; }
const char *name(AccessLevel level) {
  switch (level) {
    case AccessLevel::kAdmin:
      return "admin";
    case AccessLevel::kRW:
      return "rw";
    case AccessLevel::kRO:
      return "ro";
    default:
      return "denied";
  }
}
struct Request {
  SERDE_STRUCT_FIELD(observations, std::string{});
  SERDE_STRUCT_FIELD(probe_id, std::string{});
};
struct Response {
  SERDE_STRUCT_FIELD(description, std::string{});
  SERDE_STRUCT_FIELD(level, uint8_t{});
  SERDE_STRUCT_FIELD(key, uint64_t{});
  SERDE_STRUCT_FIELD(rdma, false);
  SERDE_STRUCT_FIELD(peer_connection, std::string{});
  SERDE_STRUCT_FIELD(tcp_ip, std::string{});
  SERDE_STRUCT_FIELD(gid_ip, std::string{});
};
SERDE_SERVICE(Probe, 89) {
  static constexpr auto kReadonlyMethodIds = std::array<uint16_t, 1>{1};
  static constexpr auto kAdminMethodIds = std::array<uint16_t, 1>{3};
  SERDE_SERVICE_METHOD(read, 1, Request, Response);
  SERDE_SERVICE_METHOD(write, 2, Request, Response);
  SERDE_SERVICE_METHOD(admin, 3, Request, Response);
};
// Allows even denied peers to inspect their own connection. No filesystem or
// cluster operations are exposed. Bypass CallContext levels are NOT authoritative.
SERDE_SERVICE(Diagnostics, 90) {
  static constexpr bool kAccessControl = false;
  SERDE_SERVICE_METHOD(inspect, 1, Request, Response);
};
class ProbeImpl : public serde::ServiceWrapper<ProbeImpl, Probe> {
 public:
  CoTryTask<Response> read(serde::CallContext &ctx, const Request &req) { co_return accepted(ctx, "read", req); }
  CoTryTask<Response> write(serde::CallContext &ctx, const Request &req) { co_return accepted(ctx, "write", req); }
  CoTryTask<Response> admin(serde::CallContext &ctx, const Request &req) { co_return accepted(ctx, "admin", req); }

 private:
  Response accepted(serde::CallContext &ctx, const char *method, const Request &req) {
    const auto gid = ctx.transport()->peerIPFromGID();
    auto text = fmt::format("peer_tcp={} peer_gid={} transport={} level={} method={} ALLOWED",
                            ctx.peer(),
                            gid ? gid->str() : "n/a",
                            ctx.transport()->isRDMA() ? "RDMA" : "TCP",
                            name(ctx.peerAccessLevel()),
                            method);
    text = fmt::format("probe_id={} {}", req.probe_id, text);
    printBlock(text);
    return Response{text, uint8_t(ctx.peerAccessLevel()), 0, ctx.transport()->isRDMA(), ctx.transport()->describe()};
  }
};
class DiagnosticsImpl : public serde::ServiceWrapper<DiagnosticsImpl, Diagnostics> {
 public:
  explicit DiagnosticsImpl(const AccessControlList &acl)
      : acl_(acl) {}
  CoTryTask<Response> inspect(serde::CallContext &ctx, const Request &req) {
    const auto &tr = ctx.transport();
    const auto key = acl_.cacheKey();
    const auto gid = tr->peerIPFromGID();
    const auto info = acl_.explain(tr->peerIP(), gid);
    auto text = fmt::format(
        "peer_tcp={} peer_gid={} transport={} ip_mode={} effective={}\n"
        "  tcp: level={} rule={}\n  gid: level={} rule={}\n"
        "  enabled={} loaded={} active_file={} active_version={}\n"
        "  expected: read={} write={} admin={}",
        tr->peerIP().str(),
        gid ? gid->str() : "n/a",
        tr->isRDMA() ? "RDMA" : "TCP",
        magic_enum::enum_name(info.mode),
        name(info.level),
        name(info.tcp.level),
        info.tcp.rule,
        info.gid ? name(info.gid->level) : "n/a",
        info.gid ? info.gid->rule : "no GID; use TCP",
        info.enabled,
        info.loaded,
        info.file,
        info.version,
        info.level != AccessLevel::kDenied ? "ALLOW" : "DENY",
        info.level <= AccessLevel::kRW ? "ALLOW" : "DENY",
        info.level == AccessLevel::kAdmin ? "ALLOW" : "DENY");
    text = fmt::format("probe_id={}\n{}\n  peer_connection={}", req.probe_id, text, tr->describe());
    if (auto *ib = tr->ibSocket()) {
      text += fmt::format("\n  rdma_device={}", ib->device()->name());
    }
    if (!req.observations.empty()) {
      // Explicitly labelled: these are client-reported results, not trusted audit data.
      text += "\n  client_reported:\n" + req.observations.substr(0, 2048);
    }
    printBlock(text);
    // Zero means a concurrent reload made this observation unstable.
    co_return Response{text,
                       uint8_t(info.level),
                       key == acl_.cacheKey() ? key : 0,
                       tr->isRDMA(),
                       tr->describe(),
                       tr->peerIP().str(),
                       gid ? gid->str() : "n/a"};
  }

 private:
  const AccessControlList &acl_;
};

template <class T>
void require(const T &result) {
  if (!result) throw std::runtime_error(fmt::format("{}", result.error()));
}
unsigned number(const char *value, unsigned max) {
  std::string s(value);
  size_t end = 0;
  auto n = std::stoul(s, &end);
  if (end != s.size() || n == 0 || n > max) throw std::runtime_error("invalid positive number: " + s);
  return unsigned(n);
}
int probeTarget(Address target, unsigned count, const std::string &expected, bool reconnect) {
  const auto *addr = &target;
  Client::Config config;
  config.set_default_timeout(5_s);
  std::unique_ptr<Client> client;
  unsigned passed = 0, failed = 0, errors = 0, inconclusive = 0;
  std::map<std::string, unsigned> paths;
  for (unsigned i = 0; i < count; ++i) {
    const auto probeId = fmt::format("{}-{}", getpid(), ++probeSequence);
    std::ostringstream output;
    output << "ROUND " << i + 1 << " server=" << addr->str() << " probe_id=" << probeId
           << " connection_mode=" << (reconnect ? "NEW" : "REUSE") << "\n";
    try {
      if (!client || reconnect) {
        client.reset();  // destroy the entire old connection pool before creating a new one
        client = std::make_unique<Client>(config);
        require(client->start());
      }
      auto ctx = client->serdeCtx(*addr);
      auto info = folly::coro::blockingWait(Diagnostics<>::inspect(ctx, Request{"", probeId}));
      require(info);
      output << info->description << "\n";
      const auto level = AccessLevel(info->level);
      ++paths[fmt::format("peer_tcp={} peer_gid={} effective={}", info->tcp_ip, info->gid_ip, name(level))];
      const bool transportMatches = info->rdma == addr->isRDMA();
      bool consistent = (expected.empty() || expected == name(level)) && transportMatches;
      std::string observations = fmt::format("  requested_level={} actual_level={} check={}\n",
                                             expected.empty() ? "not specified" : expected,
                                             name(level),
                                             expected.empty()          ? "SKIP"
                                             : expected == name(level) ? "OK"
                                                                       : "MISMATCH");
      observations += fmt::format("  requested_transport={} actual_transport={} check={}\n",
                                  addr->isRDMA() ? "RDMA" : "TCP",
                                  info->rdma ? "RDMA" : "TCP",
                                  transportMatches ? "OK" : "MISMATCH");
      auto check = [&](const char *method, const auto &result, bool allowed, auto error) {
        const bool ok =
            allowed ? (result && result->rdma == addr->isRDMA() && result->peer_connection == info->peer_connection)
                    : (!result && result.error().code() == error);
        consistent &= ok;
        observations += fmt::format(
            "  method={:<5} expected={:<5} actual={:<5} status={} check={}\n",
            method,
            allowed ? "ALLOW" : "DENY",
            result ? "ALLOW"
            : (result.error().code() == StatusCode::kAccessDenied || result.error().code() == StatusCode::kReadOnlyMode)
                ? "DENY"
                : "ERROR",
            result ? "OK" : fmt::format("{}({})", StatusCode::toString(result.error().code()), result.error().code()),
            ok ? "OK" : "MISMATCH");
        if (!ok && !result) observations += fmt::format("    error={}\n", result.error().message());
      };
      auto read = folly::coro::blockingWait(Probe<>::read(ctx, Request{"", probeId}));
      auto write = folly::coro::blockingWait(Probe<>::write(ctx, Request{"", probeId}));
      auto admin = folly::coro::blockingWait(Probe<>::admin(ctx, Request{"", probeId}));
      check("read", read, level != AccessLevel::kDenied, StatusCode::kAccessDenied);
      check("write",
            write,
            level <= AccessLevel::kRW,
            level == AccessLevel::kRO ? StatusCode::kReadOnlyMode : StatusCode::kAccessDenied);
      check("admin", admin, level == AccessLevel::kAdmin, StatusCode::kAccessDenied);
      output << observations;
      auto after = folly::coro::blockingWait(Diagnostics<>::inspect(ctx, Request{observations, probeId}));
      require(after);
      const bool stable = info->key != 0 && info->key == after->key && info->peer_connection == after->peer_connection;
      output << (stable ? (consistent ? "PASS" : "FAIL") : "INCONCLUSIVE: ACL or connection changed during probes")
             << "\n";
      if (!stable)
        ++inconclusive;
      else if (consistent)
        ++passed;
      else
        ++failed;
    } catch (const std::exception &e) {
      ++errors;
      output << "ERROR: " << e.what() << "\n";
      client.reset();
    }
    printBlock(output.str());
    if (i + 1 < count) std::this_thread::sleep_for(std::chrono::seconds(1));
  }
  auto summary = fmt::format("SUMMARY server={} mode={} attempted={} passed={} failed={} errors={} inconclusive={}",
                             addr->str(),
                             reconnect ? "NEW" : "REUSE",
                             count,
                             passed,
                             failed,
                             errors,
                             inconclusive);
  for (const auto &[path, observed] : paths) {
    summary += fmt::format("\n  PATH {} observations={}", path, observed);
  }
  printBlock(summary);
  return errors ? 2 : (failed || inconclusive) ? 1 : 0;
}

void usage() {
  std::cout
      << "admin_cli acl-probe server ACL_FILE [PORT=19090] [RDMA|TCP|LOCAL=RDMA] [ANY|ALL|TCP|GID=TCP]\n"
         "admin_cli acl-probe client ADDR[,ADDR...] [COUNT=1] [EXPECTED=admin|rw|ro|denied] [--connections N]\n"
         "Use RDMA://IP:PORT for RDMA clients. Default RDMA server accepts TCP and RDMA on the SAME port.\n"
         "Both peer_tcp (control plane) and peer_gid (data plane) are reported. COUNT rounds are 1 second apart.\n"
         "LOCAL listens on loopback; TCP listens on en*/eth* interfaces. Ctrl-C stops server.\n"
         "Append --ib-device NAME to either command to pin the RDMA device (e.g. mlx5_0).\n"
         "Targets run in parallel. COUNT reuses connections; --connections N creates a new client/pool N times per "
         "target.\n";
}
int run(int argc, char **argv) {
  std::string ibDevice;
  std::optional<unsigned> connections;
  std::vector<char *> positional{argv[0]};
  for (int i = 1; i < argc; ++i) {
    const std::string_view option = argv[i];
    if (option == "--ib-device" || option == "--connections") {
      if (++i >= argc) throw std::runtime_error(fmt::format("{} requires a value", option));
      if (option == "--ib-device") {
        ibDevice = argv[i];
        if (ibDevice.empty()) throw std::runtime_error("--ib-device must not be empty");
      } else {
        connections = number(argv[i], 1000000);
      }
    } else
      positional.push_back(argv[i]);
  }
  argc = positional.size();
  argv = positional.data();
  if (argc == 2 && std::string(argv[1]) == "--help") {
    usage();
    return 0;
  }
  if (argc < 3) {
    usage();
    return 2;
  }
  const std::string mode = argv[1];
  IBDevice::Config ibConfig;
  if (!ibDevice.empty()) ibConfig.set_device_filter({ibDevice});
  if (!ibDevice.empty() && IBManager::initialized() &&
      IBManager::instance().config().device_filter() != ibConfig.device_filter())
    throw std::runtime_error("IBManager already uses another device configuration; run acl-probe in a fresh process");
  if (mode == "server") {
    if (connections) throw std::runtime_error("--connections is a client-only option");
    if (argc > 6) {
      usage();
      return 2;
    }
    auto type = magic_enum::enum_cast<Address::Type>(argc > 4 ? argv[4] : "RDMA");
    auto ipMode = magic_enum::enum_cast<AclIpMode>(argc > 5 ? argv[5] : "TCP");
    if (!type || (*type != Address::TCP && *type != Address::LOCAL && *type != Address::RDMA) || !ipMode)
      throw std::runtime_error("invalid transport or ip_mode");
    Server::Config config;
    config.set_groups_length(1);
    auto &group = config.groups(0);
    group.set_network_type(*type);
    group.listener().set_listen_port(argc > 3 ? number(argv[3], 65535) : 19090);
    auto &acl = group.processor().access_control();
    acl.set_enable(true);
    acl.set_file(argv[2]);
    if (acl.file().empty()) throw std::runtime_error("ACL_FILE must not be empty");
    acl.set_ip_mode(*ipMode);
    acl.set_reload_interval(1_s);
    if (*type == Address::RDMA) require(IBManager::start(ibConfig));
    Server server(config);
    require(server.setup());
    require(server.addSerdeService(std::make_unique<ProbeImpl>()));
    require(server.addSerdeService(std::make_unique<DiagnosticsImpl>(server.groups().front()->accessControl())));
    require(server.start());
    stopped = 0;
    auto oldInt = std::signal(SIGINT, stop);
    auto oldTerm = std::signal(SIGTERM, stop);
    auto signals = folly::makeGuard([&] {
      std::signal(SIGINT, oldInt);
      std::signal(SIGTERM, oldTerm);
    });
    for (auto addr : server.groups().front()->addressList()) {
      std::cout << "LISTEN " << addr.str() << " acl=" << acl.file() << std::endl;
      if (addr.isRDMA()) {
        // RDMA service registration already installs both TCP and RDMA handlers;
        // this TCP socket also handles the RDMA connection setup handshake.
        std::cout << "LISTEN " << addr.tcp().str() << " acl=" << acl.file()
                  << " (same port: TCP probes + RDMA connection setup)" << std::endl;
      }
    }
    while (!stopped) std::this_thread::sleep_for(std::chrono::milliseconds(100));
    return 0;
  }
  if (mode != "client" || argc > 5) {
    usage();
    return 2;
  }
  std::vector<Address> addresses;
  if (std::string_view(argv[2]).empty() || std::string_view(argv[2]).back() == ',')
    throw std::runtime_error("empty target address");
  std::stringstream targets(argv[2]);
  std::string target;
  while (std::getline(targets, target, ',')) {
    auto address = Address::from(target);
    require(address);
    if (address->type != Address::TCP && address->type != Address::RDMA)
      throw std::runtime_error("client requires TCP:// or RDMA:// addresses");
    addresses.push_back(*address);
  }
  if (addresses.empty() || addresses.size() > 32) throw std::runtime_error("provide 1 to 32 comma-separated addresses");
  if (connections && argc > 3 && std::string_view(argv[3]) != "1")
    throw std::runtime_error("COUNT and --connections cannot both set repetition; omit COUNT or use 1");
  const unsigned count = connections.value_or(argc > 3 ? number(argv[3], 1000000) : 1);
  std::string expected = argc > 4 ? argv[4] : "";
  if (!expected.empty() && expected != "admin" && expected != "rw" && expected != "ro" && expected != "denied")
    throw std::runtime_error("invalid expected access level");
  if (std::any_of(addresses.begin(), addresses.end(), [](auto address) { return address.isRDMA(); }))
    require(IBManager::start(ibConfig));
  std::vector<std::future<int>> jobs;
  for (auto address : addresses) {
    jobs.push_back(
        std::async(std::launch::async, [=] { return probeTarget(address, count, expected, connections.has_value()); }));
  }
  int result = 0;
  for (auto &job : jobs) result = std::max(result, job.get());
  return result;
}

}  // namespace
}  // namespace hf3fs::net::aclprobe

namespace hf3fs::client::cli {
int runAclProbe(int argc, char **argv) {
  try {
    return net::aclprobe::run(argc, argv);
  } catch (const std::exception &e) {
    std::cerr << "ERROR: " << e.what() << std::endl;
    return 2;
  }
}

CoTryTask<void> registerAclProbeHandler(Dispatcher &dispatcher) {
  auto parser = [] {
    argparse::ArgumentParser p("acl-probe");
    p.add_description(
        "Run a standalone IP whitelist diagnostic server/client. "
        "server ACL_FILE [PORT] [TCP|LOCAL|RDMA] [ANY|ALL|TCP|GID]; "
        "client ADDR[,ADDR...] [COUNT] [EXPECTED] [--connections N] [--ib-device NAME]. "
        "Targets run in parallel. COUNT reuses the pool; --connections creates fresh pools. "
        "RDMA server accepts both TCP/RDMA on one port by default. No cluster required.");
    p.add_argument("arguments").nargs(argparse::nargs_pattern::any);
    p.add_argument("--connections").help("Fresh client connections per target");
    p.add_argument("--ib-device").help("Pin the local RDMA device");
    return p;
  };
  co_return co_await dispatcher.registerHandler(
      parser,
      [](IEnv &,
         const argparse::ArgumentParser &p,
         const Dispatcher::Args &unknown) -> CoTryTask<Dispatcher::OutputTable> {
        if (!unknown.empty()) co_return makeError(StatusCode::kInvalidArg, "unknown acl-probe option");
        auto args = p.get<std::vector<std::string>>("arguments");
        args.insert(args.begin(), "acl-probe");
        for (const auto *option : {"--connections", "--ib-device"}) {
          if (auto value = p.present<std::string>(option)) {
            args.emplace_back(option);
            args.push_back(*value);
          }
        }
        std::vector<char *> argv;
        for (auto &arg : args) argv.push_back(arg.data());
        auto result = runAclProbe(argv.size(), argv.data());
        if (result) co_return makeError(StatusCode::kInvalidArg, "acl-probe failed; see diagnostic output above");
        co_return Dispatcher::OutputTable{};
      });
}
}  // namespace hf3fs::client::cli
