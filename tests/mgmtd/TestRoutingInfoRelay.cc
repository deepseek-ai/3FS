// A follower mgmtd answering GetRoutingInfo (RoutingInfoRelay). Test comments describe the
// property of the design each test covers:
//   - relay enabled, request allows a follower, request carries a version;
//   - trusted lease of another node (the one in the slot, or when that is no longer trusted the one in
//     the store, which only picks the target), a successful round started after the request arrived;
//   - requester not ahead of the confirmed snapshot, the upstream request is one that only a primary
//     answers (GetRoutingInfoForRelay);
//   - only a strictly newer snapshot replaces the kept one, MgmtdData is never served.

#include <folly/experimental/coro/Baton.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/Sleep.h>
#include <map>
#include <thread>

#include "MgmtdTestHelper.h"
#include "common/kv/mem/MemKVEngine.h"
#include "common/monitor/Monitor.h"
#include "common/serde/ClientMockContext.h"
#include "common/serde/Serde.h"
#include "fbs/mgmtd/MgmtdServiceBase.h"
#include "mgmtd/service/MgmtdOperator.h"
#include "stubs/mgmtd/MgmtdServiceStub.h"
#include "tests/GtestHelpers.h"
#include "tests/stubs/DummyMgmtdServiceStub.h"

namespace hf3fs::mgmtd::testing {
namespace {
using namespace std::chrono_literals;
using Version = flat::RoutingInfoVersion;

// What the follower's stubs reach: the primary operator, in process. Records every request and can
// replace or hold back answers.
struct Upstream {
  MgmtdOperator *primary = nullptr;

  std::mutex mu;
  std::vector<GetRoutingInfoReq> requests;
  std::vector<Duration> timeouts;
  std::vector<net::Address> addrs;
  // The answer to give instead of the primary's, if it returns one.
  using Injected = std::optional<Result<GetRoutingInfoRsp>>;
  std::function<Injected(const GetRoutingInfoReq &)> inject;
  // When set, an answer (already computed by the primary) is held back until this is posted.
  std::shared_ptr<folly::coro::Baton> hold;

  size_t count() {
    std::scoped_lock lock(mu);
    return requests.size();
  }
  GetRoutingInfoReq request(size_t i) {
    std::scoped_lock lock(mu);
    return requests.at(i);
  }
  std::shared_ptr<folly::coro::Baton> holdAnswers() {
    std::scoped_lock lock(mu);
    return hold = std::make_shared<folly::coro::Baton>();
  }
  // Lets the held answers through; later answers are not held.
  void release() {
    std::shared_ptr<folly::coro::Baton> held;
    {
      std::scoped_lock lock(mu);
      held = std::exchange(hold, nullptr);
    }
    if (held) held->post();
  }
  void setInject(decltype(inject) f) {
    std::scoped_lock lock(mu);
    inject = std::move(f);
  }
};

class UpstreamStub : public DummyMgmtdServiceStub {
 public:
  UpstreamStub(Upstream &up, net::Address addr)
      : up_(up),
        addr_(addr) {}

  CoTryTask<GetRoutingInfoRsp> getRoutingInfoForRelayWithTimeout(const GetRoutingInfoReq &req,
                                                                 Duration timeout,
                                                                 bool closeTransportOnTimeout) override {
    {
      std::scoped_lock lock(up_.mu);
      up_.timeouts.push_back(timeout);
    }
    co_return co_await IMgmtdServiceStub::getRoutingInfoForRelayWithTimeout(req, timeout, closeTransportOnTimeout);
  }

  // Only this one reaches the primary: a round sent as a plain getRoutingInfo would fail.
  CoTryTask<GetRoutingInfoRsp> getRoutingInfoForRelay(const GetRoutingInfoReq &req, bool) override {
    std::shared_ptr<folly::coro::Baton> hold;
    decltype(up_.inject) inject;
    {
      std::scoped_lock lock(up_.mu);
      up_.requests.push_back(req);
      up_.addrs.push_back(addr_);
      hold = up_.hold;
      inject = up_.inject;
    }
    Result<GetRoutingInfoRsp> rsp = makeError(RPCCode::kConnectFailed);
    if (auto injected = inject ? inject(req) : std::nullopt) {
      rsp = std::move(*injected);
    } else if (up_.primary) {
      rsp = co_await up_.primary->getRoutingInfoForRelay(req, {});
    }
    if (hold) co_await *hold;
    co_return rsp;
  }

 private:
  Upstream &up_;
  net::Address addr_;
};

class UpstreamStubFactory : public stubs::IStubFactory<IMgmtdServiceStub> {
 public:
  explicit UpstreamStubFactory(Upstream &up)
      : up_(up) {}
  std::unique_ptr<IMgmtdServiceStub> create(net::AddressList addrs) override {
    return std::make_unique<UpstreamStub>(up_, addrs.front());
  }

 private:
  Upstream &up_;
};

// A KV engine whose lease reads fail or hang on demand, to show that a round that needs one is
// bounded: a failed read fails the round, and a hung read is cancelled (its transaction) rather than
// outliving the round.
class FaultyLeaseKV : public kv::IKVEngine {
 public:
  enum class Mode { Ok, Error, Hang };

  explicit FaultyLeaseKV(std::shared_ptr<kv::MemKVEngine> inner)
      : inner_(std::move(inner)) {}

  std::atomic<Mode> mode{Mode::Ok};
  std::atomic<int> reads{0};  // lease reads that were not passed through
  std::shared_ptr<folly::coro::Baton> hangBaton = std::make_shared<folly::coro::Baton>();

  std::unique_ptr<kv::IReadOnlyTransaction> createReadonlyTransaction() override {
    return std::make_unique<Txn>(inner_->createReadonlyTransaction(), *this);
  }
  std::unique_ptr<kv::IReadWriteTransaction> createReadWriteTransaction() override {
    return inner_->createReadWriteTransaction();
  }

 private:
  class Txn : public kv::IReadOnlyTransaction {
   public:
    Txn(std::unique_ptr<kv::IReadOnlyTransaction> inner, FaultyLeaseKV &owner)
        : inner_(std::move(inner)),
          owner_(owner) {}

    void setReadVersion(int64_t version) override { inner_->setReadVersion(version); }
    CoTryTask<int64_t> getReadVersion() override { co_return co_await inner_->getReadVersion(); }
    CoTryTask<std::optional<String>> snapshotGet(std::string_view key) override {
      auto mode = owner_.mode.load();
      if (mode == Mode::Ok) co_return co_await inner_->snapshotGet(key);
      ++owner_.reads;
      if (mode == Mode::Error) co_return makeError(RPCCode::kTimeout, "injected lease read error");
      // Held until cancel(), like an FDB read the watchdog cancels.
      auto baton = owner_.hangBaton;
      co_await *baton;
      co_return makeError(StatusCode::kInterrupted, "injected lease read hang cancelled");
    }
    CoTryTask<GetRangeResult> snapshotGetRange(const KeySelector &begin,
                                               const KeySelector &end,
                                               int32_t limit) override {
      co_return co_await inner_->snapshotGetRange(begin, end, limit);
    }
    CoTryTask<GetRangeResult> getRange(const KeySelector &begin, const KeySelector &end, int32_t limit) override {
      co_return co_await inner_->getRange(begin, end, limit);
    }
    CoTryTask<void> cancel() override {
      if (owner_.mode.load() == Mode::Hang) owner_.hangBaton->post();
      co_return co_await inner_->cancel();
    }
    void reset() override { inner_->reset(); }

