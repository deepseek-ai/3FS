#include <arpa/inet.h>
#include <boost/filesystem/operations.hpp>
#include <folly/CancellationToken.h>
#include <folly/FileUtil.h>
#include <folly/ScopeGuard.h>
#include <folly/Synchronized.h>
#include <folly/experimental/TestUtil.h>
#include <folly/experimental/coro/Baton.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/Collect.h>
#include <folly/experimental/coro/Sleep.h>
#include <folly/logging/LogHandler.h>
#include <folly/logging/LogHandlerConfig.h>
#include <folly/logging/LogMessage.h>
#include <folly/logging/LoggerDB.h>
#include <functional>
#include <sys/socket.h>

#include "core/service/ConfigAdminAuth.h"
#include "fbs/core/service/Rpc.h"
#include "storage/service/Components.h"
#include "storage/service/StorageService.h"
#include "tests/GtestHelpers.h"
#include "tests/lib/UnitTestFabric.h"

namespace hf3fs::storage {
namespace {

class AdminAuthMgmtdClient : public hf3fs::test::FakeMgmtdClient {
 public:
  AdminAuthMgmtdClient()
      : FakeMgmtdClient(std::make_shared<flat::RoutingInfo>()) {}

  std::shared_ptr<hf3fs::client::RoutingInfo> getRoutingInfo() override {
    if (missingRouting) return nullptr;
    if (missingRawRouting) return std::make_shared<hf3fs::client::RoutingInfo>();
    return FakeMgmtdClient::getRoutingInfo();
  }

  CoTryTask<mgmtd::ValidateStorageAdminRsp> validateStorageAdmin(const flat::UserInfo &user,
                                                                 Duration timeout) override {
    users.push_back(user);
    timeouts.push_back(timeout);
    if (beforeReply) co_await beforeReply();
    if (responseCode != StatusCode::kOK) co_return makeError(responseCode);
    if (user.token != acceptedToken) co_return makeError(StatusCode::kAuthenticationFail);
    co_return mgmtd::ValidateStorageAdminRsp::create(authenticatedUid);
  }

  status_code_t responseCode = StatusCode::kAuthenticationFail;
  const flat::Token acceptedToken{"storage-admin-test-token"};
  const flat::Uid authenticatedUid{42};
  std::vector<flat::UserInfo> users;
  std::vector<Duration> timeouts;
  std::function<CoTask<void>()> beforeReply;
  bool missingRouting = false;
  bool missingRawRouting = false;
};

// Use a real TCP control-plane address while allowing the untrusted RoCE GID claim to differ.
class ReportedGidTcpSocket : public net::TcpSocket {
 public:
  ReportedGidTcpSocket(int fd, std::optional<folly::IPAddressV4> reportedGid)
      : TcpSocket(fd),
        reportedGid_(reportedGid) {}

  std::optional<folly::IPAddressV4> peerIPFromGID() const override { return reportedGid_; }

 private:
  std::optional<folly::IPAddressV4> reportedGid_;
};

struct AdminCallContext {
  explicit AdminCallContext(RelativeTime receivedAt = RelativeTime::now())
      : AdminCallContext(nullptr, receivedAt) {}

  explicit AdminCallContext(net::TransportPtr transport, RelativeTime receivedAt = RelativeTime::now())
      : ctx(packet, std::move(transport), wrapper, receivedAt) {
    packet.serviceId = StorageSerde<>::kServiceID;
    ctx.setPeerAccessLevel(net::AccessLevel::kAdmin);
  }

  serde::MessagePacket<> packet;
  serde::CallContext::ServiceWrapper wrapper;
  serde::CallContext ctx;
};

class ConfigAuditLogCapture final : public folly::LogHandler {
 public:
  using Message = std::pair<folly::LogLevel, String>;

  void handleMessage(const folly::LogMessage &message, const folly::LogCategory *) override {
    if (message.getMessage().starts_with("Hot update config requested: ")) {
      messages_.wlock()->emplace_back(message.getLevel(), message.getMessage());
    }
  }
  void flush() override {}
  folly::LogHandlerConfig getConfig() const override { return folly::LogHandlerConfig("config_audit_test"); }
  std::vector<Message> messages() const { return *messages_.rlock(); }

 private:
  folly::Synchronized<std::vector<Message>> messages_;
};

class TestStorageAdminAuth : public ::testing::Test {
 protected:
  void SetUp() override {
    config_.targets().set_target_paths({path_.path()});
    config_.targets().set_allow_disk_without_uuid(true);
    config_.storage().admin_auth().set_enabled(true);
    components_ = std::make_unique<Components>(config_);
    mgmtd_ = std::make_shared<AdminAuthMgmtdClient>();
    components_->mgmtdClient = mgmtd_;
    service_ = std::make_unique<StorageService>(components_->storageOperator);

    CPUExecutorGroup executor(1, "admin-auth-test");
    ASSERT_OK(components_->storageTargets.load(executor));
    // The token owner is authoritative even when the request claims UID zero.
    user_ = flat::UserInfo{flat::Uid{0}, flat::Gid{0}, mgmtd_->acceptedToken};
  }

