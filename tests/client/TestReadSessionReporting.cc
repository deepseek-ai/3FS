#include <algorithm>
#include <cerrno>
#include <folly/experimental/coro/BlockingWait.h>
#include <functional>
#include <gtest/gtest.h>
#include <memory>
#include <mutex>
#include <vector>

#include "client/meta/MetaClientImpl.h"
#include "common/serde/Serde.h"
#include "fbs/meta/MockService.h"
#include "fbs/meta/Utils.h"
#include "fuse/ReadSessionRegistry.h"
#include "stubs/MetaService/MockMetaServiceStub.h"
#include "tests/FakeMgmtdClient.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::test {
namespace {
using meta::InodeId;
using meta::ReportReadSessionsReq;
using meta::ReportReadSessionsRsp;
using meta::client::MetaClientImpl;

struct ReportState {
  std::vector<ReportReadSessionsReq> requests;
  std::vector<net::UserRequestOptions> options;
  bool cancellationRequested = false;
  std::vector<status_code_t> errors;
  std::function<void()> onReport;
};

struct RecordingStub : meta::DummyMetaServiceStub {
  explicit RecordingStub(ReportState &state)
      : state(state) {}

  CoTryTask<ReportReadSessionsRsp> reportReadSessions(const ReportReadSessionsReq &req,
                                                      const net::UserRequestOptions &options,
                                                      serde::Timestamp *) override {
    state.requests.push_back(req);
    state.options.push_back(options);
    state.cancellationRequested = (co_await folly::coro::co_current_cancellation_token).isCancellationRequested();
    if (state.onReport) state.onReport();
    const auto attempt = state.requests.size() - 1;
    if (attempt < state.errors.size() && state.errors[attempt] != StatusCode::kOK) {
      co_return makeError(state.errors[attempt]);
    }
    co_return ReportReadSessionsRsp{};
  }

  ReportState &state;
};

std::unique_ptr<MetaClientImpl> makeClient(const MetaClientImpl::Config &config,
                                           ClientId clientId,
                                           ReportState &state,
                                           MetaClientImpl::ReadonlyChecker readonly = nullptr) {
  auto holder = std::make_shared<meta::MockMetaStubHolder>();
  holder->setStub(std::make_unique<RecordingStub>(state));
  auto factory =
      std::make_unique<MetaClientImpl::StubFactory>(stubs::StubMockContext<meta::IMetaServiceStub>{std::move(holder)});
  return std::make_unique<MetaClientImpl>(clientId,
                                          config,
                                          std::move(factory),
                                          tests::FakeMgmtdClient::create({}, 1, 0),
                                          nullptr,
                                          false,
                                          std::move(readonly));
}
}  // namespace

TEST(TestReadSessionReporting, RpcAccessAllowsReadOnlyClients) {
  const auto &readonly = serde::detail::ReadonlyMethodIds<meta::MetaSerde<>>::value;
  for (auto id : {meta::MetaSerde<>::reportReadSessionsMethodId, meta::MetaSerde<>::queryReadSessionsMethodId}) {
    EXPECT_NE(std::find(readonly.begin(), readonly.end(), id), readonly.end());
  }
}

TEST(TestReadSessionReporting, UnreadyIsRetryableWithoutMarkingTheServerFailed) {
  const auto status = Status(MetaCode::kReadSessionNotReady);
  EXPECT_TRUE(meta::ErrorHandling::retryable(status));
  EXPECT_FALSE(meta::ErrorHandling::success(status));
  EXPECT_FALSE(meta::ErrorHandling::serverError(status));
  EXPECT_EQ(StatusCode::toErrno(status.code()), EAGAIN);
}

TEST(TestReadSessionReporting, SendsOriginalSampleOnReadOnlyClient) {
  MetaClientImpl::Config config;
  config.retry_default().set_rpc_timeout(1_min);
  config.retry_read_sessions().set_rpc_timeout(3_s);
  ReportState state;
  auto clientId = ClientId::random();
  auto client = makeClient(config, clientId, state, [](const auto &) { return true; });
  const auto observedAt = UtcTime::now() - 2_s;
  const auto inodes = std::vector{InodeId(42), InodeId(43)};
  ASSERT_OK(folly::coro::blockingWait(client->reportReadSessions(inodes, observedAt)));
  ASSERT_EQ(state.requests.size(), 1);
  EXPECT_EQ(state.requests.front().client.uuid, clientId.uuid);
  EXPECT_EQ(state.requests.front().inodes, inodes);
  EXPECT_EQ(state.requests.front().observedAt, observedAt);
  ASSERT_TRUE(state.options.front().timeout);
  EXPECT_EQ(*state.options.front().timeout, 3_s);
}

