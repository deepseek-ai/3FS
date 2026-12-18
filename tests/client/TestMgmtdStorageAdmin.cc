#include <folly/executors/ManualExecutor.h>
#include <folly/experimental/coro/Baton.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <thread>

#include "client/mgmtd/MgmtdClientForServer.h"
#include "tests/GtestHelpers.h"
#include "tests/stubs/DummyMgmtdServiceStub.h"

namespace hf3fs::client::tests {
namespace {
struct AuthState {
  folly::coro::Baton release;
  bool gated = false;
  bool failFirst = false;
  status_code_t failure = 0;
  std::vector<Duration> budgets;
  std::vector<net::Address> calls;
};

class AuthStub : public mgmtd::DummyMgmtdServiceStub {
 public:
  using mgmtd::DummyMgmtdServiceStub::validateStorageAdmin;

  AuthStub(AuthState &state, net::Address address)
      : state_(state),
        address_(address) {
    set_getPrimaryMgmtdFunc([address](const mgmtd::GetPrimaryMgmtdReq &) {
      flat::PersistentNodeInfo primary;
      primary.nodeId = flat::NodeId(1);
      primary.serviceGroups.push_back(flat::ServiceGroupInfo{{"Mgmtd"}, {address}});
      return mgmtd::GetPrimaryMgmtdRsp::create(primary);
    });
    set_getRoutingInfoFunc([](const mgmtd::GetRoutingInfoReq &) {
      return mgmtd::GetRoutingInfoRsp::create(std::make_shared<flat::RoutingInfo>());
    });
  }

  CoTryTask<mgmtd::ValidateStorageAdminRsp> validateStorageAdmin(const mgmtd::ValidateStorageAdminReq &req,
                                                                 Duration timeout) override {
    state_.calls.push_back(address_);
    state_.budgets.push_back(timeout);
    if (req.clusterId != "auth-test") co_return makeError(MgmtdCode::kClusterIdMismatch);
    if (state_.gated) co_await state_.release;
    if (state_.failFirst && state_.calls.size() == 1) co_return makeError(RPCCode::kConnectFailed);
    if (state_.failure) co_return makeError(state_.failure);
    co_return mgmtd::ValidateStorageAdminRsp::create(flat::Uid(42));
  }

 private:
  AuthState &state_;
  net::Address address_;
};

class AuthFactory : public MgmtdClient::MgmtdStubFactory {
 public:
  explicit AuthFactory(AuthState &state)
      : state_(state) {}
  std::unique_ptr<mgmtd::IMgmtdServiceStub> create(net::AddressList addresses) override {
    return std::make_unique<AuthStub>(state_, addresses.front());
  }

 private:
  AuthState &state_;
};

class MgmtdStorageAdminTest : public ::testing::Test {
 protected:
  void SetUp() override {
    config_.set_mgmtd_server_addresses(
        {net::Address::from("TCP://127.0.0.1:8000").value(), net::Address::from("TCP://127.0.0.1:8001").value()});
    client_ = std::make_shared<MgmtdClient>("auth-test", std::make_unique<AuthFactory>(state_), config_);
    folly::coro::blockingWait(client_->start(&background_, false));
  }

  void TearDown() override {
    state_.release.post();
    drain();
    auto stopped = client_->stop().scheduleOn(&background_).start();
    drain();
    ASSERT_TRUE(stopped.isReady());
    std::move(stopped).get();
  }

  void drain() {
    while (background_.drain() + caller_.drain() != 0) {
    }
  }