   private:
    std::unique_ptr<kv::IReadOnlyTransaction> inner_;
    FaultyLeaseKV &owner_;
  };

  std::shared_ptr<kv::MemKVEngine> inner_;
};

// The relay's metrics since the last call: rounds by how they ended and the follower's answers by
// kind (both by instance), and the last reported number of requests inside confirm().
struct RelayMetrics {
  std::map<String, int64_t> rounds;
  std::map<String, int64_t> answers;
  std::map<String, int64_t> leaseSources;  // by the lease_source tag value
  std::map<String, int64_t> statusCodes;   // by the status_code tag value
  std::map<String, int64_t> fdbReads;      // by instance
  int64_t requestVersions = 0;             // samples of MgmtdService.GetRoutingInfoRequestVersion
  int64_t waiters = 0;
};

RelayMetrics collectRelayMetrics() {
  std::vector<monitor::Sample> samples;
  monitor::Monitor::getDefaultInstance().getCollector().collectAll(0, samples, false);
  RelayMetrics m;
  for (const auto &sample : samples) {
    String instance;
    if (auto it = sample.tags.find("instance"); it != sample.tags.end()) instance = it->second;
    if (sample.name == "MgmtdService.RoutingInfoRelayRound" && sample.isDistribution()) {
      m.rounds[instance] += static_cast<int64_t>(sample.dist().cnt);
      if (auto it = sample.tags.find("tag"); it != sample.tags.end()) {
        m.leaseSources[it->second] += static_cast<int64_t>(sample.dist().cnt);
      }
      if (auto it = sample.tags.find("statusCode"); it != sample.tags.end()) {
        m.statusCodes[it->second] += static_cast<int64_t>(sample.dist().cnt);
      }
    } else if (sample.name == "MgmtdService.RoutingInfoRelayAnswer" && sample.isNumber()) {
      m.answers[instance] += sample.number();
    } else if (sample.name == "MgmtdService.RoutingInfoRelayFdbRead" && sample.isDistribution()) {
      m.fdbReads[instance] += static_cast<int64_t>(sample.dist().cnt);
    } else if (sample.name == "MgmtdService.GetRoutingInfoRequestVersion" && sample.isDistribution()) {
      m.requestVersions += static_cast<int64_t>(sample.dist().cnt);
    } else if (sample.name == "MgmtdService.RoutingInfoRelayWaiters" && sample.isNumber()) {
      m.waiters = sample.number();
    }
  }
  return m;
}

class RoutingInfoRelayTest : public ::testing::Test {
 protected:
  struct Node {
    flat::NodeId id;
    net::Address addr;
    MgmtdConfig config;
    std::unique_ptr<MgmtdOperator> op;

    MgmtdState &state() { return MgmtdTestHelper(*op).getState(); }
    Version version() { return state().loadData()->routingInfo.routingInfoVersion; }
  };

  // Mgmtd 1 holds the lease; mgmtd 2 has seen it and is a follower with the relay enabled.
  RoutingInfoRelayTest() {
    primary_ = makeNode(1);
    follower_ = makeNode(2);
    upstream_.primary = primary_->op.get();
    follower_->config.set_routing_info_relay_upstream_timeout(3_s);
    extendLease(*primary_);
    extendLease(*follower_);
  }

  std::unique_ptr<Node> makeNode(uint32_t id) {
    auto node = std::make_unique<Node>();
    node->id = flat::NodeId(id);
    node->addr = net::Address::fromString(fmt::format("127.0.0.1:{}", 9000 + id));

    flat::AppInfo info;
    info.nodeId = node->id;
    info.clusterId = "clusterId";
    info.hostname = fmt::format("mgmtd-{}", id);
    info.pid = 100 + id;
    flat::ServiceGroupInfo sgi;
    sgi.services.insert("Mgmtd");
    sgi.endpoints.push_back(node->addr);
    info.serviceGroups.push_back(std::move(sgi));

    auto env = std::make_shared<core::ServerEnv>();
    env->setAppInfo(info);
    env->setKvEngine(kv_);
    env->setUtcTimeGenerator([this] { return UtcTime::fromMicroseconds(nowUs_); });
    env->setBackgroundExecutor(&executor_);
    env->setMgmtdStubFactory(std::make_shared<UpstreamStubFactory>(upstream_));
    node->op = std::make_unique<MgmtdOperator>(std::move(env), node->config);
    return node;
  }

  static void extendLease(Node &node) { folly::coro::blockingWait(MgmtdTestHelper(*node.op).extendLease()); }

  // Bumps the routing info version of the primary (stored, then memory).
  static void bump(Node &node) {
    ASSERT_OK(folly::coro::blockingWait(MgmtdTestHelper(*node.op).setRoutingInfo([](flat::RoutingInfo &) {})));
  }

  // Stores `lease` in the store of `state`: the relay reads it when its own slot is no longer trusted.
  static void storeLease(MgmtdState &state, const flat::MgmtdLeaseInfo &lease) {
    folly::coro::blockingWait([&]() -> CoTask<void> {
      auto txn = state.env_->kvEngine()->createReadWriteTransaction();
      auto stored = co_await state.store_.storeMgmtdLeaseInfo(*txn, lease);
      CO_ASSERT_TRUE(stored.hasValue()) << stored.error().describe();
      auto committed = co_await txn->commit();
      CO_ASSERT_TRUE(committed.hasValue()) << committed.error().describe();
      co_return;
    }());
  }

  // The lease runs out and `node` takes it.
  void failoverTo(Node &node) {
    nowUs_ += 2 * node.config.lease_length().asUs().count();
    for (auto *n : {&node, primary_.get(), follower_.get()}) extendLease(*n);
    upstream_.primary = node.op.get();
  }

  static CoTryTask<GetRoutingInfoRsp> ask(Node &node, uint32_t version, bool allowFollower = true) {
    co_return co_await node.op->getRoutingInfo(
        GetRoutingInfoReq::create("clusterId", Version(version), flat::UserInfo{}, allowFollower),
        {});
  }
  Result<GetRoutingInfoRsp> askFollower(uint32_t version, bool allowFollower = true) {
    return folly::coro::blockingWait(ask(*follower_, version, allowFollower));
  }
  auto launchAskFollower(uint32_t version) {
    return ask(*follower_, version).scheduleOn(&executor_.randomPick()).start();
  }

  RoutingInfoRelay &relay() { return follower_->state().routingInfoRelay_; }

  static void waitFor(auto &&cond) {
    for (int i = 0; i < 10000 && !cond(); ++i) std::this_thread::sleep_for(1ms);
    ASSERT_TRUE(cond());
  }

  // What a follower answered before it could serve: kNotPrimary, naming the primary when it knows one.
  static void expectRefused(const Result<GetRoutingInfoRsp> &res, std::string_view primary = "1") {
    ASSERT_TRUE(res.hasError());
    ASSERT_EQ(res.error().code(), MgmtdCode::kNotPrimary) << res.error().describe();
    if (!primary.empty()) ASSERT_EQ(res.error().message(), primary);
  }
  static void expectNoChange(const Result<GetRoutingInfoRsp> &res) {
    ASSERT_OK(res);
    ASSERT_TRUE(res->info == nullptr);
  }
  static void expectSnapshot(const Result<GetRoutingInfoRsp> &res, Version version) {
    ASSERT_OK(res);
    ASSERT_TRUE(res->info != nullptr);
    ASSERT_EQ(res->info->routingInfoVersion, version);
  }

