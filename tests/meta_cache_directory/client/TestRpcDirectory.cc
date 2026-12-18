#include <arpa/inet.h>
#include <array>
#include <condition_variable>
#include <folly/ScopeGuard.h>
#include <folly/Synchronized.h>
#include <folly/executors/CPUThreadPoolExecutor.h>
#include <folly/experimental/coro/Baton.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <gtest/gtest.h>
#include <mutex>
#include <sys/socket.h>
#include <type_traits>
#include <unistd.h>

#include "common/monitor/Monitor.h"
#include "common/net/Client.h"
#include "common/net/Server.h"
#include "common/net/Transport.h"
#include "meta_cache_directory/client/Directory.h"
#include "meta_cache_directory/common/SerdeService.h"
#include "tests/GtestHelpers.h"
#include "tests/meta_cache_directory/common/ShardMemory.h"

namespace hf3fs::meta_cache_directory::client {
namespace {

struct ProbeGate {
  void arrive() {
    std::lock_guard lock(mutex);
    ++arrivals;
    arrived.notify_all();
  }
  bool waitForArrivals(size_t count) {
    std::unique_lock lock(mutex);
    return arrived.wait_for(lock, std::chrono::seconds(1), [&] { return arrivals >= count; });
  }

  std::mutex mutex;
  std::condition_variable arrived;
  size_t arrivals = 0;
  folly::coro::Baton release;
};

class RecordingDirectoryService : public serde::ServiceWrapper<RecordingDirectoryService, MetaCacheDirectorySerde> {
 public:
  enum Method { Begin, Finish, Probe, Report, Query };
  struct State {
    std::array<std::vector<std::vector<uint32_t>>, 5> requests;
    std::shared_ptr<ProbeGate> gate;
    bool shortResponse = false;
  };

  CoTryTask<BeginRsp> begin(serde::CallContext &, const BeginReq &request) {
    record(Begin, request);
    const auto gate = state_.rlock()->gate;
    if (gate) {
      gate->arrive();
      co_await gate->release;
    }
    co_return response<BeginRsp>(request);
  }
  CoTryTask<FinishRsp> finish(serde::CallContext &, const FinishReq &request) {
    record(Finish, request);
    const auto gate = state_.rlock()->gate;
    if (gate) {
      gate->arrive();
      co_await gate->release;
    }
    co_return response<FinishRsp>(request);
  }
  CoTryTask<ProbeBatchRsp> probeBatch(serde::CallContext &, const ProbeBatchReq &request) {
    record(Probe, request);
    const auto gate = state_.rlock()->gate;
    if (gate) {
      gate->arrive();
      co_await gate->release;
    }
    co_return response<ProbeBatchRsp>(request);
  }
  CoTryTask<ReportReadSessionsRsp> reportReadSessions(serde::CallContext &, const ReportReadSessionsReq &request) {
    record(Report, request);
    co_return response<ReportReadSessionsRsp>(request);
  }
  // Even shards answer odd inodes as held and even ones as idle.
  CoTryTask<QueryReadSessionsRsp> queryReadSessions(serde::CallContext &, const QueryReadSessionsReq &request) {
    record(Query, request);
    QueryReadSessionsRsp response;
    for (const auto &item : request.items) {
      if (item.shard % 2) {
        response.results.emplace_back(makeError(StatusCode::kInvalidArg, fmt::format("shard={}", item.shard)));
        continue;
      }
      ReadSessionReply reply;
      reply.ttlSeconds = 360;
      for (auto inode : item.inodes)
        reply.states.push_back(inode % 2 ? ReadSessionState::kHeld : ReadSessionState::kIdle);
      response.results.emplace_back(std::move(reply));
    }
    co_return response;
  }
  void setGate(std::shared_ptr<ProbeGate> gate) { state_.wlock()->gate = std::move(gate); }
  void releaseGate() {
    if (auto gate = state_.rlock()->gate) gate->release.post();
  }
  void shortResponse() { state_.wlock()->shortResponse = true; }
  void clearRequests() { state_.wlock()->requests = {}; }
  std::vector<std::vector<uint32_t>> requests(Method method) const { return state_.rlock()->requests[method]; }

