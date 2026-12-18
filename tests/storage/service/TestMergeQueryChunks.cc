#include <algorithm>
#include <array>
#include <fmt/format.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <limits>
#include <vector>

#include "common/monitor/Monitor.h"
#include "fbs/storage/Service.h"
#include "tests/GtestHelpers.h"
#include "tests/common/net/ib/SetupIB.h"
#include "tests/lib/Helper.h"
#include "tests/lib/UnitTestFabric.h"

namespace hf3fs::storage::test {
namespace {

using namespace hf3fs::test;

ChunkId orderedId(std::string_view suffix = {}) {
  std::string id(1, static_cast<char>(0x80));
  id.append(suffix);
  return ChunkId(id);
}

std::vector<monitor::Sample> collectMetrics() {
  std::vector<monitor::Sample> samples;
  monitor::Monitor::getDefaultInstance().getCollector().collectAll(0, samples, false);
  return samples;
}

struct MetricValue {
  int64_t counter{};
  double count{};
  double sum{};
};

MetricValue metricValue(const std::vector<monitor::Sample> &samples,
                        std::string_view name,
                        const monitor::TagSet &tags) {
  MetricValue value;
  for (const auto &sample : samples) {
    if (sample.name != name) continue;
    auto matches = std::all_of(tags.begin(), tags.end(), [&](const auto &tag) {
      auto it = sample.tags.find(tag.first);
      return it != sample.tags.end() && it->second == tag.second;
    });
    // Recorders add host/pod; otherwise match the complete tag set so the
    // request, per-user and transfer counters are never counted together.
    if (!matches || sample.tags.size() != tags.size() + 2) continue;
    if (sample.isNumber()) {
      value.counter += sample.number();
    } else {
      value.count += sample.dist().cnt;
      value.sum += sample.dist().sum;
    }
  }
  return value;
}

TEST(TestMergeQueryChunksProtocol, ReadonlyRequestAndMetadataRoundTrip) {
  constexpr auto &readonly = StorageSerde<>::kReadonlyMethodIds;
  constexpr auto &admin = StorageSerde<>::kAdminMethodIds;
  EXPECT_NE(std::find(readonly.begin(), readonly.end(), 23), readonly.end());
  EXPECT_EQ(std::find(admin.begin(), admin.end(), 23), admin.end());

  MergeQueryChunksReq req;
  req.vChainIds = {{ChainId{3}, ChainVer{7}}, {ChainId{1}, ChainVer{5}}};
  req.chunkIdRange = {orderedId(std::string_view("\0\xff", 2)), orderedId(std::string_view("\xff\0", 2)), 17};
  req.retryCount = 2;
  MergeQueryChunksReq decodedReq;
  ASSERT_OK(serde::deserialize(decodedReq, serde::serialize(req)));
  EXPECT_TRUE(serde::equals(req, decodedReq));

  MergeQueryChunksRsp rsp;
  rsp.chunks.emplace_back();
  auto &chunk = rsp.chunks.back();
  chunk.chainId = req.vChainIds.front().chainId;
  chunk.chunkMeta.chunkId = req.chunkIdRange.begin;
  chunk.chunkMeta.updateVer = ChunkVer{4};
  chunk.chunkMeta.commitVer = ChunkVer{3};
  chunk.chunkMeta.chainVer = ChainVer{7};
  chunk.chunkMeta.etag = std::string("etag\0", 5);
  chunk.chunkMeta.inlineData.assign("data\0\xff", 6);
  chunk.chunkMeta.length = 6;
  chunk.chunkMeta.accessTimestamp = AccessTimestamp{0x123456789abcdef0};
  chunk.chunkMeta.accessCount = 13;
  MergeQueryChunksRsp decodedRsp;
  ASSERT_OK(serde::deserialize(decodedRsp, serde::serialize(rsp)));
  ASSERT_EQ(decodedRsp.chunks.size(), 1);
  EXPECT_EQ(serde::serialize(rsp), serde::serialize(decodedRsp));
}

class TestMergeQueryChunks : public UnitTestFabric, public ::testing::Test {
 protected:
  TestMergeQueryChunks()
      : UnitTestFabric(SystemSetupConfig{}) {
    setupConfig_.set_num_chains(4);
    setupConfig_.set_data_paths({folly::fs::temp_directory_path(), folly::fs::temp_directory_path()});
  }

