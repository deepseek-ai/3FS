#include <gtest/gtest.h>
#include <string>
#include <vector>

#include "common/serde/Serde.h"
#include "meta_cache_directory/common/Protocol.h"
#include "meta_cache_directory/common/SerdeService.h"
#include "tests/meta_cache_directory/common/ShardMemory.h"

namespace hf3fs::meta_cache_directory::test {
TEST(MetaCacheDirectoryProtocol, PublicVersionsAndLocked) {
  EXPECT_TRUE(Word::version(kVersionLimit - 1));
  EXPECT_FALSE(Word::version(kVersionLimit));
  EXPECT_FALSE(Word::decode(kVersionLimit));
  EXPECT_FALSE(Word::decode(kLocked - 1));
  auto locked = Word::decode(kLocked);
  ASSERT_TRUE(locked);
  EXPECT_TRUE(locked->isLocked());
  EXPECT_FALSE(Word::decode(0)->isLocked());
}

TEST(MetaCacheDirectoryProtocol, CommitFencesAndIndependentFenceKeys) {
  EXPECT_FALSE(CommitFence{}.validate());
  EXPECT_TRUE(CommitFence::token(0).validate());
  EXPECT_TRUE(CommitFence::token(kFenceTokenCount - 1).validate());
  EXPECT_FALSE(CommitFence::token(kFenceTokenCount).validate());
  EXPECT_FALSE(CommitFence::version(0).validate());
  EXPECT_TRUE(CommitFence::version(kVersionLimit - 1).validate());
  EXPECT_FALSE(CommitFence::version(kVersionLimit).validate());
  auto invalid = CommitFence::token(1);
  invalid.kind = CommitFence::Kind{255};
  EXPECT_FALSE(invalid.validate());
  EXPECT_NE(kControlPrefix, kFencePrefix);
  EXPECT_EQ(ControlKeys::control(0).size(), 5);
  EXPECT_EQ(ControlKeys::fence(0).size(), 8);
  EXPECT_NE(ControlKeys::control(0), ControlKeys::control(1));
  EXPECT_LT(ControlKeys::fence(255), ControlKeys::fence(256));

  for (const auto &fence : {CommitFence::token(99999), CommitFence::version(12345678)}) {
    BeginReq request;
    BeginItem item;
    item.commitFence = fence;
    request.items.push_back(item);
    BeginReq decoded;
    ASSERT_TRUE(serde::deserialize(decoded, serde::serialize(request)));
    ASSERT_EQ(decoded.items.size(), 1);
    EXPECT_EQ(decoded.items.front().commitFence, fence);
  }
}

TEST(MetaCacheDirectoryProtocol, SharedSpaceStableMappingAndDeduplication) {
  std::vector<Dependency> keys{Dependency::point("inode/42"),
                               Dependency::prefix("dentry/42/"),
                               Dependency::point("inode/42")};
  auto buckets = Dependency::buckets(keys);
  EXPECT_EQ(buckets.size(), 2);
  // Independently generated with the vendored SpookyHashV2 implementation.
  // These are wire-format vectors, including short, binary and long hash paths.
  struct Mapping {
    std::string key;
    uint64_t point, prefix;
  };
  const std::vector<Mapping> mappings{
      {"", 1664984423ULL, 256311842ULL},
      {"a", 2607888060ULL, 7611121009ULL},
      {"same", 5945510330ULL, 2878940216ULL},
      {"inode/42", 1077261538ULL, 2264370924ULL},
      {"dentry/42/", 519062916ULL, 4727949251ULL},
      {std::string("a\0b\xff", 4), 3978168135ULL, 5550271882ULL},
      {std::string(256, 'x'), 642565996ULL, 355796937ULL},
  };
  for (const auto &mapping : mappings) {
    SCOPED_TRACE(::testing::PrintToString(mapping.key));
    EXPECT_EQ(Dependency::point(mapping.key).bucket(), mapping.point);
    EXPECT_EQ(Dependency::prefix(mapping.key).bucket(), mapping.prefix);
  }
  EXPECT_NE(Dependency::point("same").bucket(), Dependency::prefix("same").bucket());
  for (auto bucket : buckets) {
    EXPECT_LT(bucket, Layout::bucketCount());
    EXPECT_LT(Layout::shardFor(bucket), Layout::shardCount());
    EXPECT_LT(Layout::localBucket(bucket), Layout::bucketsPerShard());
  }
  EXPECT_EQ(Layout::shardBytes(), 536870912);
}

TEST(MetaCacheDirectoryProtocol, CollidingDependenciesHaveOneHold) {
  // Distinct point dependencies that share a bucket under the fixed layout.
  std::vector<Dependency> keys{Dependency::point("49930"), Dependency::point("149812")};
  EXPECT_EQ(keys[0].bucket(), 8019618339ULL);
  EXPECT_EQ(keys[1].bucket(), 8019618339ULL);
  auto buckets = Dependency::buckets(keys);
  ASSERT_EQ(buckets.size(), 1);
  EXPECT_EQ(buckets.front(), 8019618339ULL);
}

struct LegacyShardDescriptor {
  SERDE_STRUCT_FIELD(formatVersion, kFormatVersion);
  SERDE_STRUCT_FIELD(instanceId, Uuid::zero());
  SERDE_STRUCT_FIELD(shard, uint32_t(0));
  SERDE_STRUCT_FIELD(addresses, std::vector<net::Address>{});
  SERDE_STRUCT_FIELD(memory, net::RDMARemoteBuf{});
};

TEST(MetaCacheDirectoryProtocol, CommitValueCacheCapabilityDefaultsOffForOldDescriptors) {
  EXPECT_FALSE(ShardDescriptor{}.commitValueCache);
  const auto current = fakeDescriptor();
  ASSERT_TRUE(current.commitValueCache);
  LegacyShardDescriptor legacy;
  legacy.formatVersion = current.formatVersion;
  legacy.instanceId = current.instanceId;
  legacy.shard = current.shard;
  legacy.addresses = current.addresses;
  legacy.memory = current.memory;
  ShardDescriptor decoded;
  ASSERT_TRUE(serde::deserialize(decoded, serde::serialize(legacy)));
  EXPECT_TRUE(decoded.valid());
  EXPECT_FALSE(decoded.commitValueCache);
  ASSERT_TRUE(serde::deserialize(decoded, serde::serialize(current)));
  EXPECT_TRUE(decoded.commitValueCache);
  // Old clients ignore the appended capability and retain snapshot caching.
  LegacyShardDescriptor oldClient;
  ASSERT_TRUE(serde::deserialize(oldClient, serde::serialize(current)));
  EXPECT_TRUE(serde::equals(oldClient, legacy));
}

TEST(MetaCacheDirectoryProtocol, DescriptorRejectsUnreleasedMappingFormat) {
  auto descriptor = fakeDescriptor();
  ASSERT_TRUE(descriptor.valid());
  ASSERT_EQ(descriptor.formatVersion, 1);
  descriptor.formatVersion = 0;
  EXPECT_FALSE(descriptor.valid());
  descriptor.formatVersion = kFormatVersion;
  EXPECT_TRUE(descriptor.valid());
}

}  // namespace hf3fs::meta_cache_directory::test