TEST(TestReadSessionReporting, SplitsMoreThan32KOpenInodes) {
  MetaClientImpl::Config config;
  ReportState state;
  auto client = makeClient(config, ClientId::random(), state);
  std::vector<InodeId> inodes;
  for (size_t i = 1; i <= 65537; ++i) inodes.emplace_back(i);
  ASSERT_OK(folly::coro::blockingWait(client->reportReadSessions(inodes, UtcTime::now())));
  ASSERT_EQ(state.requests.size(), 3);
  EXPECT_EQ(state.requests[0].inodes.size(), 32768);
  EXPECT_EQ(state.requests[1].inodes.size(), 32768);
  EXPECT_EQ(state.requests[2].inodes.size(), 1);
  std::vector<InodeId> reported;
  for (const auto &request : state.requests) {
    reported.insert(reported.end(), request.inodes.begin(), request.inodes.end());
  }
  EXPECT_EQ(reported, inodes);
}

TEST(TestReadSessionReporting, ReportAndQueryRoundTripMoreThan32KInodes) {
  ReportReadSessionsReq report;
  report.client = ClientId::random();
  report.observedAt = UtcTime::now();
  for (size_t i = 1; i <= 32769; ++i) report.inodes.emplace_back(i);
  const auto reportBytes = serde::serialize(report);
  ReportReadSessionsReq decodedReport;
  ASSERT_OK(serde::deserialize(decodedReport, reportBytes));
  ASSERT_OK(decodedReport.valid());
  EXPECT_EQ(decodedReport.inodes, report.inodes);
  EXPECT_EQ(decodedReport.client.uuid, report.client.uuid);
  EXPECT_EQ(decodedReport.observedAt, report.observedAt);

  meta::QueryReadSessionsReq query;
  query.inodes = report.inodes;
  const auto queryBytes = serde::serialize(query);
  meta::QueryReadSessionsReq decodedQuery;
  ASSERT_OK(serde::deserialize(decodedQuery, queryBytes));
  ASSERT_OK(decodedQuery.valid());
  EXPECT_EQ(decodedQuery.inodes, query.inodes);
}

TEST(TestReadSessionReporting, ReportAndQueryRejectIdsAboveRealInodes) {
  ReportReadSessionsReq report;
  meta::QueryReadSessionsReq query;
  for (auto invalid : {InodeId::metaJson(), InodeId::iorPoll(), InodeId(InodeId::normalMax().u64() + 1)}) {
    report.inodes = {InodeId(42), invalid};
    query.inodes = report.inodes;
    ASSERT_ERROR(report.valid(), StatusCode::kInvalidArg);
    ASSERT_ERROR(query.valid(), StatusCode::kInvalidArg);
  }
  report.inodes = {InodeId::normalMax()};
  query.inodes = report.inodes;
  ASSERT_OK(report.valid());
  ASSERT_OK(query.valid());
}

TEST(TestReadSessionReporting, BatchSizeUpdatesApplyToTheNextBatch) {
  MetaClientImpl::Config config;
  config.set_read_session_report_batch_size(2);
  ReportState state;
  state.onReport = [&] { config.set_read_session_report_batch_size(3); };
  auto client = makeClient(config, ClientId::random(), state);
  std::vector<InodeId> inodes;
  for (size_t i = 1; i <= 7; ++i) inodes.emplace_back(i);
  ASSERT_OK(folly::coro::blockingWait(client->reportReadSessions(inodes, UtcTime::now())));
  ASSERT_EQ(state.requests.size(), 3);
  EXPECT_EQ(state.requests[0].inodes, (std::vector{InodeId(1), InodeId(2)}));
  EXPECT_EQ(state.requests[1].inodes, (std::vector{InodeId(3), InodeId(4), InodeId(5)}));
  EXPECT_EQ(state.requests[2].inodes, (std::vector{InodeId(6), InodeId(7)}));
  EXPECT_FALSE(config.update(toml::parse("read_session_report_batch_size = 0"), true));
  ASSERT_OK(config.update(toml::parse("read_session_report_batch_size = 65536"), true));
  ASSERT_OK(config.update(toml::parse("read_session_report_batch_size = 1048576"), true));
  EXPECT_FALSE(config.update(toml::parse("read_session_report_batch_size = 1048577"), true));
  EXPECT_EQ(config.read_session_report_batch_size(), 1048576);
}