  void TearDown() override {
    service_.reset();
    // Release StorageTargets before the chunk engine they reference is destroyed.
    if (components_) components_->targetMap.release();
    components_.reset();
  }

  CreateTargetReq createRequest(uint32_t id = 1) const {
    CreateTargetReq req;
    req.targetId = TargetId{id};
    req.chainId = ChainId{id};
    req.userInfo = user_;
    return req;
  }

  Path targetPath(uint32_t id = 1) const { return path_.path() / std::to_string(id); }

  void publishNode(flat::NodeType type,
                   std::vector<net::Address> endpoints,
                   flat::NodeId id = flat::NodeId{7},
                   flat::NodeStatus status = flat::NodeStatus::HEARTBEAT_CONNECTING) {
    auto routing = std::make_shared<flat::RoutingInfo>();
    auto &node = routing->nodes[id];
    node.type = type;
    node.status = status;
    node.app.nodeId = id;
    node.app.serviceGroups.emplace_back(std::set<String>{"Core"}, std::move(endpoints));
    mgmtd_->setRoutingInfo(std::move(routing));
  }

  net::IOWorker &peerIOWorker() {
    if (!components_->netClient) {
      components_->netClient = std::make_unique<net::Client>(config_.client(), "AdminAuthPeer");
    }
    return components_->netClient->ioWorker();
  }

  Result<net::TransportPtr> makePeerTransport(net::Address source,
                                              std::optional<folly::IPAddressV4> reportedGid = std::nullopt) {
    FdWrapper listener(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0));
    FdWrapper peer(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0));
    if (!listener.valid() || !peer.valid()) return makeError(RPCCode::kSocketError);

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::bind(listener, reinterpret_cast<sockaddr *>(&address), sizeof(address)) || ::listen(listener, 1)) {
      return makeError(RPCCode::kSocketError);
    }
    socklen_t length = sizeof(address);
    if (::getsockname(listener, reinterpret_cast<sockaddr *>(&address), &length)) {
      return makeError(RPCCode::kSocketError);
    }
    sockaddr_in peerAddress{};
    peerAddress.sin_family = AF_INET;
    peerAddress.sin_addr.s_addr = source.ip;
    // An ephemeral source port intentionally differs from the node's published listening port.
    if (::bind(peer, reinterpret_cast<sockaddr *>(&peerAddress), sizeof(peerAddress)) ||
        ::connect(peer, reinterpret_cast<sockaddr *>(&address), sizeof(address))) {
      return makeError(RPCCode::kSocketError);
    }
    FdWrapper accepted(::accept4(listener, nullptr, nullptr, SOCK_CLOEXEC));
    if (!accepted.valid()) return makeError(RPCCode::kSocketError);
    auto socket = std::make_unique<ReportedGidTcpSocket>(accepted.release(), reportedGid);
    RETURN_ON_ERROR(socket->init());
    peers_.push_back(std::move(peer));
    return net::Transport::create(std::move(socket), peerIOWorker(), net::Address::TCP);
  }

  Result<net::TransportPtr> makeUnixTransport() {
    int sockets[2];
    if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets)) return makeError(RPCCode::kSocketError);
    FdWrapper peer(sockets[0]);
    auto socket = std::make_unique<net::TcpSocket>(sockets[1]);
    RETURN_ON_ERROR(socket->init(true));
    peers_.push_back(std::move(peer));
    return net::Transport::create(std::move(socket), peerIOWorker(), net::Address::UNIX);
  }

  void expectAbsent(uint32_t id = 1) {
    EXPECT_TRUE(components_->targetMap.getByTargetId(TargetId{id}).hasError());
    EXPECT_FALSE(boost::filesystem::exists(targetPath(id)));
  }

  void expectOnline(uint32_t id = 1) {
    auto target = components_->targetMap.getByTargetId(TargetId{id});
    ASSERT_OK(target);
    EXPECT_EQ((*target)->localState, flat::LocalTargetState::ONLINE);
    EXPECT_FALSE((*target)->offlineUponUserRequest);
    EXPECT_TRUE(boost::filesystem::exists(targetPath(id)));
  }

  void expectOffline(uint32_t id = 1) {
    auto target = components_->targetMap.getByTargetId(TargetId{id});
    ASSERT_OK(target);
    EXPECT_EQ((*target)->localState, flat::LocalTargetState::OFFLINE);
    EXPECT_TRUE((*target)->offlineUponUserRequest);
    EXPECT_TRUE(boost::filesystem::exists(targetPath(id)));
  }

  folly::test::TemporaryDirectory path_;
  Components::Config config_;
  std::shared_ptr<AdminAuthMgmtdClient> mgmtd_;
  std::unique_ptr<Components> components_;
  std::unique_ptr<StorageService> service_;
  flat::UserInfo user_;
  std::vector<FdWrapper> peers_;
};