 private:
  template <typename Request>
  void record(Method method, const Request &request) {
    std::vector<uint32_t> shards;
    for (const auto &item : request.items) shards.push_back(item.shard);
    state_.wlock()->requests[method].push_back(std::move(shards));
  }
  template <typename Response, typename Request>
  Response response(const Request &request) {
    Response response;
    for (const auto &item : request.items) {
      if (item.shard % 2)
        response.results.emplace_back(makeError(StatusCode::kInvalidArg, fmt::format("shard={}", item.shard)));
      else
        response.results.emplace_back(Void{});
    }
    if (state_.rlock()->shortResponse) response.results.pop_back();
    return response;
  }
  folly::Synchronized<State> state_;
};

class TestRpcDirectory : public ::testing::Test {
 protected:
  void SetUp() override {
    serverConfig_.set_groups_length(services_.size());
    ASSERT_EQ(serverConfig_.groups_length(), services_.size());
    for (size_t index = 0; index < services_.size(); ++index) {
      auto &group = serverConfig_.groups(index);
      // LOCAL selects loopback and still serves binary RPC over TCP sockets.
      group.set_network_type(net::Address::LOCAL);
      group.set_services({"MetaCacheDirectorySerde"});
      group.listener().set_filter_list({"lo"});
      group.listener().set_listen_port(0);
    }
    server_ = std::make_unique<net::Server>(serverConfig_);
    ASSERT_OK(server_->setup());
    ASSERT_EQ(server_->groups().size(), services_.size());
    for (size_t index = 0; index < services_.size(); ++index) {
      auto service = std::make_shared<RecordingDirectoryService>();
      services_[index] = service;
      ASSERT_OK(server_->groups()[index]->addSerdeService(std::move(service)));
    }
    ASSERT_OK(server_->start());
    rpc_ = std::make_unique<net::Client>(clientConfig_);
    ASSERT_OK(rpc_->start());
    directoryConfig_.read_buffer().set_shards(1);
    directoryConfig_.read_buffer().set_bytes_per_shard(Size(128));
    directory_ = std::make_unique<RpcDirectory>(*rpc_, directoryConfig_);

    // Establish every TCP connection before exercising deadlines, so this is
    // a server-response timeout test rather than a connection setup benchmark.
    std::vector<ShardDescriptor> warmup;
    for (size_t index = 0; index < services_.size(); ++index) warmup.push_back(descriptor(index, 0));
    const auto ready = folly::coro::blockingWait(directory_->probeBatch(std::move(warmup)));
    ASSERT_OK(ready);
    for (const auto &result : *ready) ASSERT_OK(result);
    for (const auto &service : services_) service->clearRequests();
  }
  void TearDown() override {
    for (const auto &service : services_)
      if (service) service->releaseGate();
    directory_.reset();
    if (rpc_) rpc_->stopAndJoin();
    if (server_) server_->stopAndJoin();
  }
  ShardDescriptor descriptor(size_t server, uint32_t shard) const {
    auto descriptor = test::fakeDescriptor(shard);
    descriptor.addresses = server_->groups()[server]->addressList();
    return descriptor;
  }
  template <typename Item>
  void expectItems(const Result<std::vector<Item>> &result, const std::vector<uint32_t> &shards) {
    ASSERT_OK(result);
    ASSERT_EQ(result->size(), shards.size());
    for (size_t index = 0; index < shards.size(); ++index) {
      const auto &status = [&]() -> const Result<Void> & {
        if constexpr (std::is_same_v<Item, BeginResult>) {
          EXPECT_TRUE((*result)[index].mayHaveRegistered);
          return (*result)[index].status;
        } else {
          return (*result)[index];
        }
      }();
      if (shards[index] % 2) {
        ASSERT_ERROR(status, StatusCode::kInvalidArg);
        EXPECT_EQ(status.error().message(), fmt::format("shard={}", shards[index]));
      } else {
        ASSERT_OK(status);
      }
    }
  }