TEST(TestReadSessionReporting, LaterBatchesResampleAfterSlowReportsAndSkipClosedInodes) {
  MetaClientImpl::Config config;
  config.set_read_session_report_batch_size(2);
  ReportState state;
  auto client = makeClient(config, ClientId::random(), state);
  fuse::ReadSessionRegistry registry;
  std::vector<fuse::ReadSessionRegistry::Pin> handles;
  std::vector<InodeId> candidates;
  for (size_t i = 1; i <= 5; ++i) {
    candidates.emplace_back(i);
    handles.push_back(registry.pin(InodeId(i)));
  }
  // Model a first batch taking longer than max_report_age without sleeping.
  const auto initialTime = UtcTime::fromSeconds(1000);
  auto sampleTime = initialTime;
  size_t samples = 0;
  state.onReport = [&] {
    EXPECT_GE(state.requests.back().observedAt, sampleTime - 30_s);
    if (state.requests.size() == 1) {
      sampleTime = sampleTime + 1_min;
      handles[2] = {};
      handles[3] = {};
    }
  };
  ASSERT_OK(folly::coro::blockingWait(client->reportReadSessions(std::move(candidates), [&](auto &batch) {
    ++samples;
    registry.resample(batch);
    return sampleTime;
  })));
  EXPECT_EQ(samples, 3);
  ASSERT_EQ(state.requests.size(), 2);
  EXPECT_EQ(state.requests[0].inodes, (std::vector{InodeId(1), InodeId(2)}));
  EXPECT_EQ(state.requests[0].observedAt, initialTime);
  EXPECT_EQ(state.requests[1].inodes, (std::vector{InodeId(5)}));
  EXPECT_EQ(state.requests[1].observedAt, initialTime + 1_min);
}

TEST(TestReadSessionReporting, RetriesKeepTheBatchSampleAfterItsHandleCloses) {
  MetaClientImpl::Config config;
  config.set_read_session_report_batch_size(1);
  config.retry_default().set_retry_init_wait(1_ms);
  config.retry_default().set_retry_max_wait(1_ms);
  ReportState state;
  state.errors = {MetaCode::kReadSessionNotReady, StatusCode::kOK, StatusCode::kOK};
  auto client = makeClient(config, ClientId::random(), state);
  fuse::ReadSessionRegistry registry;
  auto first = registry.pin(InodeId(1));
  auto second = registry.pin(InodeId(2));
  const auto initialTime = UtcTime::fromSeconds(1000);
  auto sampleTime = initialTime;
  size_t samples = 0;
  state.onReport = [&] {
    if (state.requests.size() == 1) {
      first = {};
      sampleTime = sampleTime + 1_s;
    }
  };
  ASSERT_OK(folly::coro::blockingWait(client->reportReadSessions({InodeId(1), InodeId(2)}, [&](auto &batch) {
    ++samples;
    registry.resample(batch);
    return sampleTime;
  })));
  EXPECT_EQ(samples, 2);
  ASSERT_EQ(state.requests.size(), 3);
  for (size_t i = 0; i < 2; ++i) {
    EXPECT_EQ(state.requests[i].inodes, (std::vector{InodeId(1)}));
    EXPECT_EQ(state.requests[i].observedAt, initialTime);
  }
  EXPECT_EQ(state.requests[2].inodes, (std::vector{InodeId(2)}));
  EXPECT_EQ(state.requests[2].observedAt, initialTime + 1_s);
}