TEST_F(TestStorageAdminAuth, RejectsAllManagementOperationsBeforeChangingTargets) {
  ASSERT_OK(components_->storageTargets.create(createRequest()));
  const auto sentinel = targetPath() / "admin-auth-sentinel";
  ASSERT_TRUE(folly::writeFile(std::string{"preserve-target-data"}, sentinel.c_str()));

  // An admin network peer and HTTP transport classification do not replace user authentication.
  for (bool http : {false, true}) {
    AdminCallContext call;
    call.ctx.setHttp(http);
    ASSERT_ERROR(folly::coro::blockingWait(service_->createTarget(call.ctx, createRequest(2))),
                 StatusCode::kAuthenticationFail);
    expectAbsent(2);

    OfflineTargetReq offline;
    offline.targetId = TargetId{1};
    offline.force = true;
    offline.userInfo = user_;
    ASSERT_ERROR(folly::coro::blockingWait(service_->offlineTarget(call.ctx, offline)),
                 StatusCode::kAuthenticationFail);
    expectOnline();
  }

  ASSERT_OK(components_->targetMap.offlineTarget(TargetId{1}));
  for (bool http : {false, true}) {
    AdminCallContext call;
    call.ctx.setHttp(http);
    RemoveTargetReq remove;
    remove.targetId = TargetId{1};
    remove.force = true;
    remove.userInfo = user_;
    ASSERT_ERROR(folly::coro::blockingWait(service_->removeTarget(call.ctx, remove)), StatusCode::kAuthenticationFail);
    expectOffline();

    EnableTargetReq enable;
    enable.targetId = TargetId{1};
    enable.userInfo = user_;
    ASSERT_ERROR(folly::coro::blockingWait(service_->enableTarget(call.ctx, enable)), StatusCode::kAuthenticationFail);
    expectOffline();
  }
  ASSERT_EQ(mgmtd_->users.size(), 8);
  for (const auto &user : mgmtd_->users) EXPECT_EQ(user, user_);
  std::string contents;
  ASSERT_TRUE(folly::readFile(sentinel.c_str(), contents));
  EXPECT_EQ(contents, "preserve-target-data");
}

TEST_F(TestStorageAdminAuth, ExecutesManagementOperationsAfterAuthorization) {
  mgmtd_->responseCode = StatusCode::kOK;
  AdminCallContext call;
  ASSERT_OK(folly::coro::blockingWait(service_->createTarget(call.ctx, createRequest())));
  expectOnline();

  EnableTargetReq enable;
  enable.targetId = TargetId{1};
  enable.userInfo = user_;
  ASSERT_OK(folly::coro::blockingWait(service_->enableTarget(call.ctx, enable)));
  expectOnline();

  OfflineTargetReq offline;
  offline.targetId = TargetId{1};
  offline.force = true;
  offline.userInfo = user_;
  ASSERT_OK(folly::coro::blockingWait(service_->offlineTarget(call.ctx, offline)));
  expectOffline();

  RemoveTargetReq remove;
  remove.targetId = TargetId{1};
  remove.force = true;
  remove.userInfo = user_;
  ASSERT_OK(folly::coro::blockingWait(service_->removeTarget(call.ctx, remove)));
  expectAbsent();
  EXPECT_EQ(mgmtd_->users.size(), 4);
}

TEST_F(TestStorageAdminAuth, PreservesCompatibilityOnlyWhileDisabled) {
  config_.storage().admin_auth().set_enabled(false);
  user_ = {};
  AdminCallContext call;
  ASSERT_OK(folly::coro::blockingWait(service_->createTarget(call.ctx, createRequest())));
  expectOnline();

  // Enabling authentication immediately rejects the same legacy, tokenless caller.
  config_.storage().admin_auth().set_enabled(true);
  OfflineTargetReq offline;
  offline.targetId = TargetId{1};
  offline.force = true;
  ASSERT_ERROR(folly::coro::blockingWait(service_->offlineTarget(call.ctx, offline)), StatusCode::kAuthenticationFail);
  expectOnline();
  EXPECT_TRUE(mgmtd_->users.empty());
}

TEST_F(TestStorageAdminAuth, RejectsMissingTokenBeforeContactingMgmtd) {
  mgmtd_->responseCode = StatusCode::kOK;
  auto req = createRequest();
  req.userInfo.token.clear();
  AdminCallContext call;
  ASSERT_ERROR(folly::coro::blockingWait(service_->createTarget(call.ctx, req)), StatusCode::kAuthenticationFail);
  expectAbsent();
  EXPECT_TRUE(mgmtd_->users.empty());
}

TEST_F(TestStorageAdminAuth, MgmtdFailuresNeverAuthorizeExecution) {
  for (status_code_t code : {StatusCode::kAuthenticationFail,
                             MgmtdCode::kNotAdmin,
                             RPCCode::kTimeout,
                             RPCCode::kInvalidMethodID,
                             StatusCode::kNotImplemented}) {
    SCOPED_TRACE(code);
    mgmtd_->responseCode = code;
    AdminCallContext call;
    ASSERT_ERROR(folly::coro::blockingWait(service_->createTarget(call.ctx, createRequest())), code);
    expectAbsent();
  }

  components_->mgmtdClient = nullptr;
  AdminCallContext call;
  EXPECT_TRUE(folly::coro::blockingWait(service_->createTarget(call.ctx, createRequest())).hasError());
  expectAbsent();
}

