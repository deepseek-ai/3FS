#include <algorithm>
#include <fmt/core.h>

#include "tests/blob_kv_e2e/BlobKvE2EFixture.h"

namespace hf3fs::testing {

using BlobKvChainTableExpansionTest = BlobKvE2EFixture;

// A Client started before an HDD chain table expansion keeps writing its configured version
// but reads keys that a restarted Client wrote with the new version.
TEST_F(BlobKvChainTableExpansionTest, RunningClientReadsNewerVersion) {
  const std::vector<uint8_t> oldData(4096, 0x11);
  const std::vector<uint8_t> newData(4096, 0x22);
  const std::vector<uint8_t> laterData(4096, 0x33);
  ASSERT_OK(put("expansion-old", oldData));

  // Reversed order gives the new version a different key-to-chain mapping, so a read routed
  // with the configured version instead of the persisted one would hit the wrong chain.
  auto chains = hddChains(flat::ChainTableVersion(1));
  ASSERT_GE(chains.size(), 2u);
  std::reverse(chains.begin(), chains.end());
  auto version = appendHddChainTable(chains);
  ASSERT_OK(version);
  ASSERT_GT(*version, flat::ChainTableVersion(1));

  auto current = bkvConfig_.clone();
  current.set_chunk_chain_table_version(*version);
  auto writer = startClient(current, bkvClientConfig_);
  ASSERT_OK(writer);

  blob_kv::PutReq putReq{.key = "expansion-new", .data = newData.data(), .size = newData.size()};
  auto puts = folly::coro::blockingWait((*writer)->batchPut(table_, {&putReq, 1}, true, std::nullopt));
  ASSERT_EQ(puts.size(), 1u);
  ASSERT_OK(puts[0]);

  auto readNew = get("expansion-new");
  ASSERT_OK(readNew);
  ASSERT_TRUE(readNew->has_value());
  EXPECT_EQ((**readNew).data, newData);
  EXPECT_EQ((**readNew).meta.chunkChainTableVersion, version->toUnderType());

  auto readOld = get("expansion-old");
  ASSERT_OK(readOld);
  ASSERT_TRUE(readOld->has_value());
  EXPECT_EQ((**readOld).data, oldData);
  EXPECT_EQ((**readOld).meta.chunkChainTableVersion, 1u);

  // The running Client still writes its configured version, readable by the restarted one.
  ASSERT_OK(put("expansion-later", laterData));
  blob_kv::GetReq getReq{.key = "expansion-later"};
  auto gets = folly::coro::blockingWait((*writer)->batchGet(table_, {&getReq, 1}, false, std::nullopt));
  ASSERT_EQ(gets.size(), 1u);
  ASSERT_OK(gets[0]);
  ASSERT_TRUE(gets[0]->has_value());
  EXPECT_EQ((*gets[0])->data, laterData);
  EXPECT_EQ((*gets[0])->meta.chunkChainTableVersion, 1u);

  // A cleaner started on a single-chain version before a later expansion refreshes HDD routing and wipes all versions.
  auto singleChainVersion = appendHddChainTable({chains.front()});
  ASSERT_OK(singleChainVersion);
  auto singleCfg = bkvConfig_.clone();
  singleCfg.set_chunk_chain_table_version(*singleChainVersion);
  auto cleaner = startClient(singleCfg, bkvClientConfig_);
  ASSERT_OK(cleaner);
  ASSERT_EQ((*cleaner)->chunkStore().chains().size(), 1u);

  auto laterExpandedVersion = appendHddChainTable(chains);
  ASSERT_OK(laterExpandedVersion);
  auto laterCfg = bkvConfig_.clone();
  laterCfg.set_chunk_chain_table_version(*laterExpandedVersion);
  auto laterWriter = startClient(laterCfg, bkvClientConfig_);
  ASSERT_OK(laterWriter);
  for (size_t i = 0; i < 16; ++i) {
    blob_kv::PutReq req{.key = fmt::format("multi-chain-{}", i), .data = oldData.data(), .size = oldData.size()};
    auto written = folly::coro::blockingWait((*laterWriter)->batchPut(table_, {&req, 1}, true, std::nullopt));
    ASSERT_OK(written.front());
  }

  blob_kv::TableCleanup progress;
  std::atomic<bool> stop{false};
  const blob_kv::TableScanOptions slice{.pageSize = 4, .chainConcurrency = 2, .pagesPerChain = 2};
  while (true) {
    auto done = folly::coro::blockingWait((*cleaner)->cleanupTable(table_, singleCfg, slice, stop, progress));
    ASSERT_OK(done);
    if (*done) {
      break;
    }
  }
  EXPECT_EQ(progress.hddBlobsRemoved, 19u);
  EXPECT_EQ(progress.remainingHddBlobs + progress.remainingSsdChunks, 0u);
  auto remaining = cleanupTable(table_);
  ASSERT_OK(remaining);
  EXPECT_EQ(remaining->hddBlobsScanned + remaining->ssdMetaChunks + remaining->ssdPendingChunks, 0u);
}

}  // namespace hf3fs::testing
