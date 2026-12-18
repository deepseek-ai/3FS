#include <chrono>
#include <folly/experimental/TestUtil.h>
#include <folly/futures/Future.h>
#include <fstream>
#include <gtest/gtest.h>
#include <string>
#include <string_view>
#include <thread>

#include "common/net/Client.h"
#include "common/net/Network.h"
#include "common/net/Server.h"
#include "common/serde/Service.h"
#include "common/utils/Duration.h"
#include "common/utils/StatusCode.h"
#include "tests/common/net/Echo.h"
#include "tests/common/net/ib/SetupIB.h"

namespace hf3fs::net::test {
namespace {

class EchoServiceImpl : public serde::ServiceWrapper<EchoServiceImpl, Echo> {
 public:
  CoTryTask<EchoRsp> echo(serde::CallContext &, const EchoReq &req) { co_return EchoRsp{req.val}; }
  CoTryTask<HelloRsp> hello(serde::CallContext &, const HelloReq &req) { co_return HelloRsp{req.val, 0}; }
  CoTryTask<HelloRsp> fail(serde::CallContext &, const HelloReq &req) { co_return HelloRsp{req.val, 0}; }
  CoTryTask<HelloRsp> adminOp(serde::CallContext &, const HelloReq &req) { co_return HelloRsp{req.val, 0}; }
};

// A `kAccessControl = false` service (like IBConnect / RDMAControl): bypasses the
// whitelist entirely and stays callable even for peers the whitelist would deny.
SERDE_SERVICE(Bypass, 88) {
  static constexpr bool kAccessControl = false;
  SERDE_SERVICE_METHOD(ping, 1, HelloReq, HelloRsp);
};

class BypassServiceImpl : public serde::ServiceWrapper<BypassServiceImpl, Bypass> {
 public:
  CoTryTask<HelloRsp> ping(serde::CallContext &, const HelloReq &req) { co_return HelloRsp{req.val, 0}; }
};

void writeAclFile(const std::string &path, std::string_view ro, std::string_view rw, std::string_view admin = "") {
  std::ofstream out(path, std::ios::trunc);
  out << "ro = [" << ro << "]\nrw = [" << rw << "]\nadmin = [" << admin << "]\n";
  out.close();
}

// Configure and start a server with access_control enabled, return the serverAddr.
// The whitelist file must exist before start: Processor::start loads it eagerly.
// reload_interval is shortened so runtime changes (hot enable, file rewrite) are
// picked up quickly by the background reload task.
// Uses EXPECT instead of ASSERT: gtest ASSERT_* requires a void-returning function.
Address startServer(Server &server, Server::Config &config, const std::string &aclPath, bool enable) {
  auto &acl = config.groups(0).processor().access_control();
  acl.set_enable(enable);
  acl.set_file(aclPath);
  acl.set_reload_interval(1_ms);
  EXPECT_TRUE(server.setup());
  server.addSerdeService(std::make_unique<EchoServiceImpl>());
  server.addSerdeService(std::make_unique<BypassServiceImpl>());
  EXPECT_TRUE(server.start());
  return server.groups().front()->addressList().front();
}

}  // namespace

class TestAccessControl : public SetupIB {};

// The whitelist entries below use 127.0.0.0/8, so the server must listen on loopback
// and the client must connect via TCP: the peer IP is then 127.0.0.1. The default
// (RDMA / en*) would use the host's real NIC IP, which is not in the whitelist and
// would fail the Echo method checks. network_type must be set before the Server is
// constructed (Server builds its ServiceGroup/Listener in the constructor with the
// value current at that time).
#define TEST_ACCESS_CONTROL_SERVER()                       \
  Server::Config serverConfig;                             \
  serverConfig.groups(0).set_network_type(Address::LOCAL); \
  Server server(serverConfig)

TEST_F(TestAccessControl, DisabledAllowsAll) {
  folly::test::TemporaryFile file;
  TEST_ACCESS_CONTROL_SERVER();
  auto addr = startServer(server, serverConfig, file.path().string(), /*enable=*/false);

  Client::Config clientConfig;
  Client client{clientConfig};
  client.start();
  auto ctx = client.serdeCtx(addr);

  Echo<> echo;
  ASSERT_OK(folly::coro::blockingWait(echo.echo(ctx, EchoReq{})));
  ASSERT_OK(folly::coro::blockingWait(echo.hello(ctx, HelloReq{})));
  ASSERT_OK(folly::coro::blockingWait(echo.fail(ctx, HelloReq{})));
  ASSERT_OK(folly::coro::blockingWait(echo.adminOp(ctx, HelloReq{})));
}

TEST_F(TestAccessControl, ReadOnlyListRejectsWriteMethods) {
  folly::test::TemporaryFile file;
  writeAclFile(file.path().string(), "\"127.0.0.0/8\"", "");
  TEST_ACCESS_CONTROL_SERVER();
  auto addr = startServer(server, serverConfig, file.path().string(), /*enable=*/true);

  Client::Config clientConfig;
  Client client{clientConfig};
  client.start();
  auto ctx = client.serdeCtx(addr);

  Echo<> echo;
  // read methods are allowed
  ASSERT_OK(folly::coro::blockingWait(echo.echo(ctx, EchoReq{})));
  ASSERT_OK(folly::coro::blockingWait(echo.hello(ctx, HelloReq{})));
  // write method (fail) is rejected under the read-only whitelist
  auto failRsp = folly::coro::blockingWait(echo.fail(ctx, HelloReq{}));
  ASSERT_TRUE(failRsp.hasError());
  ASSERT_EQ(failRsp.error().code(), StatusCode::kReadOnlyMode);
  // admin method is rejected for a read-only peer
  auto adminRsp = folly::coro::blockingWait(echo.adminOp(ctx, HelloReq{}));
  ASSERT_TRUE(adminRsp.hasError());
  ASSERT_EQ(adminRsp.error().code(), StatusCode::kAccessDenied);
}

TEST_F(TestAccessControl, ReadWriteListAllowsAll) {
  folly::test::TemporaryFile file;
  writeAclFile(file.path().string(), "", "\"127.0.0.0/8\"");
  TEST_ACCESS_CONTROL_SERVER();
  auto addr = startServer(server, serverConfig, file.path().string(), /*enable=*/true);

  Client::Config clientConfig;
  Client client{clientConfig};
  client.start();
  auto ctx = client.serdeCtx(addr);

  Echo<> echo;
  ASSERT_OK(folly::coro::blockingWait(echo.echo(ctx, EchoReq{})));
  ASSERT_OK(folly::coro::blockingWait(echo.fail(ctx, HelloReq{})));
  // admin method is rejected for a read-write (non-admin) peer
  auto adminRsp = folly::coro::blockingWait(echo.adminOp(ctx, HelloReq{}));
  ASSERT_TRUE(adminRsp.hasError());
  ASSERT_EQ(adminRsp.error().code(), StatusCode::kAccessDenied);
}

TEST_F(TestAccessControl, AdminListAllowsAdminMethods) {
  folly::test::TemporaryFile file;
  writeAclFile(file.path().string(), "", "", "\"127.0.0.0/8\"");
  TEST_ACCESS_CONTROL_SERVER();
  auto addr = startServer(server, serverConfig, file.path().string(), /*enable=*/true);

  Client::Config clientConfig;
  Client client{clientConfig};
  client.start();
  auto ctx = client.serdeCtx(addr);

  Echo<> echo;
  // admin implies full access: read, write and admin methods are all allowed
  ASSERT_OK(folly::coro::blockingWait(echo.echo(ctx, EchoReq{})));
  ASSERT_OK(folly::coro::blockingWait(echo.fail(ctx, HelloReq{})));
  ASSERT_OK(folly::coro::blockingWait(echo.adminOp(ctx, HelloReq{})));
}

TEST_F(TestAccessControl, EmptyListDeniesAll) {
  folly::test::TemporaryFile file;
  writeAclFile(file.path().string(), "", "");
  TEST_ACCESS_CONTROL_SERVER();
  auto addr = startServer(server, serverConfig, file.path().string(), /*enable=*/true);

  Client::Config clientConfig;
  Client client{clientConfig};
  client.start();
  auto ctx = client.serdeCtx(addr);

  Echo<> echo;
  auto rsp = folly::coro::blockingWait(echo.echo(ctx, EchoReq{}));
  ASSERT_TRUE(rsp.hasError());
  ASSERT_EQ(rsp.error().code(), StatusCode::kAccessDenied);

  // A `kAccessControl = false` service bypasses the whitelist: still callable even
  // though every list is empty and the peer is otherwise denied.
  Bypass<> bypass;
  ASSERT_OK(folly::coro::blockingWait(bypass.ping(ctx, HelloReq{})));
}

TEST_F(TestAccessControl, HotEnable) {
  folly::test::TemporaryFile file;
  writeAclFile(file.path().string(), "\"127.0.0.0/8\"", "");  // ro only
  TEST_ACCESS_CONTROL_SERVER();
  auto addr = startServer(server, serverConfig, file.path().string(), /*enable=*/false);

  Client::Config clientConfig;
  Client client{clientConfig};
  client.start();
  auto ctx = client.serdeCtx(addr);

  Echo<> echo;
  // disabled at startup: everything is allowed
  ASSERT_OK(folly::coro::blockingWait(echo.fail(ctx, HelloReq{})));

  // flip enable at runtime: the background reload task (1ms interval here) loads the
  // whitelist, and the per-transport cached decision is invalidated by the key bump
  serverConfig.groups(0).processor().access_control().set_enable(true);
  std::this_thread::sleep_for(std::chrono::milliseconds(500));

  // the ro whitelist now applies on the same connection: read allowed, write rejected
  ASSERT_OK(folly::coro::blockingWait(echo.echo(ctx, EchoReq{})));
  auto failRsp = folly::coro::blockingWait(echo.fail(ctx, HelloReq{}));
  ASSERT_TRUE(failRsp.hasError());
  ASSERT_EQ(failRsp.error().code(), StatusCode::kReadOnlyMode);
}

}  // namespace hf3fs::net::test
