#include <arpa/inet.h>
#include <cerrno>
#include <folly/ScopeGuard.h>
#include <folly/json.h>
#include <sys/socket.h>
#include <unistd.h>

#include "core/user/UserStore.h"
#include "tests/meta/MetaTestBase.h"

namespace hf3fs::meta::server {
namespace {

template <typename Req>
std::string encodeRequest(const Req &req) {
  auto json = folly::parseJson(serde::toJsonString(req));
  // UserInfo's readable serializer emits a redacted log string, not an HTTP
  // input object. Keep the rest of the request's normal readable encoding.
  folly::dynamic groups = folly::dynamic::array;
  for (auto gid : req.user.groups) groups.push_back(gid.toUnderType());
  json["user"] = folly::dynamic::object("uid", req.user.uid.toUnderType())("gid", req.user.gid.toUnderType())(
      "groups",
      std::move(groups))("token", std::string(req.user.token));
  return folly::toJson(json);
}

// Real HTTP RPC with an explicitly bound TCP source.
template <typename Req>
folly::dynamic callFrom(net::Address destination, const char *source, const Req &req) {
  int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) throw std::runtime_error("socket failed");
  auto close = folly::makeGuard([&] { ::close(fd); });
  timeval timeout{10, 0};
  if (::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) ||
      ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)))
    throw std::runtime_error("setsockopt failed");
  sockaddr_in local{};
  local.sin_family = AF_INET;
  if (::inet_pton(AF_INET, source, &local.sin_addr) != 1 ||
      ::bind(fd, reinterpret_cast<sockaddr *>(&local), sizeof(local)))
    throw std::runtime_error("bind failed");
  sockaddr_in remote{};
  remote.sin_family = AF_INET;
  remote.sin_port = htons(destination.port);
  if (::inet_pton(AF_INET, destination.ipStr().c_str(), &remote.sin_addr) != 1 ||
      ::connect(fd, reinterpret_cast<sockaddr *>(&remote), sizeof(remote)))
    throw std::runtime_error("connect failed");
  auto body = encodeRequest(req);
  auto request = fmt::format(
      "POST /MetaSerde/{} HTTP/1.1\r\nContent-Type: application/json\r\n"
      "Content-Length: {}\r\nConnection: close\r\n\r\n{}",
      MetaSerde<>::getRpcName(req),
      body.size(),
      body);
  for (size_t sent = 0; sent < request.size();) {
    auto n = ::send(fd, request.data() + sent, request.size() - sent, MSG_NOSIGNAL);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) throw std::runtime_error("send failed");
    sent += n;
  }
  std::string response;
  char buffer[4096];
  while (true) {
    auto n = ::recv(fd, buffer, sizeof(buffer), 0);
    if (n < 0 && errno == EINTR) continue;
    if (n < 0) throw std::runtime_error("recv failed or timed out");
    if (n == 0) break;
    response.append(buffer, n);
    if (response.size() > 1024 * 1024) throw std::runtime_error("response too large");
  }
  auto separator = response.find("\r\n\r\n");
  if (separator == std::string::npos) throw std::runtime_error("missing HTTP response body");
  return folly::parseJson(response.substr(separator + 4));
}

void expectError(const folly::dynamic &rsp, uint32_t code = MetaCode::kNoPermission) {
  ASSERT_TRUE(rsp.count("error")) << folly::toJson(rsp);
  EXPECT_EQ(rsp["error"]["code"].asInt(), code) << folly::toJson(rsp);
}

template <typename KV>
class TestRootAccessIntegration : public MetaTestBase<KV> {};
using KVTypes = ::testing::Types<mem::MemKV, fdb::DB>;
TYPED_TEST_SUITE(TestRootAccessIntegration, KVTypes);