  std::atomic<int64_t> nowUs_{1'000'000'000};
  CPUExecutorGroup executor_{8, "TEST"};
  std::shared_ptr<kv::MemKVEngine> kv_ = std::make_shared<kv::MemKVEngine>();
  Upstream upstream_;
  std::unique_ptr<Node> primary_;
  std::unique_ptr<Node> follower_;
};

// With the relay off, without allowFollower, or with version
// 0, a follower answers what it answered before and asks the primary nothing.
TEST_F(RoutingInfoRelayTest, RefusesAsBeforeUnlessEnabledAllowedAndVersioned) {
  bump(*primary_);
  ASSERT_EQ(primary_->version(), Version(2));

  // Not allowed by the request.
  expectRefused(askFollower(1, /*allowFollower=*/false));
  expectRefused(askFollower(0, /*allowFollower=*/false));
  // A force refresh.
  expectRefused(askFollower(0));
  // Relay off.
  follower_->config.set_routing_info_relay_upstream_timeout(0_s);
  expectRefused(askFollower(1));
  ASSERT_EQ(upstream_.count(), 0);
  ASSERT_EQ(relay().waiters(), 0);

  // The relay enable setting is hot updatable: it applies to the next request.
  ASSERT_OK(follower_->config.update(std::string_view("routing_info_relay_upstream_timeout = '2s'"), true));
  expectSnapshot(askFollower(1), Version(2));
  ASSERT_OK(follower_->config.update(std::string_view("routing_info_relay_upstream_timeout = '0s'"), true));
  expectRefused(askFollower(1));
  ASSERT_EQ(upstream_.count(), 1);
  ASSERT_FALSE(follower_->config.update(std::string_view("routing_info_relay_upstream_timeout = '-1s'"), true));

  // The primary itself answers the same with or without allowFollower.
  expectSnapshot(folly::coro::blockingWait(ask(*primary_, 1)), Version(2));
  expectSnapshot(folly::coro::blockingWait(ask(*primary_, 0)), Version(2));
  expectNoChange(folly::coro::blockingWait(ask(*primary_, 2)));
}

// The follower answers what the primary would, from what the primary just sent it.
// The upstream request is a GetRoutingInfoForRelay carrying the version the follower holds.
TEST_F(RoutingInfoRelayTest, AnswersLikeThePrimary) {
  bump(*primary_);
  ASSERT_EQ(primary_->version(), Version(2));
  // The follower never was primary: its own MgmtdData is an empty routing info at version 1.
  ASSERT_EQ(follower_->version(), Version(1));

  // Holds nothing yet: fetches the whole routing info.
  auto first = askFollower(1);
  expectSnapshot(first, Version(2));
  ASSERT_TRUE(first->info->nodes.contains(primary_->id));
  // Holds v2 and the primary confirms it: no change for a requester at v2 ...
  expectNoChange(askFollower(2));
  // ... and the same snapshot object for one behind, so the serialized response cache is hit.
  auto again = askFollower(1);
  expectSnapshot(again, Version(2));
  ASSERT_EQ(again->info.get(), first->info.get());

  ASSERT_EQ(upstream_.count(), 3);
  for (size_t i = 0; i < 3; ++i) {
    auto req = upstream_.request(i);
    ASSERT_FALSE(req.allowFollower);
    ASSERT_EQ(req.clusterId, "clusterId");
    ASSERT_EQ(req.routingInfoVersion, Version(i == 0 ? 0 : 2));
    ASSERT_EQ(upstream_.addrs[i], primary_->addr);
    ASSERT_EQ(upstream_.timeouts[i], 3_s);
  }
  ASSERT_EQ(follower_->version(), Version(1));  // untouched and not what was served
}

// The round is a GetRoutingInfoForRelay, which only a primary answers, like GetRoutingInfo
// without allowFollower: a follower refuses it whatever it carries and starts no round for it, so
// followers never ask each other.
TEST_F(RoutingInfoRelayTest, RoundRequestIsAnsweredByThePrimaryOnly) {
  bump(*primary_);
  auto forRelay = [](Node &node, uint32_t version) {
    return folly::coro::blockingWait(node.op->getRoutingInfoForRelay(
        GetRoutingInfoReq::create("clusterId", Version(version), flat::UserInfo{}, /*allowFollower=*/true),
        {}));
  };
  // The follower would answer a GetRoutingInfo that allows it ...
  expectSnapshot(askFollower(1), Version(2));
  auto rounds = upstream_.count();
  // ... but not a GetRoutingInfoForRelay.
  expectRefused(forRelay(*follower_, 1));
  expectRefused(forRelay(*follower_, 2));
  expectRefused(forRelay(*follower_, 0));
  ASSERT_EQ(upstream_.count(), rounds);

  // The primary answers it as it answers GetRoutingInfo.
  expectSnapshot(forRelay(*primary_, 1), Version(2));
  expectSnapshot(forRelay(*primary_, 0), Version(2));
  expectNoChange(forRelay(*primary_, 2));
  auto ahead = forRelay(*primary_, 3);
  ASSERT_TRUE(ahead.hasError());
  ASSERT_EQ(ahead.error().code(), MgmtdCode::kInvalidRoutingInfoVersion);
}

// Fresh: after the primary moves on, the next request gets the new version.
TEST_F(RoutingInfoRelayTest, FollowsThePrimary) {
  expectNoChange(askFollower(1));
  for (uint32_t v = 2; v <= 4; ++v) {
    bump(*primary_);
    expectSnapshot(askFollower(v - 1), Version(v));
    expectNoChange(askFollower(v));
    ASSERT_EQ(upstream_.request(upstream_.count() - 2).routingInfoVersion, Version(v - 1));
  }
}

// A request does not use a round that was started before it arrived, even one
// still in flight. Otherwise it would get "no change" for a version the primary had already left.
TEST_F(RoutingInfoRelayTest, UsesOnlyARoundStartedAfterTheRequest) {
  for (bool reuseEarlierRound : {false, true}) {
    auto v = primary_->version().toUnderType();
    expectNoChange(askFollower(v));
    auto rounds = upstream_.count();

    // Round 1: the primary confirms v, its answer is still on the way.
    upstream_.holdAnswers();
    auto early = launchAskFollower(v);
    waitFor([&] { return upstream_.count() == rounds + 1; });
    // The primary moves to v + 1, then a second request arrives.
    bump(*primary_);
    relay().acceptEarlierRoundForTest(reuseEarlierRound);
    auto late = launchAskFollower(v);
    waitFor([&] { return relay().waiters() == 2; });
    upstream_.release();

    // "No change" is right for the first request: the primary was at v after it was sent.
    expectNoChange(std::move(early).get());
    if (!reuseEarlierRound) {
      expectSnapshot(std::move(late).get(), Version(v + 1));
      ASSERT_EQ(upstream_.count(), rounds + 2);
    } else {
      // Self-check of the fault switch the chaos test uses: the stale answer does come out.
      expectNoChange(std::move(late).get());
      ASSERT_EQ(upstream_.count(), rounds + 1);
    }
    relay().acceptEarlierRoundForTest(false);
  }
}

// Single flight: requests that arrive during a round share the next one.
TEST_F(RoutingInfoRelayTest, ConcurrentRequestsShareOneRound) {
  expectNoChange(askFollower(1));
  ASSERT_EQ(upstream_.count(), 1);

  upstream_.holdAnswers();
  auto first = launchAskFollower(1);
  waitFor([&] { return upstream_.count() == 2; });
  std::vector<folly::SemiFuture<Result<GetRoutingInfoRsp>>> waiting;
  for (int i = 0; i < 16; ++i) waiting.push_back(launchAskFollower(1));
  waitFor([&] { return relay().waiters() == 17; });
  bump(*primary_);
  upstream_.release();

  expectNoChange(std::move(first).get());
  std::shared_ptr<flat::RoutingInfo> snapshot;
  for (auto &w : waiting) {
    auto res = std::move(w).get();
    expectSnapshot(res, Version(2));
    if (!snapshot) snapshot = res->info;
    ASSERT_EQ(res->info.get(), snapshot.get());
  }
  // One round for the first request, one for the 16 that arrived during it.
  ASSERT_EQ(upstream_.count(), 3);
  ASSERT_EQ(relay().waiters(), 0);
}

// A failed round answers nothing, for every request that shares it, and leaves
// the kept snapshot alone; the next request starts a new round.
TEST_F(RoutingInfoRelayTest, FailedRoundRefusesAndKeepsTheSnapshot) {
  bump(*primary_);
  auto served = askFollower(1);
  expectSnapshot(served, Version(2));
  auto rounds = upstream_.count();

  for (auto code : {RPCCode::kTimeout, RPCCode::kRequestRefused, RPCCode::kConnectFailed, MgmtdCode::kNotPrimary}) {
    upstream_.setInject(
        [code](const GetRoutingInfoReq &) -> Upstream::Injected { return makeError(code, "injected"); });
    // Not even "no change", although the follower holds exactly what the requester has.
    expectRefused(askFollower(2));
    expectRefused(askFollower(1));
    rounds += 2;
    ASSERT_EQ(upstream_.count(), rounds);
  }

  // One failed round is shared like a successful one: no retry storm against the primary.
  upstream_.holdAnswers();
  auto first = launchAskFollower(2);
  waitFor([&] { return upstream_.count() == rounds + 1; });
  std::vector<folly::SemiFuture<Result<GetRoutingInfoRsp>>> waiting;
  for (int i = 0; i < 8; ++i) waiting.push_back(launchAskFollower(2));
  waitFor([&] { return relay().waiters() == 9; });
  upstream_.release();
  expectRefused(std::move(first).get());
  for (auto &w : waiting) expectRefused(std::move(w).get());
  rounds += 2;
  ASSERT_EQ(upstream_.count(), rounds);

  // The primary is back: the follower still holds v2 and serves the same object.
  upstream_.setInject(nullptr);
  auto again = askFollower(1);
  expectSnapshot(again, Version(2));
  ASSERT_EQ(again->info.get(), served->info.get());
  ASSERT_EQ(upstream_.request(rounds).routingInfoVersion, Version(2));
}

// LA1 broken: while fetching the whole routing info keeps timing out, the follower gives neither the
// new version nor the old one.
TEST_F(RoutingInfoRelayTest, NeverServesWhileTheFullFetchTimesOut) {
  expectNoChange(askFollower(1));
  bump(*primary_);
  upstream_.setInject([&](const GetRoutingInfoReq &req) -> Upstream::Injected {
    if (req.routingInfoVersion == primary_->version()) return std::nullopt;
    return makeError(RPCCode::kTimeout, "injected");
  });
  for (uint32_t v : {1, 1, 2, 2, 3}) expectRefused(askFollower(v));
  ASSERT_EQ(upstream_.request(upstream_.count() - 1).routingInfoVersion, Version(1));

  upstream_.setInject(nullptr);
  expectSnapshot(askFollower(1), Version(2));
}

// A snapshot that is not newer than the kept one is not taken and fails the
// round; so does "no change" when nothing is kept, and the primary reporting that it is behind.
TEST_F(RoutingInfoRelayTest, KeepsOnlyStrictlyNewerSnapshots) {
  // Nothing kept, and "no change": nothing to serve.
  upstream_.setInject(
      [](const GetRoutingInfoReq &) -> Upstream::Injected { return GetRoutingInfoRsp::create(nullptr); });
  expectRefused(askFollower(1));

  upstream_.setInject(nullptr);
  bump(*primary_);
  bump(*primary_);
  auto served = askFollower(1);
  expectSnapshot(served, Version(3));

  for (uint32_t v : {3, 2}) {
    upstream_.setInject([v](const GetRoutingInfoReq &) -> Upstream::Injected {
      auto info = std::make_shared<flat::RoutingInfo>();
      info->routingInfoVersion = Version(v);
      return GetRoutingInfoRsp::create(std::move(info));
    });
    expectRefused(askFollower(1));
    expectRefused(askFollower(v));
  }
  // The primary is behind the kept snapshot (outside the assumptions): refuse, keep the snapshot.
  upstream_.setInject(
      [](const GetRoutingInfoReq &) -> Upstream::Injected { return makeError(MgmtdCode::kInvalidRoutingInfoVersion); });
  expectRefused(askFollower(3));

  upstream_.setInject(nullptr);
  auto rounds = upstream_.count();
  auto again = askFollower(1);
  expectSnapshot(again, Version(3));
  ASSERT_EQ(again->info.get(), served->info.get());
  ASSERT_EQ(upstream_.request(rounds).routingInfoVersion, Version(3));
}

// A requester ahead of the confirmed snapshot gets neither "no change" nor an
// older snapshot. Not kInvalidRoutingInfoVersion either: clients do not look for the primary on it.
TEST_F(RoutingInfoRelayTest, RefusesARequesterAheadOfThePrimary) {
  bump(*primary_);
  expectRefused(askFollower(3));
  expectRefused(askFollower(100));
  expectNoChange(askFollower(2));
  ASSERT_EQ(upstream_.count(), 3);
}

// Without a trusted lease of another node there is nobody to ask, and nothing is answered.
TEST_F(RoutingInfoRelayTest, NeedsATrustedLeaseOfAnotherNode) {
  expectNoChange(askFollower(1));
  ASSERT_EQ(upstream_.count(), 1);
  auto &state = follower_->state();
  auto trusted = *state.loadLease();

  // The lease is too close to its end to be trusted, and the stored one is the same.
  auto nowUs = nowUs_.load();
  nowUs_ = trusted.lease->leaseEnd.toMicroseconds() - follower_->config.suspicious_lease_interval().asUs().count();
  collectRelayMetrics();  // reset
  expectRefused(askFollower(1), "");
  ASSERT_EQ(collectRelayMetrics().rounds["fdb_expired"], 1);
  nowUs_ = nowUs;
  expectNoChange(askFollower(1));
  ASSERT_EQ(upstream_.count(), 2);

  // No lease at all (standby, disabled, or not loaded yet).
  state.resetLease();
  expectRefused(askFollower(1), "");

  // This node just took the lease and is still loading.
  auto own = trusted;
  own.lease->primary.nodeId = follower_->id;
  own.bootstrapping = true;
  state.storeLease(own);
  expectRefused(askFollower(1), "");
  ASSERT_EQ(upstream_.count(), 2);

  // This node becomes primary while a request waits for its round: the request is refused, with the
  // primary it was told on arrival.
  state.storeLease(trusted);
  upstream_.holdAnswers();
  auto first = launchAskFollower(1);
  waitFor([&] { return upstream_.count() == 3; });
  auto waiting = launchAskFollower(1);
  waitFor([&] { return relay().waiters() == 2; });
  own.bootstrapping = false;
  state.storeLease(own);
  upstream_.release();
  expectNoChange(std::move(first).get());
  expectRefused(std::move(waiting).get());
  ASSERT_EQ(upstream_.count(), 3);
}

// While waiting: a round that starts after the relay was turned off fails without asking.
TEST_F(RoutingInfoRelayTest, TurningOffRefusesWaitingRequests) {
  upstream_.holdAnswers();
  auto first = launchAskFollower(1);
  waitFor([&] { return upstream_.count() == 1; });
  auto waiting = launchAskFollower(1);
  waitFor([&] { return relay().waiters() == 2; });
  follower_->config.set_routing_info_relay_upstream_timeout(0_s);
  upstream_.release();
  expectNoChange(std::move(first).get());
  expectRefused(std::move(waiting).get());
  ASSERT_EQ(upstream_.count(), 1);
}

// Across a failover: a deposed primary keeps its last MgmtdData, a node that never
// was primary an empty one; neither is served. The first round after the failover asks the new
// primary with the version kept from the old one and gets its routing info.
TEST_F(RoutingInfoRelayTest, ServesTheNewPrimaryAfterFailover) {
  bump(*primary_);
  bump(*primary_);
  expectSnapshot(askFollower(1), Version(3));

  // Mgmtd 2 takes over and moves on; mgmtd 1 is now a follower with v3 left in its MgmtdData.
  failoverTo(*follower_);
  auto &deposed = *primary_, &current = *follower_;
  deposed.config.set_routing_info_relay_upstream_timeout(3_s);
  bump(current);
  ASSERT_EQ(deposed.version(), Version(3));
  ASSERT_GT(current.version(), Version(3));

  auto rounds = upstream_.count();
  // From its MgmtdData the deposed primary would answer "no change" here.
  auto res = folly::coro::blockingWait(ask(deposed, 3));
  expectSnapshot(res, current.version());
  ASSERT_TRUE(res->info->nodes.contains(current.id));
  ASSERT_EQ(upstream_.request(rounds).routingInfoVersion, Version(0));
  ASSERT_EQ(upstream_.addrs[rounds], current.addr);
  expectRefused(folly::coro::blockingWait(ask(deposed, 3, /*allowFollower=*/false)), "2");
  ASSERT_EQ(deposed.version(), Version(3));

  // Back again: mgmtd 2 holds what it fetched as a follower before (v3) and asks with it.
  failoverTo(deposed);
  rounds = upstream_.count();
  expectSnapshot(folly::coro::blockingWait(ask(current, 3)), deposed.version());
  ASSERT_EQ(upstream_.request(rounds).routingInfoVersion, Version(3));
  ASSERT_GT(deposed.version(), current.version());
}

// The distribution of the versions held by requesting clients is sampled by the mgmtd that answers:
// a follower samples the requests it answers itself, but not its own round (nor does the primary),
// and not a request it refuses, which comes back to the primary.
TEST_F(RoutingInfoRelayTest, SamplesTheVersionOfTheRequestsItAnswers) {
  bump(*primary_);
  collectRelayMetrics();                       // reset
  expectSnapshot(askFollower(1), Version(2));  // answered by the follower after a round
  ASSERT_EQ(collectRelayMetrics().requestVersions, 1);
  expectNoChange(askFollower(2));
  ASSERT_EQ(collectRelayMetrics().requestVersions, 1);
  expectRefused(askFollower(3));  // ahead of the primary: refused
  ASSERT_EQ(collectRelayMetrics().requestVersions, 0);
  expectSnapshot(folly::coro::blockingWait(ask(*primary_, 1)), Version(2));
  ASSERT_EQ(collectRelayMetrics().requestVersions, 1);
}

// Metrics: every round is recorded by how it ended, every request the follower took by how it was
// answered, and the number of requests waiting for a round.
TEST_F(RoutingInfoRelayTest, RecordsRoundsAnswersAndWaiters) {
  auto inject = [&](Result<GetRoutingInfoRsp> answer) {
    upstream_.setInject([answer](const GetRoutingInfoReq &) -> Upstream::Injected { return answer; });
  };
  collectRelayMetrics();
  bump(*primary_);

  expectSnapshot(askFollower(1), Version(2));  // round: full
  expectNoChange(askFollower(2));              // round: null
  expectRefused(askFollower(3));               // round: null, answer: hint_ahead
  // Failed rounds, each answered round_failed.
  inject(makeError(RPCCode::kTimeout, "injected"));
  expectRefused(askFollower(2));  // rpc_error
  inject(makeError(MgmtdCode::kInvalidRoutingInfoVersion));
  expectRefused(askFollower(2));  // invalid_version
  auto notNewer = std::make_shared<flat::RoutingInfo>();
  notNewer->routingInfoVersion = Version(2);
  inject(GetRoutingInfoRsp::create(std::move(notNewer)));
  expectRefused(askFollower(2));  // not_newer
  upstream_.setInject(nullptr);
  auto &state = follower_->state();
  auto trusted = *state.loadLease();
  state.resetLease();
  expectRefused(askFollower(2), "");  // no_lease
  state.storeLease(trusted);

  // Two requests inside confirm(): the first one's round confirms v2, the second one's round starts
  // after the relay was turned off.
  auto rounds = upstream_.count();
  upstream_.holdAnswers();
  auto first = launchAskFollower(2);
  waitFor([&] { return upstream_.count() == rounds + 1; });
  auto waiting = launchAskFollower(2);
  waitFor([&] { return relay().waiters() == 2; });
  follower_->config.set_routing_info_relay_upstream_timeout(0_s);
  upstream_.release();
  expectNoChange(std::move(first).get());   // round: null
  expectRefused(std::move(waiting).get());  // round: disabled

  auto metrics = collectRelayMetrics();
  ASSERT_EQ(metrics.rounds,
            (std::map<String, int64_t>{{"full", 1},
                                       {"null", 3},
                                       {"rpc_error", 1},
                                       {"invalid_version", 1},
                                       {"not_newer", 1},
                                       {"no_lease", 1},
                                       {"disabled", 1}}));
  ASSERT_EQ(metrics.answers,
            (std::map<String, int64_t>{{"snapshot", 1}, {"null", 2}, {"hint_ahead", 1}, {"round_failed", 5}}));
  ASSERT_EQ(metrics.waiters, 2);
  ASSERT_EQ(relay().waiters(), 0);
}

// The stored lease is followed as soon as this node's clock no longer trusts the one in
// memory, not only once that one expired: a follower whose ExtendLease task is stuck keeps serving
// through the suspicious interval of its slot while the primary extends the lease.
TEST_F(RoutingInfoRelayTest, ServesWhileTheInMemoryLeaseIsNoLongerTrusted) {
  bump(*primary_);
  expectSnapshot(askFollower(1), Version(2));

  // The follower's slot enters its suspicious interval; only the primary extends.
  auto slot = *follower_->state().loadLease();
  nowUs_ = slot.lease->leaseEnd.toMicroseconds() - follower_->config.suspicious_lease_interval().asUs().count();
  extendLease(*primary_);
  ASSERT_GT(follower_->state().loadLease()->lease->leaseEnd.toMicroseconds(), nowUs_.load());  // not expired
  ASSERT_EQ(primary_->version(), Version(2));                                                  // not a new lease

  collectRelayMetrics();  // reset
  expectNoChange(askFollower(2));
  bump(*primary_);
  expectSnapshot(askFollower(2), Version(3));
  auto metrics = collectRelayMetrics();
  ASSERT_EQ(metrics.rounds["null"], 1);
  ASSERT_EQ(metrics.rounds["full"], 1);
  ASSERT_EQ(metrics.rounds["no_lease"], 0);
  ASSERT_EQ(metrics.leaseSources["lease_source=fdb"], 2);
}

// The lease only picks the target. When the slot has expired, the follower reads the stored
// lease as well, so it asks a new primary as soon as that one has a lease instead of when its own
// ExtendLease task runs (which may be stuck). Without the read the round fails with no_lease.
TEST_F(RoutingInfoRelayTest, ServesWhileTheInMemoryLeaseIsStale) {
  bump(*primary_);
  expectSnapshot(askFollower(1), Version(2));

  // Time passes over the end of the lease and only the primary extends: this follower's slot still
  // holds the expired one, since its ExtendLease task does not run. The new lease publishes the next
  // version, so the round fetches it.
  nowUs_ += 2 * follower_->config.lease_length().asUs().count();
  extendLease(*primary_);
  ASSERT_TRUE(follower_->state().loadLease()->lease->leaseEnd.toMicroseconds() < nowUs_.load());
  ASSERT_EQ(primary_->version(), Version(3));

  collectRelayMetrics();  // reset
  expectSnapshot(askFollower(2), Version(3));
  auto metrics = collectRelayMetrics();
  ASSERT_EQ(metrics.rounds["full"], 1);
  ASSERT_EQ(metrics.leaseSources["lease_source=fdb"], 1);
  ASSERT_EQ(upstream_.count(), 2);
}

// A slot exists and has expired, but the stored lease is expired too (nobody took over):
// the round fails without an upstream request, at once and for every request sharing it.
TEST_F(RoutingInfoRelayTest, RefusesFastWhenNoPrimaryExists) {
  bump(*primary_);
  expectSnapshot(askFollower(1), Version(2));
  auto rounds = upstream_.count();

  nowUs_ += 2 * follower_->config.lease_length().asUs().count();
  relay().setLeaseReadCacheForTest(0_s, 0_s);
  collectRelayMetrics();  // reset
  expectRefused(askFollower(2), "");
  expectRefused(askFollower(2), "");
  ASSERT_EQ(upstream_.count(), rounds);
  ASSERT_EQ(relay().waiters(), 0);
  auto metrics = collectRelayMetrics();
  ASSERT_EQ(metrics.rounds["fdb_expired"], 2);
  ASSERT_EQ(metrics.leaseSources["lease_source=fdb"], 2);
}

// A read of the stored lease that fails or hangs fails the round: no upstream request, the kept
// snapshot untouched, no waiter left, and the read finishes inside the round (the watchdog cancels
// the transaction, so nothing outlives the call).
TEST_F(RoutingInfoRelayTest, BoundedFdbReadOnFailureAndHang) {
  bump(*primary_);
  auto served = askFollower(1);
  expectSnapshot(served, Version(2));
  auto rounds = upstream_.count();

  auto faulty = std::make_shared<FaultyLeaseKV>(kv_);
  follower_->state().env_->setKvEngine(faulty);
  relay().setLeaseReadCacheForTest(0_s, 0_s);
  nowUs_ += 2 * follower_->config.lease_length().asUs().count();

  // The read fails: the round fails at once, without an upstream request.
  faulty->mode = FaultyLeaseKV::Mode::Error;
  collectRelayMetrics();  // reset
  auto begin = SteadyClock::now();
  expectRefused(askFollower(2), "");
  ASSERT_LT(Duration(SteadyClock::now() - begin), 1_s);
  ASSERT_EQ(faulty->reads.load(), 1);
  ASSERT_EQ(upstream_.count(), rounds);
  ASSERT_EQ(relay().waiters(), 0);
  auto afterError = collectRelayMetrics();
  ASSERT_EQ(afterError.rounds["fdb_read_error"], 1);
  ASSERT_EQ(afterError.fdbReads["error"], 1);

  // The read hangs: the budget cancels it, so the round still returns and the read is over.
  faulty->mode = FaultyLeaseKV::Mode::Hang;
  collectRelayMetrics();  // reset
  begin = SteadyClock::now();
  expectRefused(askFollower(2), "");
  ASSERT_LT(Duration(SteadyClock::now() - begin), 1_s);
  ASSERT_EQ(faulty->reads.load(), 2);
  ASSERT_EQ(upstream_.count(), rounds);
  ASSERT_EQ(relay().waiters(), 0);
  auto afterHang = collectRelayMetrics();
  ASSERT_EQ(afterHang.rounds["fdb_read_error"], 1);
  ASSERT_EQ(afterHang.fdbReads["timeout"], 1);

  // The store is healthy again: the next round reads it and serves what the primary has now.
  faulty->mode = FaultyLeaseKV::Mode::Ok;
  extendLease(*primary_);
  auto again = askFollower(1);
  expectSnapshot(again, primary_->version());
}

// A successful read is cached for the TTL, so consecutive rounds read the
// store once; only after the TTL does a round read again. Every other test here runs with the cache
// off (setLeaseReadCacheForTest(0_s, 0_s)).
TEST_F(RoutingInfoRelayTest, CachesASuccessfulLeaseReadForTheTtl) {
  bump(*primary_);
  expectSnapshot(askFollower(1), Version(2));  // local lease: no store read

  nowUs_ += 2 * follower_->config.lease_length().asUs().count();
  extendLease(*primary_);
  relay().setLeaseReadCacheForTest(5_s, 5_s);

  collectRelayMetrics();  // reset
  expectSnapshot(askFollower(2), primary_->version());
  ASSERT_EQ(collectRelayMetrics().fdbReads["ok"], 1);

  // Same virtual time: the round reuses the cached lease and does not read the store again.
  expectSnapshot(askFollower(2), primary_->version());
  ASSERT_EQ(collectRelayMetrics().fdbReads["ok"], 0);

  // Past the TTL: the next round reads again.
  nowUs_ += 6'000'000;  // 6s > 5s
  expectSnapshot(askFollower(2), primary_->version());
  ASSERT_EQ(collectRelayMetrics().fdbReads["ok"], 1);
}

// A failed read is cached for the TTL and, after the TTL, still inside the
// minimum interval it fails again without touching the store or the upstream. A successful read does
// not set that retry-after, so the independently sampled minimum interval can never fabricate an
// fdb_read_error for a round that would otherwise have served.
TEST_F(RoutingInfoRelayTest, CachesAFailedLeaseReadWithoutPoisoningASuccess) {
  bump(*primary_);
  expectSnapshot(askFollower(1), Version(2));
  auto rounds = upstream_.count();

  auto faulty = std::make_shared<FaultyLeaseKV>(kv_);
  follower_->state().env_->setKvEngine(faulty);
  nowUs_ += 2 * follower_->config.lease_length().asUs().count();
  extendLease(*primary_);  // the stored lease must be live for the read to pick it

  // ttl 1s < minInterval 5s.
  relay().setLeaseReadCacheForTest(1_s, 5_s);
  faulty->mode = FaultyLeaseKV::Mode::Error;
  collectRelayMetrics();  // reset
  expectRefused(askFollower(2), "");
  ASSERT_EQ(faulty->reads.load(), 1);  // failed reads only
  auto first = collectRelayMetrics();
  ASSERT_EQ(first.rounds["fdb_read_error"], 1);
  ASSERT_EQ(first.fdbReads["error"], 1);
  ASSERT_EQ(upstream_.count(), rounds);

  // Past the TTL but inside the minimum interval: still a read error, still no read and no upstream.
  nowUs_ += 2'000'000;  // 2s
  expectRefused(askFollower(2), "");
  ASSERT_EQ(faulty->reads.load(), 1);
  auto second = collectRelayMetrics();
  ASSERT_EQ(second.rounds["fdb_read_error"], 1);
  ASSERT_TRUE(second.fdbReads.empty());
  ASSERT_EQ(upstream_.count(), rounds);

  // The store heals. Past the minimum interval the round reads again and serves.
  faulty->mode = FaultyLeaseKV::Mode::Ok;
  nowUs_ += 5'000'000;
  collectRelayMetrics();  // reset
  expectSnapshot(askFollower(1), primary_->version());
  ASSERT_EQ(collectRelayMetrics().fdbReads["ok"], 1);

  // Past the successful read's TTL but inside the minimum interval, a success must not be turned
  // into a fabricated fdb_read_error: the retry-after is only set by a failed read.
  nowUs_ += 2'000'000;
  expectSnapshot(askFollower(1), primary_->version());
  auto afterTtl = collectRelayMetrics();
  ASSERT_EQ(afterTtl.fdbReads["ok"], 1);
  ASSERT_EQ(afterTtl.rounds["fdb_read_error"], 0);
}

// The stored lease only picks the target of the round; it is never written to
// the lease slot, whose single writer is the ExtendLease task (and a write-back that cleared the
// bootstrapping flag would let an unpublished snapshot be served).
TEST_F(RoutingInfoRelayTest, ReadLeaseIsNotStoredBack) {
  bump(*primary_);
  expectSnapshot(askFollower(1), Version(2));

  nowUs_ += 2 * follower_->config.lease_length().asUs().count();
  extendLease(*primary_);
  auto expired = *follower_->state().loadLease();
  ASSERT_TRUE(expired.lease.has_value());
  ASSERT_LT(expired.lease->leaseEnd.toMicroseconds(), nowUs_.load());

  collectRelayMetrics();  // reset
  expectSnapshot(askFollower(2), primary_->version());
  ASSERT_EQ(collectRelayMetrics().leaseSources["lease_source=fdb"], 1);

  auto after = *follower_->state().loadLease();
  ASSERT_TRUE(after.lease.has_value());
  ASSERT_EQ(after.lease->primary.nodeId, expired.lease->primary.nodeId);
  ASSERT_EQ(after.lease->leaseStart.toMicroseconds(), expired.lease->leaseStart.toMicroseconds());
  ASSERT_EQ(after.lease->leaseEnd.toMicroseconds(), expired.lease->leaseEnd.toMicroseconds());
  ASSERT_EQ(after.bootstrapping, expired.bootstrapping);
}

// The round records which lease picked the target, and why a stored one was not used: the three
// cases that used to be one no_lease (no stored lease, expired stored lease, stored lease naming
// this node) are told apart.
TEST_F(RoutingInfoRelayTest, LeaseSourceMetric) {
  bump(*primary_);
  collectRelayMetrics();                       // reset
  expectSnapshot(askFollower(1), Version(2));  // lease_source=local

  nowUs_ += 2 * follower_->config.lease_length().asUs().count();
  extendLease(*primary_);
  relay().setLeaseReadCacheForTest(0_s, 0_s);
  expectSnapshot(askFollower(2), primary_->version());  // lease_source=fdb

  // The stored lease names this node: the extension it has committed but not published yet.
  auto own = *primary_->state().loadLease();
  own.lease->primary.nodeId = follower_->id;
  storeLease(follower_->state(), *own.lease);
  expectRefused(askFollower(2), "");  // fdb_self

  // Nothing stored at all: a store that never saw a lease.
  follower_->state().env_->setKvEngine(std::make_shared<kv::MemKVEngine>());
  expectRefused(askFollower(2), "");  // fdb_no_lease

  auto metrics = collectRelayMetrics();
  ASSERT_EQ(metrics.leaseSources["lease_source=local"], 1);
  ASSERT_EQ(metrics.leaseSources["lease_source=fdb"], 3);
  ASSERT_EQ(metrics.rounds["fdb_self"], 1);
  ASSERT_EQ(metrics.rounds["fdb_no_lease"], 1);
  ASSERT_EQ(metrics.rounds["fdb_expired"], 0);
}

// A node switched to standby whose ExtendLease task has not run yet still
// holds the expired lease of the primary it followed, so it answers like any follower whose slot
// expired. After its first round the slot is empty and it refuses without reading the store.
TEST_F(RoutingInfoRelayTest, ServesBeforeItsFirstExtendLeaseInStandby) {
  bump(*primary_);
  nowUs_ += 2 * follower_->config.lease_length().asUs().count();
  extendLease(*primary_);
  follower_->config.set_standby_mode(true);

  collectRelayMetrics();  // reset
  expectSnapshot(askFollower(1), primary_->version());
  ASSERT_EQ(collectRelayMetrics().rounds["full"], 1);

  extendLease(*follower_);
  ASSERT_FALSE(follower_->state().loadLease()->lease.has_value());
  auto rounds = upstream_.count();
  expectRefused(askFollower(1), "");
  ASSERT_EQ(upstream_.count(), rounds);
}

// RelayMonotone across two failovers: the kept snapshot only moves forward, so every answer is at
// least the latest one served before, whichever node the lease points at.
TEST_F(RoutingInfoRelayTest, KeepsRelayMonotoneAcrossFailover) {
  primary_->config.set_routing_info_relay_upstream_timeout(3_s);
  bump(*primary_);
  expectSnapshot(askFollower(1), Version(2));
  uint32_t last = 2;

  // mgmtd 2 takes over and moves on; the deposed primary is the follower asked.
  failoverTo(*follower_);
  bump(*follower_);
  auto first = folly::coro::blockingWait(ask(*primary_, 1));
  expectSnapshot(first, follower_->version());
  ASSERT_GE(first->info->routingInfoVersion.toUnderType(), last);
  last = first->info->routingInfoVersion.toUnderType();

  // And back: mgmtd 2 is the follower asked, its kept snapshot is behind and the round fetches the
  // newer one.
  failoverTo(*primary_);
  bump(*primary_);
  auto second = askFollower(1);
  expectSnapshot(second, primary_->version());
  ASSERT_GE(second->info->routingInfoVersion.toUnderType(), last);
  expectNoChange(askFollower(second->info->routingInfoVersion.toUnderType()));
  ASSERT_EQ(follower_->state().loadLease()->lease->primary.nodeId, primary_->id);
}

// A failed round records a whitelisted status code: a primary without method 33 (an old binary)
// answers kInvalidMethodID, which must be told apart from a refusal, a timeout and an ACL denial.
TEST_F(RoutingInfoRelayTest, ReportsTheStatusCodeOfAFailedRound) {
  bump(*primary_);
  expectSnapshot(askFollower(1), Version(2));
  collectRelayMetrics();  // reset
  struct Case {
    status_code_t code;
    std::string_view name;
  };
  for (auto c : {Case{MgmtdCode::kNotPrimary, "kNotPrimary"},
                 Case{RPCCode::kTimeout, "kTimeout"},
                 Case{RPCCode::kRequestRefused, "kRequestRefused"},
                 Case{StatusCode::kAccessDenied, "kAccessDenied"},
                 Case{RPCCode::kInvalidMethodID, "kInvalidMethodID"},
                 Case{RPCCode::kSendFailed, "other"}}) {
    upstream_.setInject([c](const GetRoutingInfoReq &) -> Upstream::Injected { return makeError(c.code, "injected"); });
    expectRefused(askFollower(2));
  }
  upstream_.setInject(nullptr);
  auto after = collectRelayMetrics();
  ASSERT_EQ(after.rounds["rpc_error"], 6);
  ASSERT_EQ(after.statusCodes["kNotPrimary"], 1);
  ASSERT_EQ(after.statusCodes["kTimeout"], 1);
  ASSERT_EQ(after.statusCodes["kRequestRefused"], 1);
  ASSERT_EQ(after.statusCodes["kAccessDenied"], 1);
  ASSERT_EQ(after.statusCodes["kInvalidMethodID"], 1);
  ASSERT_EQ(after.statusCodes["other"], 1);
}

// GetRoutingInfoReq as binaries without allowFollower know it.
struct OldGetRoutingInfoReq {
  SERDE_STRUCT_FIELD(clusterId, String{});
  SERDE_STRUCT_FIELD(routingInfoVersion, flat::RoutingInfoVersion(0));
  SERDE_STRUCT_FIELD(user, flat::UserInfo{});
};

// Mixed versions: allowFollower is a trailing field. An old mgmtd ignores it; a request from an old
// client or mgmtd reads as "not allowed".
TEST(GetRoutingInfoReqCompat, AllowFollowerIsATrailingField) {
  auto req = GetRoutingInfoReq::create("cluster", Version(7), flat::UserInfo{}, true);
  OldGetRoutingInfoReq old;
  ASSERT_OK(serde::deserialize(old, serde::serialize(req)));
  ASSERT_EQ(old.clusterId, "cluster");
  ASSERT_EQ(old.routingInfoVersion, Version(7));

  GetRoutingInfoReq decoded;
  ASSERT_OK(serde::deserialize(decoded, serde::serialize(old)));
  ASSERT_EQ(decoded.clusterId, "cluster");
  ASSERT_EQ(decoded.routingInfoVersion, Version(7));
  ASSERT_FALSE(decoded.allowFollower);

  ASSERT_OK(serde::deserialize(decoded, serde::serialize(req)));
  ASSERT_TRUE(decoded.allowFollower);
  ASSERT_FALSE(GetRoutingInfoReq::create("cluster", Version(7)).allowFollower);
}

// A stub that does not override getRoutingInfoWithTimeout (mocks) sends the request as getRoutingInfo.
TEST(MgmtdServiceStubTimeout, DefaultForwardsToGetRoutingInfo) {
  DummyMgmtdServiceStub stub;
  std::vector<GetRoutingInfoReq> seen;
  stub.set_getRoutingInfoFunc([&](const GetRoutingInfoReq &req) {
    seen.push_back(req);
    return GetRoutingInfoRsp::create(nullptr);
  });
  auto req = GetRoutingInfoReq::create("cluster", Version(7), flat::UserInfo{}, true);
  IMgmtdServiceStub &base = stub;
  ASSERT_OK(folly::coro::blockingWait(base.getRoutingInfoWithTimeout(req, 5_s, false)));
  ASSERT_EQ(seen.size(), 1);
  ASSERT_EQ(seen[0].routingInfoVersion, Version(7));
  ASSERT_TRUE(seen[0].allowFollower);
}

// Likewise getRoutingInfoForRelayWithTimeout sends the request as getRoutingInfoForRelay.
TEST(MgmtdServiceStubTimeout, DefaultForwardsToGetRoutingInfoForRelay) {
  DummyMgmtdServiceStub stub;
  std::vector<GetRoutingInfoReq> seen;
  stub.set_getRoutingInfoForRelayFunc([&](const GetRoutingInfoReq &req) {
    seen.push_back(req);
    return GetRoutingInfoRsp::create(nullptr);
  });
  auto req = GetRoutingInfoReq::create("cluster", Version(7));
  IMgmtdServiceStub &base = stub;
  ASSERT_OK(folly::coro::blockingWait(base.getRoutingInfoForRelayWithTimeout(req, 5_s, false)));
  ASSERT_EQ(seen.size(), 1);
  ASSERT_EQ(seen[0].routingInfoVersion, Version(7));
}

// Every method answers after `delay`.
class SlowMgmtdService : public serde::ServiceWrapper<SlowMgmtdService, MgmtdServiceBase> {
 public:
  explicit SlowMgmtdService(Duration delay)
      : delay_(delay) {}

#define DEFINE_SERDE_SERVICE_METHOD_FULL(svc, name, Name, id, reqtype, rsptype) \
  CoTryTask<rsptype> name(serde::CallContext &, const reqtype &) {              \
    co_await folly::coro::sleep(delay_);                                        \
    co_return rsptype{};                                                        \
  }
#include "fbs/mgmtd/MgmtdServiceDef.h"

