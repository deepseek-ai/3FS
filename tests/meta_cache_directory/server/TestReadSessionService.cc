#include <folly/experimental/coro/BlockingWait.h>
#include <gtest/gtest.h>
#include <memory>
#include <vector>

#include "meta_cache_directory/server/MetaCacheDirectoryService.h"
#include "tests/GtestHelpers.h"
#include "tests/meta_cache_directory/common/ReadSessionTestHelpers.h"
#include "tests/meta_cache_directory/common/ShardMemory.h"

namespace hf3fs::meta_cache_directory::test {
namespace {

constexpr uint32_t kShard = 3;

TEST(TestReadSessionService, OnlyReadSessionRpcsUseTheDedicatedPool) {
  using Serde = MetaCacheDirectorySerde<>;
  using server::MetaCacheDirectoryService;
  EXPECT_TRUE(MetaCacheDirectoryService::usesReadSessionPool(Serde::kServiceID, Serde::reportReadSessionsMethodId));
  EXPECT_TRUE(MetaCacheDirectoryService::usesReadSessionPool(Serde::kServiceID, Serde::queryReadSessionsMethodId));
  // The write path and liveness probes stay on the processor threads.
  for (auto method : {Serde::beginMethodId, Serde::finishMethodId, Serde::probeBatchMethodId}) {
    EXPECT_FALSE(MetaCacheDirectoryService::usesReadSessionPool(Serde::kServiceID, method)) << method;
  }
  EXPECT_FALSE(
      MetaCacheDirectoryService::usesReadSessionPool(Serde::kServiceID + 1, Serde::reportReadSessionsMethodId));
}

TEST(TestReadSessionService, ItemsFailIndependently) {
  ShardMemory memory(kShard);
  const std::vector<uint32_t> served{kShard};
  auto shard = std::make_shared<server::DirectoryShard>(memory.descriptorsFor(served), memory.words(), 1000000, 64);
  server::MetaCacheDirectoryService::ShardMap shards;
  shards.emplace(kShard, shard);
  server::MetaCacheDirectoryService service(std::move(shards),
                                            nullptr,
                                            std::make_shared<server::ReadSessionStore>(served, 6_min));
  serde::MessagePacket<> packet;
  serde::CallContext::ServiceWrapper wrapper;
  serde::CallContext ctx(packet, nullptr, wrapper);

  const auto ids = readSessionIdsOf(kShard, 2);
  auto item = [&](std::vector<uint64_t> inodes) {
    ReadSessionItem item;
    item.shard = kShard;
    item.instanceId = shard->descriptor(kShard).instanceId;
    item.inodes = std::move(inodes);
    return item;
  };
  auto foreign = item({ids[0]});
  foreign.instanceId = Uuid::random();

  ReportReadSessionsReq report;
  report.items = {foreign, item({ids[0]})};
  auto reported = folly::coro::blockingWait(service.reportReadSessions(ctx, report));
  ASSERT_OK(reported);
  ASSERT_EQ(reported->results.size(), 2);
  ASSERT_ERROR(reported->results[0], StatusCode::kInvalidArg);
  ASSERT_OK(reported->results[1]);

  // The instance has not collected for a full TTL yet.
  QueryReadSessionsReq query;
  query.items = {item(ids)};
  auto queried = folly::coro::blockingWait(service.queryReadSessions(ctx, query));
  ASSERT_OK(queried);
  ASSERT_EQ(queried->results.size(), 1);
  ASSERT_ERROR(queried->results[0], MetaCode::kReadSessionNotReady);

  ASSERT_ERROR(folly::coro::blockingWait(service.reportReadSessions(ctx, ReportReadSessionsReq{})),
               StatusCode::kInvalidArg);
}

}  // namespace
}  // namespace hf3fs::meta_cache_directory::test