TEST_F(TestStorageAdminAuth, UsesAuthenticatedIdentityAndDoesNotCacheAuthorization) {
  mgmtd_->responseCode = StatusCode::kOK;
  AdminCallContext call;
  auto first = folly::coro::blockingWait(components_->storageOperator.validateAdmin(user_, call.ctx));
  ASSERT_OK(first);
  EXPECT_EQ(first->uid, mgmtd_->authenticatedUid);
  EXPECT_FALSE(first->storageNode.has_value());
  mgmtd_->responseCode = MgmtdCode::kNotAdmin;
  ASSERT_ERROR(folly::coro::blockingWait(components_->storageOperator.validateAdmin(user_, call.ctx)),
               MgmtdCode::kNotAdmin);
  EXPECT_EQ(mgmtd_->users.size(), 2);
}

TEST_F(TestStorageAdminAuth, ExpiredRequestNeverReachesMgmtd) {
  mgmtd_->responseCode = StatusCode::kOK;
  AdminCallContext call(RelativeTime::now() - 1_s);
  call.packet.timestamp.emplace();
  call.packet.timestamp->timeout = 1;
  ASSERT_ERROR(folly::coro::blockingWait(service_->createTarget(call.ctx, createRequest())), RPCCode::kRequestExpired);
  expectAbsent();
  EXPECT_TRUE(mgmtd_->users.empty());
}

TEST_F(TestStorageAdminAuth, CanceledRequestNeverReachesMgmtd) {
  mgmtd_->responseCode = StatusCode::kOK;
  folly::CancellationSource cancellation;
  cancellation.requestCancellation();
  AdminCallContext call;
  ASSERT_ERROR(
      folly::coro::blockingWait(
          folly::coro::co_withCancellation(cancellation.getToken(), service_->createTarget(call.ctx, createRequest()))),
      StatusCode::kInterrupted);
  expectAbsent();
  EXPECT_TRUE(mgmtd_->users.empty());
}

TEST_F(TestStorageAdminAuth, CancellationDuringAuthorizationPreventsExecution) {
  mgmtd_->responseCode = StatusCode::kOK;
  folly::CancellationSource cancellation;
  mgmtd_->beforeReply = [&]() -> CoTask<void> {
    cancellation.requestCancellation();
    co_return;
  };
  AdminCallContext call;
  ASSERT_ERROR(
      folly::coro::blockingWait(
          folly::coro::co_withCancellation(cancellation.getToken(), service_->createTarget(call.ctx, createRequest()))),
      StatusCode::kInterrupted);
  expectAbsent();
  EXPECT_EQ(mgmtd_->users.size(), 1);
}

TEST_F(TestStorageAdminAuth, RechecksRequestDeadlineAfterSuccessfulAuthorization) {
  mgmtd_->responseCode = StatusCode::kOK;
  AdminCallContext call(RelativeTime::now() - 1_s);
  call.packet.timestamp.emplace();
  call.packet.timestamp->timeout = (60_s).asUs().count();
  mgmtd_->beforeReply = [&]() -> CoTask<void> {
    // Advance the logical deadline after admission, without depending on scheduler timing.
    call.packet.timestamp->timeout = 1;
    co_return;
  };
  ASSERT_ERROR(folly::coro::blockingWait(service_->createTarget(call.ctx, createRequest())), RPCCode::kRequestExpired);
  expectAbsent();
  ASSERT_EQ(mgmtd_->users.size(), 1);
}

TEST_F(TestStorageAdminAuth, SuccessfulReplyAfterAuthBudgetDoesNotExecute) {
  config_.storage().admin_auth().set_timeout(1_ms);
  mgmtd_->responseCode = StatusCode::kOK;
  mgmtd_->beforeReply = []() -> CoTask<void> { co_await folly::coro::sleep(20_ms); };
  AdminCallContext call;
  EXPECT_TRUE(folly::coro::blockingWait(service_->createTarget(call.ctx, createRequest())).hasError());
  expectAbsent();
}

TEST_F(TestStorageAdminAuth, BoundsMgmtdTimeoutByRemainingRequestBudget) {
  config_.storage().admin_auth().set_timeout(5_s);
  mgmtd_->responseCode = StatusCode::kOK;
  AdminCallContext call;
  call.packet.timestamp.emplace();
  call.packet.timestamp->timeout = (1_s).asUs().count();
  ASSERT_OK(folly::coro::blockingWait(components_->storageOperator.validateAdmin(user_, call.ctx)));
  ASSERT_EQ(mgmtd_->timeouts.size(), 1);
  EXPECT_GT(mgmtd_->timeouts.front(), Duration::zero());
  EXPECT_LE(mgmtd_->timeouts.front(), 1_s);
}