 private:
  Duration delay_;
};

// The real stub applies the given timeout instead of the net client's default (1s).
TEST(MgmtdServiceStubTimeout, RealStubUsesTheTimeout) {
  auto ctx = serde::ClientMockContext::create(std::make_unique<SlowMgmtdService>(1500_ms));
  MgmtdServiceStub<serde::ClientMockContext> stub(ctx);
  auto req = GetRoutingInfoReq::create("cluster", Version(7));
  folly::coro::blockingWait([&]() -> CoTask<void> {
    CO_ASSERT_ERROR(co_await stub.getRoutingInfo(req, false), RPCCode::kTimeout);
    CO_ASSERT_ERROR(co_await stub.getRoutingInfoWithTimeout(req, 100_ms, false), RPCCode::kTimeout);
    CO_ASSERT_OK(co_await stub.getRoutingInfoWithTimeout(req, 10_s, false));
    CO_ASSERT_ERROR(co_await stub.getRoutingInfoForRelay(req, false), RPCCode::kTimeout);
    CO_ASSERT_ERROR(co_await stub.getRoutingInfoForRelayWithTimeout(req, 100_ms, false), RPCCode::kTimeout);
    CO_ASSERT_OK(co_await stub.getRoutingInfoForRelayWithTimeout(req, 10_s, false));
  }());
}
}  // namespace
}  // namespace hf3fs::mgmtd::testing
