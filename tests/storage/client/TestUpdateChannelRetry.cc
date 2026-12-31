#include <memory>
#include <vector>

#include "client/storage/StorageClientHelper.h"
#include "client/storage/StorageClientImpl.h"
#include "tests/GtestHelpers.h"
#include "tests/lib/UnitTestFabric.h"

namespace hf3fs::storage::client {
namespace {

// The storage service recognizes a retried update by its channel. A batch that cannot get ids for its new
// operations must not take the channel away from the operation it retries.
TEST(TestUpdateChannelRetry, RetriedOpKeepsChannelWhenChannelsRunOut) {
  StorageClient::Config config;
  test::FakeMgmtdClient mgmtd(std::make_shared<flat::RoutingInfo>());
  StorageClientImpl client(ClientId::random(), config, *mgmtd.asCommon());
  auto write = [&](uint32_t index) {
    return client.createWriteIO(ChainId(1), ChunkId(1, index), 0, 0, 4096, nullptr, nullptr);
  };
  auto retried = write(1), other = write(2), added = write(3);

  UpdateChannelAllocator allocator(2);
  ASSERT_TRUE(allocateChannelsForOps<WriteIO>(allocator, {&retried}, false));
  ASSERT_TRUE(allocateChannelsForOps<WriteIO>(allocator, {&other}, false));
  const auto channel = retried.routingTarget.channel;

  // No id is left for the added operation.
  ASSERT_FALSE(allocateChannelsForOps<WriteIO>(allocator, {&retried, &added}, false));
  EXPECT_EQ(retried.routingTarget.channel.id, channel.id);
  EXPECT_EQ(retried.routingTarget.channel.seqnum, channel.seqnum);
  EXPECT_FALSE(added.allocatedChannel());

  // The next attempt finds a free id and still sends the retried operation with its first channel.
  releaseChannelsForOp(allocator, &other);
  ASSERT_TRUE(allocateChannelsForOps<WriteIO>(allocator, {&retried, &added}, false));
  EXPECT_EQ(retried.routingTarget.channel.id, channel.id);
  EXPECT_EQ(retried.routingTarget.channel.seqnum, channel.seqnum);
  EXPECT_TRUE(added.allocatedChannel());

  releaseChannelsForOps<WriteIO>(allocator, {&retried, &added});
}

}  // namespace
}  // namespace hf3fs::storage::client