  AuthState state_;
  MgmtdClient::Config config_;
  folly::ManualExecutor background_;
  folly::ManualExecutor caller_;
  std::shared_ptr<MgmtdClient> client_;
};

TEST_F(MgmtdStorageAdminTest, FallsBackOnlyOnTransportFailureWithinBudget) {
  state_.failFirst = true;
  auto result = folly::coro::blockingWait(client_->validateStorageAdmin({}, 1_s));
  ASSERT_OK(result);
  ASSERT_EQ(result->uid, flat::Uid(42));
  ASSERT_EQ(state_.calls.size(), 2);
  ASSERT_LT(state_.budgets[0], 1_s);
  ASSERT_LE(state_.budgets[1], state_.budgets[0]);

  state_.calls.clear();
  state_.failFirst = false;
  state_.failure = StatusCode::kAuthenticationFail;
  ASSERT_ERROR(folly::coro::blockingWait(client_->validateStorageAdmin({}, 1_s)), StatusCode::kAuthenticationFail);
  ASSERT_EQ(state_.calls.size(), 1);
  ASSERT_ERROR(folly::coro::blockingWait(client_->validateStorageAdmin({}, 0_s)), RPCCode::kTimeout);
  ASSERT_EQ(state_.calls.size(), 1);
  state_.calls.clear();
  state_.failure = RPCCode::kInvalidMethodID;
  ASSERT_ERROR(folly::coro::blockingWait(client_->validateStorageAdmin({}, 1_s)), RPCCode::kInvalidMethodID);
  ASSERT_EQ(state_.calls.size(), 1);
}

TEST_F(MgmtdStorageAdminTest, SlowValidationDoesNotBlockSharedActor) {
  state_.gated = true;
  auto validation = client_->validateStorageAdmin({}, 10_s).scheduleOn(&caller_).start();
  caller_.drain();
  ASSERT_EQ(state_.calls.size(), 1);
  ASSERT_FALSE(validation.isReady());

  auto refresh = client_->refreshRoutingInfo(true, "auth_test").scheduleOn(&caller_).start();
  drain();
  ASSERT_TRUE(refresh.isReady());
  ASSERT_OK(std::move(refresh).get());
  ASSERT_FALSE(validation.isReady());
  state_.release.post();
  drain();
  ASSERT_TRUE(validation.isReady());
  ASSERT_OK(std::move(validation).get());
}

TEST_F(MgmtdStorageAdminTest, StopDrainsPrivateValidationBeforeReleasingNetworkClient) {
  state_.gated = true;
  auto validation = client_->validateStorageAdmin({}, 10_s).scheduleOn(&caller_).start();
  caller_.drain();
  auto stopping = client_->stop().scheduleOn(&background_).start();
  drain();
  ASSERT_FALSE(stopping.isReady());
  ASSERT_FALSE(validation.isReady());
  ASSERT_ERROR(folly::coro::blockingWait(client_->validateStorageAdmin({}, 1_s)), MgmtdClientCode::kExit);
  state_.release.post();
  drain();
  ASSERT_TRUE(validation.isReady());
  ASSERT_ERROR(std::move(validation).get(), MgmtdClientCode::kExit);
  ASSERT_TRUE(stopping.isReady());
  std::move(stopping).get();
}

TEST_F(MgmtdStorageAdminTest, CanceledAndLateSuccessCannotAuthorize) {
  state_.gated = true;
  CancellationSource cancellation;
  auto canceled = folly::coro::co_withCancellation(cancellation.getToken(), client_->validateStorageAdmin({}, 10_s))
                      .scheduleOn(&caller_)
                      .start();
  caller_.drain();
  cancellation.requestCancellation();
  state_.release.post();
  drain();
  ASSERT_TRUE(canceled.isReady());
  ASSERT_ERROR(std::move(canceled).get(), StatusCode::kInterrupted);

  state_.release.reset();
  auto late = client_->validateStorageAdmin({}, 1_ms).scheduleOn(&caller_).start();
  caller_.drain();
  std::this_thread::sleep_for(std::chrono::milliseconds(2));
  state_.release.post();
  drain();
  ASSERT_TRUE(late.isReady());
  ASSERT_ERROR(std::move(late).get(), RPCCode::kTimeout);
}
}  // namespace
}  // namespace hf3fs::client::tests