  void SetUp() override {
    net::test::SetupIB::SetUpTestSuite();
    ASSERT_TRUE(setUpStorageSystem());
  }

  void TearDown() override { tearDownStorageSystem(); }

  std::array<ChainId, 3> sources() const { return {chainIds_[2], chainIds_[0], chainIds_[1]}; }

  ChunkIdRange range(uint32_t limit = 100) const {
    return {orderedId(), ChunkId(std::string(1, static_cast<char>(0x82))), limit};
  }

  MergeQueryChunksReq request(ChunkIdRange queryRange) const {
    MergeQueryChunksReq req;
    for (auto chain : sources()) req.vChainIds.push_back({chain, kInitChainVer()});
    req.chunkIdRange = queryRange;
    return req;
  }

  Result<MergeQueryChunksRsp> queryServer(const MergeQueryChunksReq &req) {
    ServiceRequestContext context{"merge-query-test"};
    auto &op = StorageServerHelper::components(*storageServers_.front()).storageOperator;
    return folly::coro::blockingWait(op.mergeQueryChunks(context, req));
  }

  Result<MergeQueryChunksRsp> queryClient(const ChunkIdRange &queryRange) {
    const auto chains = sources();
    return folly::coro::blockingWait(storageClient_->mergeQueryChunks(chains, queryRange, {}));
  }

  void put(ChainId chain, const ChunkId &id, const ETag &etag) {
    std::vector<uint8_t> data(etag.begin(), etag.end());
    auto buffer = storageClient_->registerIOBuffer(data.data(), data.size());
    ASSERT_OK(buffer);
    auto io = storageClient_->createWriteIO(chain,
                                            id,
                                            0,
                                            data.size(),
                                            setupConfig_.chunk_size(),
                                            data.data(),
                                            &*buffer,
                                            UpdateFlags::InlineChunk,
                                            "",
                                            etag);
    ASSERT_OK(folly::coro::blockingWait(storageClient_->write(io, {})));
    ASSERT_OK(io.result.lengthInfo);
  }

  struct ExpectedChunk {
    ChainId chainId{};
    ChunkId chunkId{};
    ETag etag{};
  };

  std::vector<ExpectedChunk> expectedChunks() const {
    const auto chains = sources();
    return {{chains[0], orderedId(), "first"},
            {chains[0], orderedId("a"), "tie-source-0"},
            {chains[1], orderedId("a"), "tie-source-1"},
            {chains[2], orderedId("a"), "tie-source-2"},
            {chains[1], orderedId(std::string_view("a\0", 2)), "prefix-extension"},
            {chains[2], orderedId("b"), "middle"},
            {chains[1], orderedId(std::string_view("\xff", 1)), "unsigned-byte"},
            {chains[0],
             ChunkId(std::string("\x81"
                                 "b",
                                 2)),
             "next-marker"}};
  }

  void populate() {
    // Insert in reverse result order, including an unselected chain and both excluded boundaries.
    auto expected = expectedChunks();
    for (auto it = expected.rbegin(); it != expected.rend(); ++it) {
      ASSERT_NO_FATAL_FAILURE(put(it->chainId, it->chunkId, it->etag));
    }
    ASSERT_NO_FATAL_FAILURE(put(chainIds_[3], orderedId(), "unselected"));
    ASSERT_NO_FATAL_FAILURE(put(chainIds_[0], ChunkId(std::string("legacy")), "legacy"));
    ASSERT_NO_FATAL_FAILURE(put(chainIds_[1], range().end, "exclusive-end"));
  }

  void expectChunks(const MergeQueryChunksRsp &rsp, std::span<const ExpectedChunk> expected) {
    ASSERT_EQ(rsp.chunks.size(), expected.size());
    for (size_t i = 0; i < expected.size(); ++i) {
      SCOPED_TRACE(i);
      const auto &actual = rsp.chunks[i];
      EXPECT_EQ(actual.chainId, expected[i].chainId);
      EXPECT_EQ(actual.chunkMeta.chunkId, expected[i].chunkId);
      EXPECT_EQ(actual.chunkMeta.etag, expected[i].etag);
      EXPECT_EQ(actual.chunkMeta.length, expected[i].etag.size());
      EXPECT_EQ(std::string(actual.chunkMeta.inlineData), std::string(expected[i].etag));
      EXPECT_EQ(actual.chunkMeta.updateVer, ChunkVer{1});
      EXPECT_EQ(actual.chunkMeta.commitVer, ChunkVer{1});
    }
  }