TEST(TestReadSessionReporting, RetryKeepsOriginalSampleAndDoesNotReplaySuccessfulBatches) {
  MetaClientImpl::Config config;
  config.set_read_session_report_batch_size(1);
  config.retry_default().set_retry_init_wait(1_ms);
  config.retry_default().set_retry_max_wait(1_ms);
  ReportState state;
  state.errors = {StatusCode::kOK, MetaCode::kReadSessionNotReady, RPCCode::kTimeout, StatusCode::kOK};
  auto client = makeClient(config, ClientId::random(), state);
  const auto observedAt = UtcTime::now() - 2_s;
  ASSERT_OK(folly::coro::blockingWait(client->reportReadSessions({InodeId(42), InodeId(43)}, observedAt)));
  ASSERT_EQ(state.requests.size(), 4);
  EXPECT_EQ(state.requests[0].inodes, std::vector{InodeId(42)});
  for (size_t i = 1; i < state.requests.size(); ++i) {
    EXPECT_EQ(state.requests[i].inodes, std::vector{InodeId(43)});
    EXPECT_EQ(state.requests[i].observedAt, observedAt);
  }
}

TEST(TestReadSessionReporting, FailedBatchDoesNotSkipRemainingInodesAndReturnsFirstError) {
  MetaClientImpl::Config config;
  config.set_read_session_report_batch_size(1);
  ReportState state;
  state.errors = {StatusCode::kNotSupported};
  auto client = makeClient(config, ClientId::random(), state);
  const auto observedAt = UtcTime::now();
  ASSERT_ERROR(folly::coro::blockingWait(client->reportReadSessions({InodeId(42), InodeId(43)}, observedAt)),
               StatusCode::kNotSupported);
  ASSERT_EQ(state.requests.size(), 2);
  EXPECT_EQ(state.requests[0].inodes, std::vector{InodeId(42)});
  EXPECT_EQ(state.requests[1].inodes, std::vector{InodeId(43)});
  ASSERT_OK(folly::coro::blockingWait(client->reportReadSessions({}, observedAt)));
  ASSERT_ERROR(folly::coro::blockingWait(client->reportReadSessions({InodeId(42), InodeId::metaJson()}, observedAt)),
               StatusCode::kInvalidArg);
  EXPECT_EQ(state.requests.size(), 2);
}

TEST(TestReadSessionReporting, CancellationDrainsCurrentBatchAndStopsBeforeTheNext) {
  MetaClientImpl::Config config;
  config.set_read_session_report_batch_size(1);
  ReportState state;
  CancellationSource cancellation;
  state.onReport = [&] { cancellation.requestCancellation(); };
  auto client = makeClient(config, ClientId::random(), state);
  size_t samples = 0;
  auto sampler = [&](auto &) {
    ++samples;
    return UtcTime::now();
  };
  ASSERT_ERROR(
      folly::coro::blockingWait(co_withCancellation(cancellation.getToken(),
                                                    client->reportReadSessions({InodeId(42), InodeId(43)}, sampler))),
      MetaCode::kRequestCanceled);
  ASSERT_EQ(state.requests.size(), 1);
  EXPECT_EQ(samples, 1);
  EXPECT_FALSE(state.cancellationRequested);
  ASSERT_ERROR(folly::coro::blockingWait(
                   co_withCancellation(cancellation.getToken(), client->reportReadSessions({InodeId(44)}, sampler))),
               MetaCode::kRequestCanceled);
  EXPECT_EQ(state.requests.size(), 1);
  EXPECT_EQ(samples, 1);
}

TEST(TestReadSessionReporting, AllDestinationsUnreadyReturnsAfterRetryBudget) {
  MetaClientImpl::Config config;
  config.retry_default().set_retry_init_wait(1_ms);
  config.retry_default().set_retry_max_wait(1_ms);
  config.retry_read_sessions().set_retry_total_time(5_ms);
  ReportState state;
  state.onReport = [&] { state.errors.push_back(MetaCode::kReadSessionNotReady); };
  auto client = makeClient(config, ClientId::random(), state);
  const auto observedAt = UtcTime::now();
  // With one node, every destination becomes unready. Selection must allow another
  // attempt, but the retry budget must still terminate a persistently unready report.
  ASSERT_ERROR(folly::coro::blockingWait(client->reportReadSessions({InodeId(42)}, observedAt)),
               MetaCode::kReadSessionNotReady);
  ASSERT_FALSE(state.requests.empty());
  for (const auto &request : state.requests) EXPECT_EQ(request.observedAt, observedAt);
}