TEST_F(TestStorageAdminAuth, RejectsExcessConcurrentValidationWithoutQueuing) {
  ASSERT_OK(config_.storage().atomicallyUpdate(std::string_view{"[admin_auth]\nmax_concurrency = 1\n"}));
  mgmtd_->responseCode = StatusCode::kOK;
  folly::coro::Baton entered;
  folly::coro::Baton release;
  mgmtd_->beforeReply = [&]() -> CoTask<void> {
    if (mgmtd_->users.size() == 1) {
      entered.post();
      co_await release;
    }
  };

  AdminCallContext firstCall;
  AdminCallContext secondCall;
  AdminCallContext thirdCall;
  auto firstReq = createRequest(1);
  auto secondReq = createRequest(2);
  auto thirdReq = createRequest(3);
  auto second = [&]() -> CoTask<std::pair<Result<CreateTargetRsp>, Result<CreateTargetRsp>>> {
    co_await entered;
    auto rejected = co_await service_->createTarget(secondCall.ctx, secondReq);
    // Increasing the limit admits another request while the first validation is still in flight.
    EXPECT_TRUE(config_.storage().atomicallyUpdate(std::string_view{"[admin_auth]\nmax_concurrency = 2\n"}));
    auto admitted = co_await service_->createTarget(thirdCall.ctx, thirdReq);
    release.post();
    co_return std::make_pair(std::move(rejected), std::move(admitted));
  };
  auto [firstResult, secondResult] =
      folly::coro::blockingWait(folly::coro::collectAll(service_->createTarget(firstCall.ctx, firstReq), second()));
  ASSERT_OK(firstResult);
  ASSERT_ERROR(secondResult.first, RPCCode::kRequestRefused);
  ASSERT_OK(secondResult.second);
  expectOnline(1);
  expectAbsent(2);
  expectOnline(3);
  EXPECT_EQ(mgmtd_->users.size(), 2);
}

TEST_F(TestStorageAdminAuth, RegisteredStoragePeerExecutesAllManagementOperationsWithoutToken) {
  const auto endpoint = net::Address::fromString("127.0.0.2:8000", net::Address::RDMA);
  publishNode(flat::NodeType::STORAGE, {endpoint});
  auto transport = makePeerTransport(endpoint);
  ASSERT_OK(transport);
  ASSERT_EQ((*transport)->peerIP(), endpoint.toFollyIP());
  AdminCallContext call(*transport);
  // The claimed UID is not the identity of a trusted storage connection.
  user_ = flat::UserInfo{flat::Uid{999}, flat::Gid{999}, ""};
  auto identity = folly::coro::blockingWait(components_->storageOperator.validateAdmin(user_, call.ctx));
  ASSERT_OK(identity);
  EXPECT_EQ(identity->storageNode, flat::NodeId{7});
  EXPECT_EQ(identity->uid, flat::Uid{0});

  ASSERT_OK(folly::coro::blockingWait(service_->createTarget(call.ctx, createRequest())));
  expectOnline();
  EnableTargetReq enable;
  enable.targetId = TargetId{1};
  enable.userInfo = user_;
  ASSERT_OK(folly::coro::blockingWait(service_->enableTarget(call.ctx, enable)));
  OfflineTargetReq offline;
  offline.targetId = TargetId{1};
  offline.force = true;
  offline.userInfo = user_;
  ASSERT_OK(folly::coro::blockingWait(service_->offlineTarget(call.ctx, offline)));
  expectOffline();
  RemoveTargetReq remove;
  remove.targetId = TargetId{1};
  remove.force = true;
  remove.userInfo = user_;
  ASSERT_OK(folly::coro::blockingWait(service_->removeTarget(call.ctx, remove)));
  expectAbsent();
  EXPECT_TRUE(mgmtd_->users.empty());
}

TEST_F(TestStorageAdminAuth, OtherNodeTypesStillRequireMgmtdUserAuthorization) {
  const auto endpoint = net::Address::fromString("127.0.0.2:8000");
  auto transport = makePeerTransport(endpoint);
  ASSERT_OK(transport);
  AdminCallContext call(*transport);
  for (auto type : {flat::NodeType::META,
                    flat::NodeType::MGMTD,
                    flat::NodeType::CLIENT,
                    flat::NodeType::EC_WORKER,
                    flat::NodeType::GC_WORKER}) {
    SCOPED_TRACE(static_cast<int>(type));
    publishNode(type, {endpoint});
    ASSERT_ERROR(folly::coro::blockingWait(service_->createTarget(call.ctx, createRequest())),
                 StatusCode::kAuthenticationFail);
    expectAbsent();
  }
  EXPECT_EQ(mgmtd_->users.size(), 5);
  mgmtd_->responseCode = StatusCode::kOK;
  auto identity = folly::coro::blockingWait(components_->storageOperator.validateAdmin(user_, call.ctx));
  ASSERT_OK(identity);
  EXPECT_EQ(identity->uid, mgmtd_->authenticatedUid);
  EXPECT_FALSE(identity->storageNode.has_value());
}

