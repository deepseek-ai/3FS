#include <array>
#include <gtest/gtest.h>

#include "client/kvcache/KvCachePrefixIndex.h"
#include "gc_worker/protocol/EventLog.h"

namespace hf3fs::gc_worker::server {
namespace {

using Index = kvcache::KvCachePrefixIndex;
using Block = Index::Block;

Block block(const std::string &key, const std::string &etag, const std::string &table = "kv") {
  return {kvcache::blobKeyToChunkId(kvcache::makePhysicalKey(table, key)), storage::ETag(etag)};
}

Index::ReadResult hit(const Block &block) {
  kvcache::KvBlobReadRsp rsp;
  rsp.meta.etag = block.etag;
  rsp.meta.length = rsp.dataLength = 128;
  return std::optional{std::move(rsp)};
}

TEST(GcPrefixIndex, SharedAncestorCutsAllBranchesAndRejectsOldGenerations) {
  Index index;
  const auto a = block("A", "a"), b = block("AB", "b"), c = block("ABC", "c"), d = block("ABD", "d");
  const auto x = block("AX", "x");
  const std::array left{a.id, b.id, c.id}, right{a.id, b.id, d.id};
  const std::array sibling{a.id, x.id};
  EXPECT_FALSE(index.publish(c, &b));
  ASSERT_TRUE(index.publish(a));
  ASSERT_TRUE(index.publish(b, &a));
  ASSERT_TRUE(index.publish(c, &b));
  ASSERT_TRUE(index.publish(d, &b));
  ASSERT_TRUE(index.publish(x, &a));
  EXPECT_EQ(index.match(left), 3u);
  EXPECT_EQ(index.match(right), 3u);
  const std::array spliced{a, x, c};
  const std::array reads{hit(a), hit(x), hit(c)};
  EXPECT_EQ(index.confirm(spliced, reads), 2u);
  EXPECT_EQ(index.confirm(std::span(spliced).subspan(1), std::span(reads).subspan(1)), 0u);
  EXPECT_EQ(index.plan(std::array{a.id, x.id, c.id}).size(), 2u);

  const GcWorkerEventTrace event{.blobId = b.id, .numDeleted = 1, .etag = b.etag.inner};
  EXPECT_FALSE(index.invalidate(block("AB", "b", "other").id, event.etag));
  EXPECT_FALSE(index.invalidate(event.blobId, {}));
  EXPECT_TRUE(index.invalidate(event.blobId, event.etag));
  EXPECT_EQ(index.match(left), 1u);
  EXPECT_EQ(index.match(right), 1u);
  EXPECT_EQ(index.match(sibling), 2u);

  const auto replacement = block("AB", "new");
  ASSERT_TRUE(index.publish(replacement, &a));
  EXPECT_FALSE(index.publish(c, &b));
  EXPECT_FALSE(index.invalidate(event.blobId, event.etag));
  EXPECT_EQ(index.match(left), 2u);
  EXPECT_EQ(index.match(right), 2u);
  ASSERT_TRUE(index.publish(c, &replacement));
  EXPECT_EQ(index.match(left), 3u);
  EXPECT_EQ(index.match(right), 2u);
}

TEST(GcPrefixIndex, ReadRepairsLostEvictionWithoutRemovingAReplacement) {
  Index index;
  const auto a = block("A", "1"), b = block("AB", "2"), c = block("ABC", "3");
  const std::array path{a.id, b.id, c.id};
  ASSERT_TRUE(index.publish(a));
  ASSERT_TRUE(index.publish(b, &a));
  ASSERT_TRUE(index.publish(c, &b));
  const auto plan = index.plan(path);
  ASSERT_EQ(plan.size(), 3u);
  std::array reads{hit(a), hit(b), hit(c)};
  EXPECT_EQ(index.confirm(plan, reads), 3u);

  reads[1] = makeError(StorageClientCode::kServerError, "transient");
  EXPECT_EQ(index.confirm(plan, reads), 1u);
  EXPECT_EQ(index.match(path), 3u);
  reads[1] = hit(b);
  (*reads[1])->dataLength = 127;
  EXPECT_EQ(index.confirm(plan, reads), 1u);
  EXPECT_EQ(index.match(path), 3u);

  reads[1] = std::optional<kvcache::KvBlobReadRsp>{};
  EXPECT_EQ(index.confirm(plan, reads), 1u);
  EXPECT_EQ(index.match(path), 1u);
  const auto replacement = block("AB", "4");
  ASSERT_TRUE(index.publish(replacement, &a));
  EXPECT_EQ(index.confirm(plan, reads), 1u);
  EXPECT_EQ(index.match(path), 2u);

  reads[1] = hit(block("AB", "5"));
  EXPECT_EQ(index.confirm(index.plan(path), reads), 1u);
  EXPECT_EQ(index.match(path), 1u);
}

TEST(GcPrefixIndex, EveryBoundaryMatchesLinearScan) {
  Index index;
  std::vector<Block> chain;
  std::vector<storage::ChunkId> path;
  for (size_t i = 0; i < 1024; ++i) {
    chain.push_back(block(std::to_string(i), std::to_string(i)));
    path.push_back(chain.back().id);
  }
  EXPECT_EQ(index.match({}), 0u);
  EXPECT_EQ(index.match(path), 0u);
  for (size_t i = 0; i < chain.size(); ++i) {
    ASSERT_TRUE(index.publish(chain[i], i ? &chain[i - 1] : nullptr));
    EXPECT_EQ(index.match(path), i + 1);
  }
  ASSERT_TRUE(index.invalidate(chain.front().id, chain.front().etag));
  EXPECT_EQ(index.match(path), 0u);
  ASSERT_TRUE(index.publish(chain.front()));
  EXPECT_EQ(index.match(path), 1u);
}

}  // namespace
}  // namespace hf3fs::gc_worker::server