  void checkClientResults() {
    const auto expected = expectedChunks();
    for (auto limit : {1u, 3u, 4u, 8u, 100u, std::numeric_limits<uint32_t>::max()}) {
      auto result = queryClient(range(limit));
      ASSERT_OK(result);
      ASSERT_NO_FATAL_FAILURE(
          expectChunks(*result, std::span(expected).first(std::min<size_t>(limit, expected.size()))));
    }
    const auto point = orderedId("a");
    auto result = queryClient({point, point.rangeEndForCurrentChunk(), 100});
    ASSERT_OK(result);
    ASSERT_NO_FATAL_FAILURE(expectChunks(*result, std::span(expected).subspan(1, 3)));
  }
};

TEST_F(TestMergeQueryChunks, MergesChainsOnSharedAndDistinctEngines) {
  auto &targets = StorageServerHelper::components(*storageServers_.front()).targetMap;
  const auto chains = sources();
  auto first = targets.getByChainId({chains[0], kInitChainVer()});
  auto second = targets.getByChainId({chains[1], kInitChainVer()});
  auto third = targets.getByChainId({chains[2], kInitChainVer()});
  ASSERT_OK(first);
  ASSERT_OK(second);
  ASSERT_OK(third);
  ASSERT_NE((*first)->diskIndex, (*second)->diskIndex);
  ASSERT_EQ((*second)->diskIndex, (*third)->diskIndex);

  ASSERT_NO_FATAL_FAILURE(populate());
  const auto expected = expectedChunks();
  auto result = queryServer(request(range()));
  ASSERT_OK(result);
  ASSERT_NO_FATAL_FAILURE(expectChunks(*result, expected));
  result = queryServer(request(range(3)));
  ASSERT_OK(result);
  ASSERT_NO_FATAL_FAILURE(expectChunks(*result, std::span(expected).first(3)));
  ASSERT_NO_FATAL_FAILURE(checkClientResults());
  clientConfig_.traffic_control().query().set_max_batch_size(1);
  clientConfig_.traffic_control().query().set_random_shuffle_requests(true);
  ASSERT_NO_FATAL_FAILURE(checkClientResults());
}

TEST_F(TestMergeQueryChunks, ValidatesAllSourcesEvenForEmptyResults) {
  auto req = request(range());
  for (const auto &queryRange :
       {range(0), ChunkIdRange{orderedId("z"), orderedId("a"), 10}, ChunkIdRange{orderedId("a"), orderedId("a"), 10}}) {
    req.chunkIdRange = queryRange;
    auto result = queryServer(req);
    ASSERT_OK(result);
    EXPECT_TRUE(result->chunks.empty());
    result = queryClient(queryRange);
    ASSERT_OK(result);
    EXPECT_TRUE(result->chunks.empty());

    req.vChainIds.back().chainId = ChainId{999999};
    ASSERT_ERROR(queryServer(req), StorageClientCode::kRoutingError);
    req = request(queryRange);
    req.vChainIds.back().chainVer = ChainVer{100};
    ASSERT_ERROR(queryServer(req), StorageClientCode::kRoutingVersionMismatch);
    req = request(queryRange);
  }

  for (const auto &queryRange : {ChunkIdRange{ChunkId{}, orderedId("a"), 0},
                                 ChunkIdRange{orderedId(), ChunkId{}, 0},
                                 ChunkIdRange{ChunkId(std::string("a")), orderedId(), 0},
                                 ChunkIdRange{orderedId(), ChunkId(std::string("z")), 0}}) {
    req = request(queryRange);
    ASSERT_ERROR(queryServer(req), StatusCode::kInvalidArg);
    ASSERT_ERROR(queryClient(queryRange), StorageClientCode::kInvalidArg);
    req.vChainIds.clear();
    ASSERT_ERROR(queryServer(req), StatusCode::kInvalidArg);
  }

  req = request(range(0));
  req.vChainIds.push_back(req.vChainIds.front());
  ASSERT_ERROR(queryServer(req), StatusCode::kInvalidArg);
  const std::array duplicateChains{chainIds_[0], chainIds_[0]};
  ASSERT_ERROR(folly::coro::blockingWait(storageClient_->mergeQueryChunks(duplicateChains, range(0), {})),
               StorageClientCode::kInvalidArg);

  req.vChainIds.clear();
  auto empty = queryServer(req);
  ASSERT_OK(empty);
  EXPECT_TRUE(empty->chunks.empty());

  req = request(range(0));
  auto &targets = StorageServerHelper::components(*storageServers_.front()).targetMap;
  auto target = targets.getByChainId(req.vChainIds.back());
  ASSERT_OK(target);
  ASSERT_OK(targets.offlineTarget((*target)->targetId));
  ASSERT_ERROR(queryServer(req), StorageCode::kTargetOffline);
}

TEST_F(TestMergeQueryChunks, ReportsFetchedChunksAndQueryMetricConventions) {
  ASSERT_NO_FATAL_FAILURE(populate());
  const auto chains = sources();
  const flat::UserInfo user{flat::Uid{12345}, flat::Gid{12345}};
  const monitor::TagSet requestTags{{monitor::TagKey::kInstance, "mergeQueryChunks"}};
  const auto userTags = requestTags.newTagSet(monitor::TagKey::kUid, fmt::to_string(user.uid));
  const auto transferTags = userTags.newTagSet(monitor::TagKey::kTag, "rdmaTx");

  for (auto batchSize : {100u, 1u}) {
    SCOPED_TRACE(batchSize);
    clientConfig_.traffic_control().query().set_max_batch_size(batchSize);
    for (auto limit : {0u, 1u}) {
      SCOPED_TRACE(limit);
      collectMetrics();
      auto response = folly::coro::blockingWait(storageClient_->mergeQueryChunks(chains, range(limit), user));
      ASSERT_OK(response);
      ASSERT_EQ(response->chunks.size(), limit);
      const auto samples = collectMetrics();
      // A split request fetches one record per chain even though the final
      // global limit returns only one. Account for the work actually done.
      const auto fetched = limit == 0 ? 0 : (batchSize == 1 ? chains.size() : 1);
      EXPECT_EQ(metricValue(samples, "storage_client.num_processed_chunks", requestTags).counter, fetched);
      EXPECT_EQ(metricValue(samples, "storage_client.num_processed_chunks_per_user", userTags).counter, fetched);
      EXPECT_EQ(metricValue(samples, "storage_client.num_completed_ops", transferTags).counter, chains.size());
      EXPECT_EQ(metricValue(samples, "storage_client.bytes_per_operation", transferTags).count, chains.size());
      EXPECT_EQ(metricValue(samples, "storage_client.bytes_per_operation", transferTags).sum, 0);
      EXPECT_EQ(metricValue(samples, "storage_client.bytes_per_request", transferTags).count,
                batchSize == 1 ? chains.size() : 1);
      EXPECT_EQ(metricValue(samples, "storage_client.bytes_per_request", transferTags).sum, 0);
      // ListChunksOp reports metadata entries, not chunk payload bytes. Keep
      // the same zero-byte/no-bandwidth convention as ordinary listChunks.
      EXPECT_EQ(metricValue(samples, "storage_client.data_payload_bytes", requestTags).counter, 0);
      EXPECT_EQ(metricValue(samples, "storage_client.data_payload_bytes_per_user", userTags).counter, 0);
      EXPECT_EQ(metricValue(samples, "storage_client.request_bw", requestTags).count, 0);
      EXPECT_EQ(metricValue(samples, "storage_client.user_call_bw", requestTags).count, 0);
    }
  }
}

TEST_F(TestMergeQueryChunks, ClientFaultInjectionNeverCountsSuccessfulResults) {
#ifdef NDEBUG
  GTEST_SKIP() << "Client fault injection is disabled in release builds";
#else
  const std::array chains{sources().front()};
  ASSERT_NO_FATAL_FAILURE(put(chains.front(), orderedId("a"), "payload"));
  const flat::UserInfo user{flat::Uid{12346}, flat::Gid{12346}};
  ASSERT_OK(folly::coro::blockingWait(storageClient_->mergeQueryChunks(chains, range(1), user)));
  const monitor::TagSet requestTags{{monitor::TagKey::kInstance, "mergeQueryChunks"}};
  const auto userTags = requestTags.newTagSet(monitor::TagKey::kUid, fmt::to_string(user.uid));
  const auto transferTags = userTags.newTagSet(monitor::TagKey::kTag, "rdmaTx");
  client::ReadOptions options;
  options.debug().set_inject_random_client_error(true);
  options.debug().set_max_num_of_injection_points(2);
  options.retry().set_init_wait_time(200_ms);
  options.retry().set_max_wait_time(200_ms);
  options.retry().set_max_retry_time(200_ms);

  collectMetrics();
  constexpr size_t calls = 16;
  for (size_t i = 0; i < calls; ++i) {
    SCOPED_TRACE(i);
    auto result = folly::coro::blockingWait(storageClient_->mergeQueryChunks(chains, range(1), user, options));
    // A one-chain query has two client failure points: before transport and
    // after the reply. Either choice must fail, without relying on which
    // random choice was made or publishing the successfully received metadata.
    ASSERT_FALSE(result.hasValue());
    EXPECT_TRUE(result.error().code() == StorageClientCode::kCommError ||
                result.error().code() == StorageClientCode::kRemoteIOError)
        << result.error().describe();
  }
  const auto samples = collectMetrics();
  EXPECT_EQ(metricValue(samples, "storage_client.num_processed_chunks", requestTags).counter, 0);
  EXPECT_EQ(metricValue(samples, "storage_client.num_processed_chunks_per_user", userTags).counter, 0);
  EXPECT_EQ(metricValue(samples, "storage_client.num_completed_ops", transferTags).counter, 0);
  EXPECT_EQ(metricValue(samples, "storage_client.bytes_per_operation", transferTags).count, 0);
  EXPECT_EQ(metricValue(samples, "storage_client.bytes_per_request", transferTags).count, 0);
  EXPECT_EQ(metricValue(samples, "storage_client.data_payload_bytes", requestTags).counter, 0);
  EXPECT_EQ(metricValue(samples, "storage_client.request_bw", requestTags).count, 0);
  int64_t failed = 0;
  for (auto code : {StorageClientCode::kCommError, StorageClientCode::kRemoteIOError}) {
    const auto tags = requestTags.newTagSet(monitor::TagKey::kStatusCode, StatusCode::toString(code));
    failed += metricValue(samples, "storage_client.num_failed_ops", tags).counter;
  }
  EXPECT_EQ(failed, calls);

  // A later successful call on the same client must not retain failed rows or
  // double-count their metadata when the injection is disabled.
  auto recovered = folly::coro::blockingWait(storageClient_->mergeQueryChunks(chains, range(1), user));
  ASSERT_OK(recovered);
  ASSERT_EQ(recovered->chunks.size(), 1);
  const auto recoverySamples = collectMetrics();
  EXPECT_EQ(metricValue(recoverySamples, "storage_client.num_processed_chunks", requestTags).counter, 1);
  EXPECT_EQ(metricValue(recoverySamples, "storage_client.num_completed_ops", transferTags).counter, 1);
#endif
}

class TestMergeQueryChunksAcrossNodes : public TestMergeQueryChunks {
 protected:
  TestMergeQueryChunksAcrossNodes() { setupConfig_.set_num_storage_nodes(2); }
};

TEST_F(TestMergeQueryChunksAcrossNodes, AppliesGlobalLimitAndInputChainTieOrder) {
  ASSERT_EQ(storageServers_.size(), 2);
  ASSERT_NO_FATAL_FAILURE(populate());
  ASSERT_NO_FATAL_FAILURE(checkClientResults());
  clientConfig_.traffic_control().query().set_max_batch_size(1);
  clientConfig_.traffic_control().query().set_random_shuffle_requests(true);
  ASSERT_NO_FATAL_FAILURE(checkClientResults());
}

}  // namespace
}  // namespace hf3fs::storage::test