TEST_F(TestStorageAdminAuth, UnknownPeerAndMissingRoutingStillRequireUserAuthorization) {
  publishNode(flat::NodeType::STORAGE, {net::Address::fromString("127.0.0.2:8000")});
  auto transport = makePeerTransport(net::Address::fromString("127.0.0.3:8000"));
  ASSERT_OK(transport);
  AdminCallContext call(*transport);
  ASSERT_ERROR(folly::coro::blockingWait(service_->createTarget(call.ctx, createRequest())),
               StatusCode::kAuthenticationFail);
  mgmtd_->missingRouting = true;
  ASSERT_ERROR(folly::coro::blockingWait(service_->createTarget(call.ctx, createRequest())),
               StatusCode::kAuthenticationFail);
  mgmtd_->missingRouting = false;
  mgmtd_->missingRawRouting = true;
  ASSERT_ERROR(folly::coro::blockingWait(service_->createTarget(call.ctx, createRequest())),
               StatusCode::kAuthenticationFail);
  mgmtd_->missingRawRouting = false;
  mgmtd_->setRoutingInfo(std::make_shared<flat::RoutingInfo>());
  ASSERT_ERROR(folly::coro::blockingWait(service_->createTarget(call.ctx, createRequest())),
               StatusCode::kAuthenticationFail);
  expectAbsent();
  EXPECT_EQ(mgmtd_->users.size(), 4);
}

TEST_F(TestStorageAdminAuth, RoutingChangesRevokeStorageTrustOnExistingConnection) {
  const auto endpoint = net::Address::fromString("127.0.0.2:8000");
  auto transport = makePeerTransport(endpoint);
  ASSERT_OK(transport);
  AdminCallContext call(*transport);
  user_.token.clear();
  publishNode(flat::NodeType::STORAGE, {endpoint});
  ASSERT_OK(folly::coro::blockingWait(components_->storageOperator.validateAdmin(user_, call.ctx)));

  publishNode(flat::NodeType::META, {endpoint});
  ASSERT_ERROR(folly::coro::blockingWait(components_->storageOperator.validateAdmin(user_, call.ctx)),
               StatusCode::kAuthenticationFail);
  publishNode(flat::NodeType::STORAGE, {endpoint});
  ASSERT_OK(folly::coro::blockingWait(components_->storageOperator.validateAdmin(user_, call.ctx)));
  publishNode(flat::NodeType::STORAGE, {net::Address::fromString("127.0.0.3:8000")});
  ASSERT_ERROR(folly::coro::blockingWait(components_->storageOperator.validateAdmin(user_, call.ctx)),
               StatusCode::kAuthenticationFail);
  mgmtd_->setRoutingInfo(std::make_shared<flat::RoutingInfo>());
  ASSERT_ERROR(folly::coro::blockingWait(components_->storageOperator.validateAdmin(user_, call.ctx)),
               StatusCode::kAuthenticationFail);
  EXPECT_TRUE(mgmtd_->users.empty());
}

TEST_F(TestStorageAdminAuth, MatchesEveryPublishedIpAcrossServiceGroupsAndAddressProtocols) {
  const auto first = net::Address::fromString("127.0.0.2:8000");
  const auto second = net::Address::fromString("127.0.0.3:9000");
  user_.token.clear();
  for (auto protocol : {net::Address::TCP, net::Address::RDMA, net::Address::IPoIB}) {
    auto routing = std::make_shared<flat::RoutingInfo>();
    auto &node = routing->nodes[flat::NodeId{7}];
    node.type = flat::NodeType::STORAGE;
    node.app.nodeId = flat::NodeId{7};
    // Routing membership, rather than heartbeat status, determines storage identity.
    node.status = flat::NodeStatus::HEARTBEAT_FAILED;
    node.app.serviceGroups.emplace_back(std::set<String>{"StorageSerde"},
                                        std::vector<net::Address>{{first.ip, first.port, protocol}});
    node.app.serviceGroups.emplace_back(std::set<String>{"Core"},
                                        std::vector<net::Address>{{second.ip, second.port, protocol}});
    mgmtd_->setRoutingInfo(std::move(routing));
    for (const auto &endpoint : {first, second}) {
      auto transport = makePeerTransport(endpoint);
      ASSERT_OK(transport);
      AdminCallContext call(*transport);
      auto identity = folly::coro::blockingWait(components_->storageOperator.validateAdmin(user_, call.ctx));
      ASSERT_OK(identity);
      EXPECT_EQ(identity->storageNode, flat::NodeId{7});
    }
  }
  EXPECT_TRUE(mgmtd_->users.empty());
}

TEST_F(TestStorageAdminAuth, PeerReportedGidCannotImpersonateRegisteredStorage) {
  const auto registered = net::Address::fromString("127.0.0.2:8000", net::Address::RDMA);
  const auto actualPeer = net::Address::fromString("127.0.0.3:8000");
  publishNode(flat::NodeType::STORAGE, {registered});
  auto transport = makePeerTransport(actualPeer, registered.toFollyIP());
  ASSERT_OK(transport);
  ASSERT_EQ((*transport)->peerIP(), actualPeer.toFollyIP());
  ASSERT_EQ((*transport)->peerIPFromGID(), registered.toFollyIP());
  AdminCallContext call(*transport);
  ASSERT_ERROR(folly::coro::blockingWait(service_->createTarget(call.ctx, createRequest())),
               StatusCode::kAuthenticationFail);
  EXPECT_EQ(mgmtd_->users.size(), 1);
  user_.token.clear();
  ASSERT_ERROR(folly::coro::blockingWait(service_->createTarget(call.ctx, createRequest())),
               StatusCode::kAuthenticationFail);
  expectAbsent();
  EXPECT_EQ(mgmtd_->users.size(), 1);
}