  net::Server::Config serverConfig_;
  net::Client::Config clientConfig_;
  RpcDirectory::Config directoryConfig_;
  std::array<std::shared_ptr<RecordingDirectoryService>, 3> services_;
  std::unique_ptr<net::Server> server_;
  std::unique_ptr<net::Client> rpc_;
  std::unique_ptr<RpcDirectory> directory_;
};

TEST_F(TestRpcDirectory, DifferentNodesTimeOutConcurrentlyAndHealthyItemsKeepTheirPositions) {
  directoryConfig_.set_timeout(2_s);
  directoryConfig_.set_rdma_read_timeout(50_ms);
  const auto started = SteadyClock::now();
  auto gate = std::make_shared<ProbeGate>();
  for (size_t index = 0; index < 2; ++index) services_[index]->setGate(gate);
  SCOPE_EXIT { gate->release.post(); };
  folly::CPUThreadPoolExecutor executor(1);
  auto response = directory_
                      ->probeBatch({descriptor(1, 3),
                                    descriptor(0, 1),
                                    descriptor(2, 4),
                                    descriptor(1, 2),
                                    descriptor(0, 0),
                                    descriptor(2, 5)})
                      .scheduleOn(&executor)
                      .start();
  // Both unavailable nodes must receive their request while the first RPC is still
  // blocked. A serial implementation cannot reach the second node before its
  // predecessor's 2 s deadline. Keep the gate closed through the real timeout.
  EXPECT_TRUE(gate->waitForArrivals(2));
  const auto result = std::move(response).get();
  EXPECT_GE(SteadyClock::now() - started, std::chrono::seconds(1));
  ASSERT_OK(result);
  ASSERT_EQ(result->size(), 6);
  for (auto index : {0, 1, 3, 4}) ASSERT_ERROR((*result)[index], RPCCode::kTimeout);
  ASSERT_OK((*result)[2]);
  ASSERT_ERROR((*result)[5], StatusCode::kInvalidArg);
  EXPECT_EQ((*result)[5].error().message(), "shard=5");
  EXPECT_EQ(services_[0]->requests(RecordingDirectoryService::Probe), (std::vector<std::vector<uint32_t>>{{1, 0}}));
  EXPECT_EQ(services_[2]->requests(RecordingDirectoryService::Probe), (std::vector<std::vector<uint32_t>>{{4, 5}}));
}

TEST_F(TestRpcDirectory, ReadSessionsPreserveInterleavedServerAndItemOrder) {
  const std::vector<ShardDescriptor> descriptors{descriptor(1, 5),
                                                 descriptor(0, 2),
                                                 descriptor(2, 0),
                                                 descriptor(0, 3)};
  std::vector<ReadSessionBatch> batches;
  for (const auto &descriptor : descriptors) batches.push_back({descriptor, {descriptor.shard * 1000ull + 7, 42}});
  expectItems(folly::coro::blockingWait(directory_->reportReadSessions(batches)), {5, 2, 0, 3});
  EXPECT_EQ(services_[0]->requests(RecordingDirectoryService::Report), (std::vector<std::vector<uint32_t>>{{2, 3}}));

  auto replies = folly::coro::blockingWait(directory_->queryReadSessions(std::move(batches)));
  ASSERT_OK(replies);
  ASSERT_EQ(replies->size(), 4);
  for (auto index : {0, 3}) ASSERT_ERROR((*replies)[index], StatusCode::kInvalidArg);
  for (auto index : {1, 2}) {
    ASSERT_OK((*replies)[index]);
    EXPECT_EQ((*replies)[index]->ttlSeconds, 360);
    EXPECT_EQ((*replies)[index]->states, (std::vector{ReadSessionState::kHeld, ReadSessionState::kIdle}));
  }
  EXPECT_EQ(services_[2]->requests(RecordingDirectoryService::Query), (std::vector<std::vector<uint32_t>>{{0}}));
}

TEST_F(TestRpcDirectory, ProbeBeginAndFinishPreserveInterleavedServerAndItemOrder) {
  const std::vector<ShardDescriptor> descriptors{descriptor(1, 5),
                                                 descriptor(0, 2),
                                                 descriptor(2, 0),
                                                 descriptor(1, 4),
                                                 descriptor(0, 3)};
  expectItems(folly::coro::blockingWait(directory_->probeBatch(descriptors)), {5, 2, 0, 4, 3});
  std::vector<Registration> registrations;
  std::vector<Completion> completions;
  const AttemptId attempt{Uuid::random(), 1};
  for (const auto &descriptor : descriptors) {
    registrations.push_back(
        {descriptor, attempt, {uint64_t(descriptor.shard) * Layout::bucketsPerShard()}, CommitFence::token(0)});
    completions.push_back({descriptor, attempt, 10});
  }
  expectItems(folly::coro::blockingWait(directory_->beginBatch(std::move(registrations))), {5, 2, 0, 4, 3});
  expectItems(folly::coro::blockingWait(directory_->finishBatch(std::move(completions))), {5, 2, 0, 4, 3});
  for (auto method :
       {RecordingDirectoryService::Probe, RecordingDirectoryService::Begin, RecordingDirectoryService::Finish}) {
    EXPECT_EQ(services_[0]->requests(method), (std::vector<std::vector<uint32_t>>{{2, 3}}));
    EXPECT_EQ(services_[1]->requests(method), (std::vector<std::vector<uint32_t>>{{5, 4}}));
    EXPECT_EQ(services_[2]->requests(method), (std::vector<std::vector<uint32_t>>{{0}}));
  }
}

TEST_F(TestRpcDirectory, MalformedNodeResponsePreservesOtherGroupsAndTheirSendObservations) {
  services_[1]->shortResponse();
  const auto healthy = descriptor(0, 0), malformed = descriptor(1, 2);
  const auto probed = folly::coro::blockingWait(directory_->probeBatch({malformed, healthy}));
  ASSERT_OK(probed);
  ASSERT_EQ(probed->size(), 2);
  ASSERT_ERROR((*probed)[0], StatusCode::kDataCorruption);
  ASSERT_OK((*probed)[1]);
  const AttemptId attempt{Uuid::random(), 1};
  const auto begun = folly::coro::blockingWait(
      directory_->beginBatch({{malformed, attempt, {2 * Layout::bucketsPerShard()}, CommitFence::token(0)},
                              {healthy, attempt, {0}, CommitFence::token(0)}}));
  ASSERT_OK(begun);
  ASSERT_EQ(begun->size(), 2);
  ASSERT_ERROR((*begun)[0].status, StatusCode::kDataCorruption);
  ASSERT_OK((*begun)[1].status);
  EXPECT_TRUE((*begun)[0].mayHaveRegistered);
  EXPECT_TRUE((*begun)[1].mayHaveRegistered);
  const auto finished =
      folly::coro::blockingWait(directory_->finishBatch({{malformed, attempt, 10}, {healthy, attempt, 10}}));
  ASSERT_OK(finished);
  ASSERT_EQ(finished->size(), 2);
  ASSERT_ERROR((*finished)[0], StatusCode::kDataCorruption);
  ASSERT_OK((*finished)[1]);
  EXPECT_EQ(services_[0]->requests(RecordingDirectoryService::Begin).size(), 1);
  EXPECT_EQ(services_[0]->requests(RecordingDirectoryService::Finish).size(), 1);
}

TEST_F(TestRpcDirectory, BeginAndFinishShareHotUpdatedTimeoutWithoutRetries) {
  using namespace std::literals;
  ASSERT_EQ(directoryConfig_.timeout(), 1_s);
  ASSERT_FALSE(directoryConfig_.update("finish_timeout = '2s'"sv, true));
  ASSERT_OK(directoryConfig_.update("timeout = '2s'"sv, true));
  auto gate = std::make_shared<ProbeGate>();
  services_[1]->setGate(gate);
  SCOPE_EXIT { gate->release.post(); };
  const AttemptId attempt{Uuid::random(), 1};
  const auto startedBegin = SteadyClock::now();
  const auto begun = folly::coro::blockingWait(
      directory_->beginBatch({{descriptor(1, 2), attempt, {2 * Layout::bucketsPerShard()}, CommitFence::token(0)},
                              {descriptor(0, 0), attempt, {0}, CommitFence::token(0)},
                              {descriptor(1, 4), attempt, {4 * Layout::bucketsPerShard()}, CommitFence::token(0)},
                              {descriptor(2, 3), attempt, {3 * Layout::bucketsPerShard()}, CommitFence::token(0)}}));
  EXPECT_GE(SteadyClock::now() - startedBegin, std::chrono::milliseconds(1500));
  ASSERT_OK(begun);
  ASSERT_EQ(begun->size(), 4);
  ASSERT_ERROR((*begun)[0].status, RPCCode::kTimeout);
  ASSERT_OK((*begun)[1].status);
  ASSERT_ERROR((*begun)[2].status, RPCCode::kTimeout);
  ASSERT_ERROR((*begun)[3].status, StatusCode::kInvalidArg);
  for (const auto &result : *begun) EXPECT_TRUE(result.mayHaveRegistered);
  const auto startedFinish = SteadyClock::now();
  const auto finished = folly::coro::blockingWait(directory_->finishBatch({{descriptor(1, 2), attempt, 10},
                                                                           {descriptor(0, 0), attempt, 10},
                                                                           {descriptor(1, 4), attempt, 10},
                                                                           {descriptor(2, 3), attempt, 10}}));
  EXPECT_GE(SteadyClock::now() - startedFinish, std::chrono::milliseconds(1500));
  ASSERT_OK(finished);
  ASSERT_EQ(finished->size(), 4);
  ASSERT_ERROR((*finished)[0], RPCCode::kTimeout);
  ASSERT_OK((*finished)[1]);
  ASSERT_ERROR((*finished)[2], RPCCode::kTimeout);
  ASSERT_ERROR((*finished)[3], StatusCode::kInvalidArg);
  EXPECT_EQ((*finished)[3].error().message(), "shard=3");
  EXPECT_EQ(services_[1]->requests(RecordingDirectoryService::Finish), (std::vector<std::vector<uint32_t>>{{2, 4}}));
  EXPECT_EQ(services_[0]->requests(RecordingDirectoryService::Finish), (std::vector<std::vector<uint32_t>>{{0}}));
  EXPECT_EQ(services_[2]->requests(RecordingDirectoryService::Finish), (std::vector<std::vector<uint32_t>>{{3}}));
  EXPECT_EQ(services_[1]->requests(RecordingDirectoryService::Begin), (std::vector<std::vector<uint32_t>>{{2, 4}}));
  EXPECT_EQ(services_[0]->requests(RecordingDirectoryService::Begin), (std::vector<std::vector<uint32_t>>{{0}}));
  EXPECT_EQ(services_[2]->requests(RecordingDirectoryService::Begin), (std::vector<std::vector<uint32_t>>{{3}}));
}

TEST_F(TestRpcDirectory, UnsentBeginItemsDoNotEraseOtherNodesSendObservations) {
  directoryConfig_.set_timeout(100_ms);
  // Reserve a loopback port without listening. No peer can accept a request,
  // and keeping the socket open prevents another test/process taking the port.
  const auto fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
  ASSERT_GE(fd, 0);
  SCOPE_EXIT { ::close(fd); };
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  ASSERT_EQ(::bind(fd, reinterpret_cast<sockaddr *>(&address), sizeof(address)), 0);
  socklen_t length = sizeof(address);
  ASSERT_EQ(::getsockname(fd, reinterpret_cast<sockaddr *>(&address), &length), 0);
  auto unavailable = descriptor(0, 2);
  unavailable.addresses = {net::Address(address.sin_addr.s_addr, ntohs(address.sin_port), net::Address::TCP)};
  auto unavailableSibling = unavailable;
  unavailableSibling.shard = 4;

  const AttemptId attempt{Uuid::random(), 1};
  const auto begun = folly::coro::blockingWait(
      directory_->beginBatch({{unavailable, attempt, {2 * Layout::bucketsPerShard()}, CommitFence::token(0)},
                              {descriptor(0, 0), attempt, {0}, CommitFence::token(0)},
                              {unavailableSibling, attempt, {4 * Layout::bucketsPerShard()}, CommitFence::token(0)},
                              {descriptor(2, 3), attempt, {3 * Layout::bucketsPerShard()}, CommitFence::token(0)}}));
  ASSERT_OK(begun);
  ASSERT_EQ(begun->size(), 4);
  for (const auto index : {0, 2}) {
    EXPECT_FALSE((*begun)[index].status);
    EXPECT_FALSE((*begun)[index].mayHaveRegistered);
  }
  ASSERT_OK((*begun)[1].status);
  EXPECT_TRUE((*begun)[1].mayHaveRegistered);
  ASSERT_ERROR((*begun)[3].status, StatusCode::kInvalidArg);
  EXPECT_TRUE((*begun)[3].mayHaveRegistered);
  EXPECT_EQ(services_[0]->requests(RecordingDirectoryService::Begin), (std::vector<std::vector<uint32_t>>{{0}}));
  EXPECT_EQ(services_[2]->requests(RecordingDirectoryService::Begin), (std::vector<std::vector<uint32_t>>{{3}}));
}

TEST_F(TestRpcDirectory, FailedSendOnAcquiredTransportKeepsConservativeObservation) {
  const auto target = descriptor(0, 0);
  auto transport = rpc_->ioWorker().tryAcquireTransport(net::AddressList::from(target.addresses));
  ASSERT_NE(transport, nullptr);
  ASSERT_FALSE(transport->invalidated());
  transport->invalidate(false);
  // Drain the original client before handing off the new request, so no old
  // write task can race this assertion. The transport and its IOWorker object
  // remain alive; send() takes the real invalidated-transport failure path.
  rpc_->stopAndJoin();
  ASSERT_TRUE(transport->invalidated());

  serde::ClientContext context(transport);
  BeginReq request;
  BeginItem item;
  item.shard = target.shard;
  item.instanceId = target.instanceId;
  item.attempt = AttemptId{Uuid::random(), 1};
  item.buckets = {0};
  item.commitFence = CommitFence::token(0);
  request.items.push_back(std::move(item));
  bool mayHaveBeenSent = false;
  net::UserRequestOptions options;
  options.timeout = 100_ms;
  options.sendRetryTimes = 0;
  options.mayHaveBeenSent = &mayHaveBeenSent;
  const auto result = folly::coro::blockingWait(MetaCacheDirectorySerde<>::begin(context, request, &options));
  ASSERT_ERROR(result, RPCCode::kSendFailed);
  // Handoff is conservative even when this specific failed send delivered no
  // request. Never infer "not sent" from the returned error or failure list.
  EXPECT_TRUE(mayHaveBeenSent);
  EXPECT_TRUE(services_[0]->requests(RecordingDirectoryService::Begin).empty());
}

TEST_F(TestRpcDirectory, BeginAndFinishLatencyIncludeSuccessfulAndFailedCalls) {
  auto &collector = monitor::Monitor::getDefaultInstance().getCollector();
  std::vector<monitor::Sample> samples;
  collector.collectAll(0, samples, false);
  samples.clear();

  const AttemptId attempt{Uuid::random(), 1};
  const auto healthy = descriptor(0, 0), malformed = descriptor(1, 2);
  const auto begun =
      folly::coro::blockingWait(directory_->beginBatch({{healthy, attempt, {0}, CommitFence::token(0)}}));
  ASSERT_OK(begun);
  ASSERT_OK(begun->front().status);
  const auto finished = folly::coro::blockingWait(directory_->finishBatch({{healthy, attempt, 10}}));
  ASSERT_OK(finished);
  ASSERT_OK(finished->front());

  services_[1]->shortResponse();
  const auto failedBegin = folly::coro::blockingWait(
      directory_->beginBatch({{malformed, attempt, {2 * Layout::bucketsPerShard()}, CommitFence::token(0)}}));
  ASSERT_OK(failedBegin);
  ASSERT_ERROR(failedBegin->front().status, StatusCode::kDataCorruption);
  const auto failedFinish = folly::coro::blockingWait(directory_->finishBatch({{malformed, attempt, 10}}));
  ASSERT_OK(failedFinish);
  ASSERT_ERROR(failedFinish->front(), StatusCode::kDataCorruption);

  collector.collectAll(0, samples, false);
  for (const auto name : {"meta_cache_directory.client.begin_latency", "meta_cache_directory.client.finish_latency"}) {
    const auto found =
        std::find_if(samples.begin(), samples.end(), [&](const auto &sample) { return sample.name == name; });
    ASSERT_NE(found, samples.end());
    ASSERT_TRUE(found->isDistribution());
    EXPECT_EQ(found->dist().cnt, 2);
    EXPECT_GT(found->dist().min, 0);
  }
}

TEST_F(TestRpcDirectory, ReadyTcpConnectionBypassesRdmaReadWithoutInvalidatingRpc) {
  const auto target = descriptor(0, 0);
  auto transport = rpc_->ioWorker().tryAcquireTransport(net::AddressList::from(target.addresses));
  ASSERT_NE(transport, nullptr);
  ASSERT_EQ(transport->ibSocket(), nullptr);
  const WordRead read{&target, 0};
  Result<uint64_t> word = uint64_t{0};
  folly::coro::blockingWait(directory_->readWords({&read, 1}, {&word, 1}));
  ASSERT_ERROR(word, RPCCode::kConnectRetryable);
  const auto stillReady = rpc_->ioWorker().tryAcquireTransport(net::AddressList::from(target.addresses));
  EXPECT_EQ(stillReady, transport);
  expectItems(folly::coro::blockingWait(directory_->probeBatch({target})), {0});
}

}  // namespace
}  // namespace hf3fs::meta_cache_directory::client