TYPED_TEST(TestRootAccessIntegration, DeletionPolicyAtIngress) {
  MockCluster::Config config;
  ASSERT_TRUE(config.mock_meta().gc().set_enable(false));
  auto cluster = this->createMockCluster(config);
  auto &meta = cluster.meta();
  auto &ingress = meta.getOperator();
  net::Server::Config serverConfig;
  ASSERT_TRUE(serverConfig.groups(0).set_network_type(net::Address::LOCAL));
  ASSERT_TRUE(serverConfig.groups(0).processor().set_http_auth_token(""));
  ASSERT_TRUE(serverConfig.groups(0).processor().set_http_access_level("admin"));
  net::Server server(serverConfig);
  ASSERT_OK(server.addSerdeService(meta.getService()));
  ASSERT_OK(server.setup());
  ASSERT_OK(server.start());
  const auto address = server.groups().front()->addressList().front();
  auto &policy = config.mock_meta().root_access();
  ASSERT_TRUE(policy.atomicallyUpdate(std::string_view("allow_ips = ['127.0.0.2']"), true));
  ASSERT_TRUE(policy.atomicallyUpdate(std::string_view("enable = ['rm']"), true));
  UserInfo user = SUPER_USER;
  auto mkdir = [&](const char *name) { return folly::coro::blockingWait(ingress.mkdirs({user, name, p777, true})); };
  auto exists = [&](const char *name) { return folly::coro::blockingWait(ingress.stat({user, name, AtFlags()})); };
  ASSERT_OK(mkdir("remove-target"));
  RemoveReq remove(SUPER_USER, PathAt("remove-target"), AtFlags(), false);
  remove.clientIp = "127.0.0.2";
  remove.forward = flat::NodeId(42);
  expectError(callFrom(address, "127.0.0.3", remove));
  ASSERT_OK(exists("remove-target"));
  auto rsp = callFrom(address, "127.0.0.2", remove);
  ASSERT_TRUE(rsp.count("value")) << folly::toJson(rsp);
  ASSERT_ERROR(exists("remove-target"), MetaCode::kNotFound);

  ASSERT_TRUE(policy.atomicallyUpdate(std::string_view("enable = ['recursive_rm']"), true));
  ASSERT_OK(mkdir("ordinary-target"));
  remove = RemoveReq(SUPER_USER, PathAt("ordinary-target"), AtFlags(), false);
  rsp = callFrom(address, "127.0.0.3", remove);
  ASSERT_TRUE(rsp.count("value")) << folly::toJson(rsp);
  ASSERT_ERROR(exists("ordinary-target"), MetaCode::kNotFound);

  ASSERT_OK(mkdir("recursive-target/child"));
  remove = RemoveReq(SUPER_USER, PathAt("recursive-target"), AtFlags(), true);
  expectError(callFrom(address, "127.0.0.3", remove));
  ASSERT_OK(exists("recursive-target/child"));
  // A hot update applies to the next request without reconnecting the service.
  ASSERT_TRUE(policy.atomicallyUpdate(std::string_view("allow_ips = ['127.0.0.3']"), true));
  rsp = callFrom(address, "127.0.0.3", remove);
  ASSERT_TRUE(rsp.count("value")) << folly::toJson(rsp);
  ASSERT_ERROR(exists("recursive-target"), MetaCode::kNotFound);

  ASSERT_OK(mkdir("trash/root-access"));
  ASSERT_OK(mkdir("rename-target"));
  ASSERT_TRUE(policy.atomicallyUpdate(std::string_view("allow_ips = []"), true));
  RenameReq rename(SUPER_USER, PathAt("rename-target"), PathAt("renamed"));
  rsp = callFrom(address, "127.0.0.3", rename);
  ASSERT_TRUE(rsp.count("value")) << folly::toJson(rsp);
  rename = RenameReq(SUPER_USER, PathAt("renamed"), PathAt("trash/root-access/trash-target"), true);
  expectError(callFrom(address, "127.0.0.3", rename));
  ASSERT_OK(exists("renamed"));
  ASSERT_TRUE(policy.atomicallyUpdate(std::string_view("allow_ips = ['127.0.0.3']"), true));
  rsp = callFrom(address, "127.0.0.3", rename);
  ASSERT_TRUE(rsp.count("value")) << folly::toJson(rsp);
  ASSERT_ERROR(exists("renamed"), MetaCode::kNotFound);

  // Non-root deletion still follows normal inode permissions, even with an empty whitelist.
  ASSERT_TRUE(policy.atomicallyUpdate(std::string_view("enable = ['rm']"), true));
  ASSERT_TRUE(policy.atomicallyUpdate(std::string_view("allow_ips = []"), true));
  ASSERT_OK(mkdir("public/child"));
  remove = RemoveReq(SUPER_USER, PathAt("public/child"), AtFlags(), false);
  remove.user.uid = Uid(123);
  remove.user.gid = Gid(123);
  rsp = callFrom(address, "127.0.0.3", remove);
  ASSERT_TRUE(rsp.count("value")) << folly::toJson(rsp);
  ASSERT_ERROR(exists("public/child"), MetaCode::kNotFound);

  ASSERT_TRUE(policy.atomicallyUpdate(std::string_view("enable = []"), true));
  remove = RemoveReq(SUPER_USER, PathAt("public"), AtFlags(), false);
  rsp = callFrom(address, "127.0.0.3", remove);
  ASSERT_TRUE(rsp.count("value")) << folly::toJson(rsp);
  ASSERT_ERROR(exists("public"), MetaCode::kNotFound);

  // Exercise the same RPC ingress with token authentication and arbitrary-UID support.
  auto root = folly::coro::blockingWait([&]() -> CoTryTask<UserAttr> {
    auto txn = this->kvEngine()->createReadWriteTransaction();
    core::UserStore store;
    auto attr = co_await store.addUser(*txn, Uid(0), "root", {}, true);
    CO_RETURN_ON_ERROR(attr);
    CO_RETURN_ON_ERROR(co_await txn->commit());
    co_return *attr;
  }());
  ASSERT_OK(root);
  user = UserInfo(root->uid, root->gid, root->token);
  ASSERT_TRUE(config.mock_meta().set_authenticate(true));
  ASSERT_TRUE(config.mock_meta().set_authenticate_allow_any_uid(true));
  ASSERT_TRUE(policy.atomicallyUpdate(std::string_view("enable = ['rm']"), true));
  ASSERT_TRUE(policy.atomicallyUpdate(std::string_view("allow_ips = ['127.0.0.2']"), true));

  ASSERT_OK(mkdir("auth-target"));
  remove = RemoveReq(user, PathAt("auth-target"), AtFlags(), false);
  remove.user.token.clear();
  expectError(callFrom(address, "127.0.0.3", remove));  // IP policy precedes token validation.
  expectError(callFrom(address, "127.0.0.2", remove), StatusCode::kAuthenticationFail);
  ASSERT_OK(exists("auth-target"));
  remove.user = user;
  expectError(callFrom(address, "127.0.0.3", remove));  // A valid root token does not bypass IP policy.
  rsp = callFrom(address, "127.0.0.2", remove);
  ASSERT_TRUE(rsp.count("value")) << folly::toJson(rsp);
  ASSERT_ERROR(exists("auth-target"), MetaCode::kNotFound);

  ASSERT_OK(mkdir("auth-trash-source"));
  rename = RenameReq(user, PathAt("auth-trash-source"), PathAt("trash/root-access/auth-trash-target"));
  expectError(callFrom(address, "127.0.0.3", rename));  // Root cannot bypass the flag requirement.
  expectError(callFrom(address, "127.0.0.2", rename));
  ASSERT_OK(exists("auth-trash-source"));
  rename = RenameReq(user, PathAt("auth-trash-source"), PathAt("trash/root-access/auth-trash-target"), true);
  expectError(callFrom(address, "127.0.0.3", rename));  // rm also includes move-to-trash.
  rsp = callFrom(address, "127.0.0.2", rename);
  ASSERT_TRUE(rsp.count("value")) << folly::toJson(rsp);
  ASSERT_ERROR(exists("auth-trash-source"), MetaCode::kNotFound);
  ASSERT_OK(exists("trash/root-access/auth-trash-target"));

  ASSERT_OK(mkdir("auth-public/child"));
  remove = RemoveReq(user, PathAt("auth-public/child"), AtFlags(), false);
  remove.user.uid = Uid(123456);
  remove.user.gid = Gid(654321);
  rsp = callFrom(address, "127.0.0.3", remove);  // Effective non-root UID is outside root IP policy.
  ASSERT_TRUE(rsp.count("value")) << folly::toJson(rsp);
  ASSERT_ERROR(exists("auth-public/child"), MetaCode::kNotFound);
}

}  // namespace
}  // namespace hf3fs::meta::server