TEST_F(TestStorageAdminAuth, RejectsInvalidEndpointsNullTransportAndUnixPeer) {
  const auto peer = net::Address::fromString("127.0.0.2:8000");
  auto transport = makePeerTransport(peer);
  ASSERT_OK(transport);
  AdminCallContext call(*transport);
  user_.token.clear();
  for (auto endpoint : {net::Address{peer.ip, 8000, net::Address::LOCAL},
                        net::Address{peer.ip, 8000, net::Address::UNIX},
                        net::Address{peer.ip, 0, net::Address::TCP},
                        net::Address{0, 8000, net::Address::TCP}}) {
    publishNode(flat::NodeType::STORAGE, {endpoint});
    ASSERT_ERROR(folly::coro::blockingWait(components_->storageOperator.validateAdmin(user_, call.ctx)),
                 StatusCode::kAuthenticationFail);
  }
  publishNode(flat::NodeType::STORAGE, {peer}, flat::NodeId{0});
  ASSERT_ERROR(folly::coro::blockingWait(components_->storageOperator.validateAdmin(user_, call.ctx)),
               StatusCode::kAuthenticationFail);
  publishNode(flat::NodeType::STORAGE, {peer});
  AdminCallContext withoutTransport;
  ASSERT_ERROR(folly::coro::blockingWait(components_->storageOperator.validateAdmin(user_, withoutTransport.ctx)),
               StatusCode::kAuthenticationFail);

  auto unixTransport = makeUnixTransport();
  ASSERT_OK(unixTransport);
  ASSERT_EQ((*unixTransport)->peerIP().toLong(), 0);
  publishNode(flat::NodeType::STORAGE,
              {net::Address{0, 8000, net::Address::TCP}, net::Address{0, 8000, net::Address::UNIX}});
  AdminCallContext unixCall(*unixTransport);
  ASSERT_ERROR(folly::coro::blockingWait(components_->storageOperator.validateAdmin(user_, unixCall.ctx)),
               StatusCode::kAuthenticationFail);
  EXPECT_TRUE(mgmtd_->users.empty());
}

TEST_F(TestStorageAdminAuth, StoragePeerExemptionDoesNotBypassRequestCancellationOrExpiry) {
  const auto endpoint = net::Address::fromString("127.0.0.2:8000");
  publishNode(flat::NodeType::STORAGE, {endpoint});
  auto transport = makePeerTransport(endpoint);
  ASSERT_OK(transport);
  user_.token.clear();
  AdminCallContext expired(*transport, RelativeTime::now() - 1_s);
  expired.packet.timestamp.emplace();
  expired.packet.timestamp->timeout = 1;
  ASSERT_ERROR(folly::coro::blockingWait(service_->createTarget(expired.ctx, createRequest())),
               RPCCode::kRequestExpired);
  folly::CancellationSource cancellation;
  cancellation.requestCancellation();
  AdminCallContext canceled(*transport);
  ASSERT_ERROR(folly::coro::blockingWait(
                   folly::coro::co_withCancellation(cancellation.getToken(),
                                                    service_->createTarget(canceled.ctx, createRequest()))),
               StatusCode::kInterrupted);
  expectAbsent();
  EXPECT_TRUE(mgmtd_->users.empty());
}

TEST_F(TestStorageAdminAuth, CoreConfigAcceptsRegisteredServiceIpsUntilDisabledOrRemoved) {
  const auto peer = net::Address::fromString("192.0.2.1:8000");
  auto validate = core::configAdminValidator(mgmtd_);
  auto authorize = [&](const flat::UserInfo &user) { return folly::coro::blockingWait(validate(peer.ip, user, 1_s)); };
  for (auto type : {flat::NodeType::MGMTD,
                    flat::NodeType::META,
                    flat::NodeType::STORAGE,
                    flat::NodeType::GC_WORKER,
                    flat::NodeType::EC_WORKER,
                    flat::NodeType::META_CACHE_DIRECTORY}) {
    SCOPED_TRACE(magic_enum::enum_name(type));
    publishNode(type, {peer}, flat::NodeId{7}, flat::NodeStatus::HEARTBEAT_FAILED);
    ASSERT_OK(authorize({}));
    ASSERT_OK(authorize(user_));
    publishNode(type, {peer}, flat::NodeId{7}, flat::NodeStatus::DISABLED);
    ASSERT_ERROR(authorize({}), StatusCode::kAuthenticationFail);
  }
  for (auto type : {flat::NodeType::CLIENT, flat::NodeType::FUSE, flat::NodeType::KVCACHE, flat::NodeType::VECACHE}) {
    publishNode(type, {peer});
    ASSERT_ERROR(authorize({}), StatusCode::kAuthenticationFail);
  }
  publishNode(flat::NodeType::STORAGE, {peer});
  ASSERT_OK(authorize({}));
  mgmtd_->setRoutingInfo(std::make_shared<flat::RoutingInfo>());
  ASSERT_ERROR(authorize({}), StatusCode::kAuthenticationFail);
  EXPECT_TRUE(mgmtd_->users.empty());
}