TEST(TestReadSessionReporting, OnlyTransportFailureChangesOrdinaryMetadataRouting) {
  struct State {
    std::mutex mutex;
    status_code_t error = StatusCode::kOK;
    std::vector<flat::NodeId> reports;
    std::vector<flat::NodeId> syncs;
  } state;
  struct Service : meta::MockMetaService {
    Service(flat::NodeId node, State &state)
        : node(node),
          state(state) {}

    CoTryTask<ReportReadSessionsRsp> reportReadSessions(serde::CallContext &, const ReportReadSessionsReq &) override {
      std::lock_guard lock(state.mutex);
      state.reports.push_back(node);
      if (state.reports.size() == 1 ||
          (state.error == MetaCode::kReadSessionNotReady && node == state.reports.front())) {
        co_return makeError(state.error);
      }
      co_return ReportReadSessionsRsp{};
    }
    CoTryTask<meta::SyncRsp> sync(serde::CallContext &, const meta::SyncReq &) override {
      std::lock_guard lock(state.mutex);
      state.syncs.push_back(node);
      co_return meta::SyncRsp{meta::Inode{}};
    }

    flat::NodeId node;
    State &state;
  };

  auto mgmtd = tests::FakeMgmtdClient::create({}, 3, 0);
  std::vector<flat::NodeId> nodes;
  robin_hood::unordered_map<net::Address, serde::ClientMockContext> contexts;
  for (const auto &[id, node] : mgmtd->getRoutingInfo()->raw()->nodes) {
    nodes.push_back(id);
    for (auto address : node.extractAddresses("MetaSerde")) {
      contexts.emplace(address, serde::ClientMockContext::create(std::make_unique<Service>(id, state)));
    }
  }
  for (auto error : {StatusCode::kNotSupported,
                     RPCCode::kInvalidMethodID,
                     MetaCode::kOperationTimeout,
                     MetaCode::kBusy,
                     MetaCode::kReadSessionNotReady,
                     RPCCode::kTimeout}) {
    {
      std::lock_guard lock(state.mutex);
      state.error = error;
      state.reports.clear();
      state.syncs.clear();
    }
    MetaClientImpl::Config config;
    config.retry_default().set_retry_init_wait(1_ms);
    config.retry_default().set_retry_max_wait(1_ms);
    MetaClientImpl client(ClientId::random(),
                          config,
                          std::make_unique<MetaClientImpl::StubFactory>(contexts),
                          mgmtd,
                          nullptr,
                          false);
    const auto result = folly::coro::blockingWait(client.reportReadSessions({InodeId(42)}, UtcTime::now()));
    const bool unsupported = error == StatusCode::kNotSupported || error == RPCCode::kInvalidMethodID;
    if (unsupported) {
      ASSERT_ERROR(result, StatusCode::kNotSupported);
    } else {
      ASSERT_OK(result);
    }
    flat::NodeId selected;
    {
      std::lock_guard lock(state.mutex);
      ASSERT_EQ(state.reports.size(), unsupported ? 1 : 2);
      selected = state.reports.front();
      if (error == RPCCode::kTimeout || error == MetaCode::kReadSessionNotReady) {
        EXPECT_NE(state.reports.back(), selected);
      } else {
        EXPECT_EQ(state.reports.back(), selected);
      }
    }
    InodeId inode(1);
    while (meta::Weight::select(nodes, inode) != selected && inode.u64() < 10000) inode = InodeId(inode.u64() + 1);
    ASSERT_EQ(meta::Weight::select(nodes, inode), selected);
    ASSERT_OK(folly::coro::blockingWait(client.sync({}, inode, false, false, std::nullopt)));
    {
      std::lock_guard lock(state.mutex);
      ASSERT_EQ(state.syncs.size(), 1);
      if (error == RPCCode::kTimeout) {
        EXPECT_NE(state.syncs.front(), selected);
      } else {
        EXPECT_EQ(state.syncs.front(), selected);
      }
      state.error = StatusCode::kOK;
    }
    if (error == MetaCode::kReadSessionNotReady) {
      ASSERT_OK(folly::coro::blockingWait(client.reportReadSessions({InodeId(43)}, UtcTime::now())));
      std::lock_guard lock(state.mutex);
      ASSERT_EQ(state.reports.size(), 3);
      EXPECT_EQ(state.reports.back(), selected);
    }
  }
}

}  // namespace hf3fs::test