TEST_F(TestStorageAdminAuth, CoreConfigFallsBackToTokenForUnconfirmedPeers) {
  const auto peer = net::Address::fromString("127.0.0.2:8000");
  const auto linkLocal = net::Address::fromString("169.254.100.1:8000");
  const auto advertised = net::Address::fromString("192.0.2.2:9000", net::Address::RDMA);
  publishNode(flat::NodeType::META, {advertised, peer, linkLocal});
  auto transport = makePeerTransport(peer, advertised.toFollyIP());
  ASSERT_OK(transport);
  AdminCallContext call(*transport);
  auto validate = core::configAdminValidator(mgmtd_);
  core::ConfigAdminAuth auth(validate);
  // The socket supplies a registered loopback address, while its GID claims the service IP.
  ASSERT_ERROR(folly::coro::blockingWait(auth.authorize({}, call.ctx)), StatusCode::kAuthenticationFail);
  ASSERT_ERROR(folly::coro::blockingWait(validate(linkLocal.ip, {}, 1_s)), StatusCode::kAuthenticationFail);
  ASSERT_OK(folly::coro::blockingWait(validate(advertised.ip, {}, 1_s)));
  mgmtd_->missingRouting = true;
  ASSERT_ERROR(folly::coro::blockingWait(validate(advertised.ip, {}, 1_s)), StatusCode::kAuthenticationFail);
  mgmtd_->missingRouting = false;
  mgmtd_->missingRawRouting = true;
  ASSERT_ERROR(folly::coro::blockingWait(validate(advertised.ip, {}, 1_s)), StatusCode::kAuthenticationFail);
  ASSERT_TRUE(mgmtd_->users.empty());
  mgmtd_->responseCode = StatusCode::kOK;
  ASSERT_OK(folly::coro::blockingWait(validate(advertised.ip, user_, 1_s)));
  EXPECT_EQ(mgmtd_->users.size(), 1);
}

TEST_F(TestStorageAdminAuth, CoreConfigAuditsAuthorizedPatchAndVerifiedIdentity) {
  const auto peer = net::Address::fromString("127.0.0.2:8000");
  const auto advertised = net::Address::fromString("192.0.2.2:9000", net::Address::RDMA);
  publishNode(flat::NodeType::META, {advertised});
  auto transport = makePeerTransport(peer, advertised.toFollyIP());
  ASSERT_OK(transport);
  AdminCallContext call(*transport);
  core::ConfigAdminAuth auth(core::configAdminValidator(mgmtd_));
  auto req =
      core::HotUpdateConfigReq::create("[server.meta]\nauthenticate = true\nlog_path = \"audit.log\"\n", true, user_);

  auto *category = folly::LoggerDB::get().getCategory("");
  auto handlers = category->getHandlers();
  SCOPE_EXIT { category->replaceHandlers(std::move(handlers)); };
  auto logs = std::make_shared<ConfigAuditLogCapture>();
  category->addHandler(logs);

  ASSERT_ERROR(folly::coro::blockingWait(auth.authorize(req, call.ctx)), StatusCode::kAuthenticationFail);
  EXPECT_TRUE(logs->messages().empty());

  mgmtd_->responseCode = StatusCode::kOK;
  ASSERT_OK(folly::coro::blockingWait(auth.authorize(req, call.ctx)));
  const auto messages = logs->messages();
  ASSERT_EQ(messages.size(), 1);
  EXPECT_EQ(messages.front().first, folly::LogLevel::CRITICAL);
  EXPECT_EQ(messages.front().second,
            "Hot update config requested: source_ip=127.0.0.2 uid=42 node_id=unknown claimed_uid=0 render=true "
            R"(update="[server.meta]\\nauthenticate = true\\nlog_path = \\"audit.log\\"\\n")");
}

TEST(TestCoreConfigAdminAuth, RejectsExpiredAndCanceledRequestsBeforeGrantingPeerExemption) {
  int validations = 0;
  core::ConfigAdminAuth auth(
      [&](uint32_t, const flat::UserInfo &, Duration) -> CoTryTask<core::ConfigAdminAuth::Identity> {
        ++validations;
        co_return core::ConfigAdminAuth::Identity(flat::NodeId{7});
      });
  AdminCallContext expired(RelativeTime::now() - 1_s);
  expired.packet.timestamp.emplace();
  expired.packet.timestamp->timeout = 1;
  ASSERT_ERROR(folly::coro::blockingWait(auth.authorize({}, expired.ctx)), RPCCode::kRequestExpired);
  AdminCallContext call;
  folly::CancellationSource cancel;
  cancel.requestCancellation();
  ASSERT_ERROR(
      folly::coro::blockingWait(folly::coro::co_withCancellation(cancel.getToken(), auth.authorize({}, call.ctx))),
      StatusCode::kInterrupted);
  EXPECT_EQ(validations, 0);
}

}  // namespace
}  // namespace hf3fs::storage
