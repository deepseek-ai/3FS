#include <folly/logging/xlog.h>
#include <gtest/gtest.h>
#include <set>

#include "client/storage/blob/Blob.h"
#include "client/storage/blob/StorageClientBlobImpl.h"
#include "common/serde/Serde.h"
#include "ec_worker/background/ResyncCoordinator.h"
#include "fbs/mgmtd/MgmtdTypes.h"
#include "fbs/storage/Common.h"
#include "tests/lib/Cluster.h"

namespace hf3fs::testing {

using namespace ec_worker::server;

TEST(TestErasureCoding, Convert) {
  ClusterConfig cfg;
  cfg.set_num_storage_servers(1);
  cfg.set_num_disks_per_server(1);
  cfg.set_enable_ec(true);
  Cluster cluster(cfg);
  ASSERT_OK(cluster.start());

  ASSERT_TRUE(cluster.waitStorageNodeStatus(cluster.nodeIds()));
  ASSERT_OK(cluster.createTargetsAndChainTable(flat::ChainTableId(1), 1, 1));
  ASSERT_OK(cluster.createTargetsAndChainTable(flat::ChainTableId(2), 20, 1));
  ASSERT_TRUE(cluster.waitStorageTargetStatus(cluster.targetIds()));
  ASSERT_OK(cluster.createCrEcMapping(flat::ChainTableId(1), flat::ChainTableId(2), 1, 16, 4));

  auto client = cluster.createFsClient();
  auto storage_client =
      std::dynamic_pointer_cast<storage::client::blob::StorageClientBlobImpl>(client->storage_client());
  uint64_t numChunks = 3072;

  for (const auto &chainId : cluster.chainIds(flat::ChainTableId(1))) {
    for (uint64_t chunkIdx = 1; chunkIdx <= numChunks; chunkIdx++) {
      std::vector<uint8_t> chunkData(4_KB, (uint8_t)chunkIdx);
      auto regRes = storage_client->registerIOBuffer(&chunkData[0], chunkData.size());
      auto ioBuffer = std::move(*regRes);
      auto chunkId = storage::ChunkId(chunkIdx, chunkIdx);
      auto writeIO = storage_client->createWriteIO(chainId,
                                                   chunkId,
                                                   0 /*offset*/,
                                                   chunkData.size() /*length*/,
                                                   128_KB /*chunkSize*/,
                                                   &chunkData[0],
                                                   &ioBuffer);
      folly::coro::blockingWait(storage_client->write(writeIO, {}, {}));
      ASSERT_EQ(chunkData.size(), *writeIO.result.lengthInfo);
    }
  }

  XLOGF(ERR, "test write finished");

  auto startTime = RelativeTime::now();
  auto convertFinishedCount = 0;
  for (const auto &chainId : cluster.chainIds(flat::ChainTableId(1))) {
    while (startTime + 120_s > RelativeTime::now()) {
      auto range = storage::client::blob::blobIdRange();
      auto listChunksOp = storage_client->createListChunksOp(chainId, range.first, range.second, numChunks);
      auto listChunksOps = std::span<storage::client::ListChunksOp>(&listChunksOp, 1);
      ASSERT_OK(folly::coro::blockingWait(storage_client->listRawChunks(listChunksOps, {})));
      ASSERT_OK(listChunksOp.result.statusCode);
      if (listChunksOp.result.chunkMetaVec.empty()) {
        ++convertFinishedCount;
        break;
      }
      std::this_thread::sleep_for(1_s);
    }
  }
  ASSERT_EQ(convertFinishedCount, cluster.chainIds(flat::ChainTableId(1)).size());

  XLOGF(ERR, "test check data chunk count");

  for (const auto &chainId : cluster.chainIds(flat::ChainTableId(1))) {
    auto range = storage::client::blob::blobIdRange();
    auto listECBlobOp = storage_client->createListECBlobs(chainId, range.first, range.second, numChunks);
    auto listECBlobOps = std::span<storage::client::blob::ListECBlobs>(&listECBlobOp, 1);
    ASSERT_OK(folly::coro::blockingWait(storage_client->listECBlobs(listECBlobOps, {})));
    ASSERT_OK(listECBlobOp.result);
    ASSERT_EQ(listECBlobOp.result->blobs.size(), numChunks);
  }

  XLOGF(ERR, "test check blob chunk count");

  storage::OfflineTargetReq req;
  req.force = true;

  req.targetId = storage::TargetId(200000002);
  ASSERT_OK(folly::coro::blockingWait(storage_client->offlineTarget(flat::NodeId(100), req)));
  req.targetId = storage::TargetId(200000003);
  ASSERT_OK(folly::coro::blockingWait(storage_client->offlineTarget(flat::NodeId(100), req)));
  req.targetId = storage::TargetId(200000004);
  ASSERT_OK(folly::coro::blockingWait(storage_client->offlineTarget(flat::NodeId(100), req)));
  req.targetId = storage::TargetId(200000005);
  ASSERT_OK(folly::coro::blockingWait(storage_client->offlineTarget(flat::NodeId(100), req)));
  // req.targetId = storage::TargetId(200000006);
  // ASSERT_OK(folly::coro::blockingWait(storage_client->offlineTarget(flat::NodeId(100), req)));

  XLOGF(ERR, "test offline targets");

  for (const auto &chainId : cluster.chainIds(flat::ChainTableId(1))) {
    for (uint64_t chunkIdx = 1; chunkIdx <= numChunks; chunkIdx++) {
      std::vector<uint8_t> chunkData(4_KB, 0);
      auto regRes = storage_client->registerIOBuffer(&chunkData[0], chunkData.size());
      auto ioBuffer = std::move(*regRes);
      auto chunkId = storage::ChunkId(chunkIdx, chunkIdx);
      auto readIO = storage_client->createReadIO(chainId,
                                                 chunkId,
                                                 0 /*offset*/,
                                                 chunkData.size() /*length*/,
                                                 &chunkData[0],
                                                 &ioBuffer);
      folly::coro::blockingWait(storage_client->read(readIO, {}, {}));
      ASSERT_OK(readIO.result.lengthInfo);
      ASSERT_EQ(chunkData.size(), *readIO.result.lengthInfo);
      for (uint64_t i = 0; i < 4_KB; i++) {
        ASSERT_EQ(chunkData[i], (uint8_t)chunkIdx);
      }
    }
  }

  XLOGF(ERR, "test read chunks");

  client->stop();
}

#ifndef NDEBUG

TEST(TestErasureCoding, Resync) {
  ClusterConfig cfg;
  cfg.set_num_storage_servers(3);
  cfg.set_num_disks_per_server(1);
  cfg.set_enable_ec(true);
  Cluster cluster(cfg);
  ASSERT_OK(cluster.start());

  ASSERT_TRUE(cluster.waitStorageNodeStatus(cluster.nodeIds()));
  ASSERT_OK(cluster.createTargetsAndChainTable(flat::ChainTableId(1), 1, 2, {0, 2}));
  ASSERT_OK(cluster.createTargetsAndChainTable(flat::ChainTableId(2), 20, 1, {2, 3}));
  ASSERT_TRUE(cluster.waitStorageTargetStatus(cluster.targetIds()));
  ASSERT_OK(cluster.createCrEcMapping(flat::ChainTableId(1), flat::ChainTableId(2), 1, 16, 4));

  auto client = cluster.createFsClient();
  auto storage_client =
      std::dynamic_pointer_cast<storage::client::blob::StorageClientBlobImpl>(client->storage_client());
  uint64_t numChunks = 1024;

  for (const auto &chainId : cluster.chainIds(flat::ChainTableId(1))) {
    for (uint64_t chunkIdx = 1; chunkIdx <= numChunks; chunkIdx++) {
      std::vector<uint8_t> chunkData(4_KB, chunkIdx % 256);
      auto regRes = storage_client->registerIOBuffer(&chunkData[0], chunkData.size());
      auto ioBuffer = std::move(*regRes);
      auto chunkId = storage::ChunkId(chunkIdx, chunkIdx);
      auto writeIO = storage_client->createWriteIO(chainId,
                                                   chunkId,
                                                   0 /*offset*/,
                                                   chunkData.size() /*length*/,
                                                   128_KB /*chunkSize*/,
                                                   &chunkData[0],
                                                   &ioBuffer);
      folly::coro::blockingWait(storage_client->write(writeIO, {}, {}));
      ASSERT_EQ(chunkData.size(), *writeIO.result.lengthInfo);
    }
  }

  XLOGF(CRITICAL, "Write chunk done.");
  auto startTime = RelativeTime::now();
  auto convertFinishedCount = 0;
  for (const auto &chainId : cluster.chainIds(flat::ChainTableId(1))) {
    while (startTime + 60_s > RelativeTime::now()) {
      auto range = storage::client::blob::blobIdRange();
      auto listEcOp = storage_client->createListChunksOp(chainId, range.first, range.second, 256);
      auto listEcOps = std::span<storage::client::ListChunksOp>(&listEcOp, 1);
      ASSERT_OK(folly::coro::blockingWait(storage_client->listRawChunks(listEcOps, {})));
      ASSERT_OK(listEcOp.result.statusCode);
      if (listEcOp.result.chunkMetaVec.empty()) {
        ++convertFinishedCount;
        break;
      }
      std::this_thread::sleep_for(1_s);
    }
  }
  ASSERT_EQ(convertFinishedCount, cluster.chainIds(flat::ChainTableId(1)).size());

  for (auto &enabled : ResyncCoordinator::faultInjectionEnabled()) {
    enabled = true;
  }
  for (auto &count : ResyncCoordinator::faultInjectionCount()) {
    count = 0;
  }

  flat::UserInfo dummyUserInfo{};
  auto removeOp = storage_client->createRemoveOp(flat::ChainId(1001),
                                                 storage::client::blob::ecFragmentChunkRange().first,
                                                 storage::client::blob::ecFragmentChunkRange().second);
  auto ops = std::span<storage::client::RemoveChunksOp>(&removeOp, 1);
  ASSERT_OK(folly::coro::blockingWait(storage_client->getRawClient().removeChunks(ops, dummyUserInfo)));
  XLOGF(CRITICAL, "Deleted {} chunks.", ops[0].numProcessedChunks());

  storage::OfflineTargetReq req;
  req.targetId = storage::TargetId(204000002);
  req.force = true;
  ASSERT_OK(folly::coro::blockingWait(storage_client->offlineTarget(flat::NodeId(102), req)));
  XLOGF(CRITICAL, "Remove target complete");

  for (auto checkPoint = (size_t)ResyncCoordinator::CheckPoint::Begin + 1;
       checkPoint < (size_t)ResyncCoordinator::CheckPoint::End;
       ++checkPoint) {
    if (checkPoint == (size_t)ResyncCoordinator::CheckPoint::SelectRecoveryDisk) {
      storage::OfflineTargetReq req;
      req.targetId = storage::TargetId(100000000);
      req.force = true;
      ASSERT_OK(folly::coro::blockingWait(storage_client->offlineTarget(flat::NodeId(100), req)));
      req.targetId = storage::TargetId(204000003);
      ASSERT_OK(folly::coro::blockingWait(storage_client->offlineTarget(flat::NodeId(102), req)));
    } else if (checkPoint == (size_t)ResyncCoordinator::CheckPoint::RotateLastSrv) {
      storage::EnableTargetReq enableReq;
      enableReq.targetId = storage::TargetId(100000000);
      ASSERT_OK(folly::coro::blockingWait(storage_client->enableTarget(flat::NodeId(100), enableReq)));
    }

    bool triggered = false;
    for (auto i = 0; i < 90; ++i) {
      if (ResyncCoordinator::faultInjectionCount()[checkPoint].load() > 0) {
        triggered = true;
        break;
      } else {
        std::this_thread::sleep_for(1_s);
      }
    }
    ASSERT_TRUE(triggered) << magic_enum::enum_name(ResyncCoordinator::CheckPoint(checkPoint));
    ResyncCoordinator::faultInjectionEnabled()[checkPoint] = false;

    // restart all ec_workers right after the step failed at these checkpoints, so resync must
    // resume from the status persisted in FDB (NEED_RESYNC / TARGET_CREATED / RECONSTRUCTED
    // respectively) instead of the coordinator's in-memory state.
    if (checkPoint == (size_t)ResyncCoordinator::CheckPoint::CreateRecoveryChain ||
        checkPoint == (size_t)ResyncCoordinator::CheckPoint::ReconstructRecoveryTarget ||
        checkPoint == (size_t)ResyncCoordinator::CheckPoint::RemoveFromRecoveryChain) {
      ASSERT_OK(cluster.restartEcWorkers());
    }
  }

  auto mgmtd_client = client->client_for_admin();
  {
    bool succ = false;
    auto startTime = RelativeTime::now();
    while (startTime + 120_s > RelativeTime::now()) {
      auto range = storage::client::blob::ecFragmentChunkRange();
      std::vector<storage::client::ListChunksOp> listChunksOps;
      listChunksOps.push_back(
          storage_client->createListChunksOp(flat::ChainId(1001), range.first, range.second, numChunks));
      listChunksOps.push_back(
          storage_client->createListChunksOp(flat::ChainId(1002), range.first, range.second, numChunks));
      auto result = folly::coro::blockingWait(storage_client->listRawChunks(std::span(listChunksOps), {}));
      if (result && std::all_of(listChunksOps.begin(), listChunksOps.end(), [=](auto &op) {
            return op.result.chunkMetaVec.size() == numChunks;
          })) {
        succ = true;
        break;
      }
      std::this_thread::sleep_for(1_s);
    }
    ASSERT_TRUE(succ) << "timeout waiting for ec target recovery";
  }

  ASSERT_TRUE(cluster.waitStorageChainStatus({flat::ChainId(1001)}, 100));
  ASSERT_TRUE(cluster.waitStorageChainStatus({flat::ChainId(1002)}, 100));

  req.targetId = storage::TargetId(204000004);
  ASSERT_OK(folly::coro::blockingWait(storage_client->offlineTarget(flat::NodeId(102), req)));
  req.targetId = storage::TargetId(204000005);
  ASSERT_OK(folly::coro::blockingWait(storage_client->offlineTarget(flat::NodeId(102), req)));
  req.targetId = storage::TargetId(204000006);
  ASSERT_OK(folly::coro::blockingWait(storage_client->offlineTarget(flat::NodeId(102), req)));

  folly::coro::blockingWait(folly::coro::sleep(2_s));

  auto listReconstructedOp = storage_client->createListChunksOp(flat::ChainId(1001),
                                                                storage::client::blob::ecFragmentChunkRange().first,
                                                                storage::client::blob::ecFragmentChunkRange().second,
                                                                numChunks);
  auto listReconstructedOps = std::span<storage::client::ListChunksOp>(&listReconstructedOp, 1);
  ASSERT_OK(folly::coro::blockingWait(storage_client->listRawChunks(listReconstructedOps, dummyUserInfo)));
  ASSERT_EQ(listReconstructedOp.result.chunkMetaVec.size(), numChunks);

  for (const auto &chainId : cluster.chainIds(flat::ChainTableId(1))) {
    for (uint64_t chunkIdx = 1; chunkIdx <= numChunks; chunkIdx++) {
      std::vector<uint8_t> chunkData(4_KB, 0);
      auto regRes = storage_client->registerIOBuffer(&chunkData[0], chunkData.size());
      auto ioBuffer = std::move(*regRes);
      auto chunkId = storage::ChunkId(chunkIdx, chunkIdx);
      auto readIO = storage_client->createReadIO(chainId, chunkId, 0, chunkData.size(), &chunkData[0], &ioBuffer);
      folly::coro::blockingWait(storage_client->read(readIO, {}, {}));
      ASSERT_EQ(chunkData.size(), *readIO.result.lengthInfo);
      for (uint64_t i = 0; i < 4_KB; i++) {
        ASSERT_EQ(chunkData[i], chunkIdx % 256);
      }
    }
  }
  client->stop();
}

TEST(TestErasureCoding, ResyncWithBrokenSSD) {
  ClusterConfig cfg;
  cfg.set_num_storage_servers(2);
  cfg.set_num_disks_per_server(1);
  cfg.set_enable_ec(true);
  Cluster cluster(cfg);
  ASSERT_OK(cluster.start());

  ASSERT_TRUE(cluster.waitStorageNodeStatus(cluster.nodeIds()));
  ASSERT_OK(cluster.createTargetsAndChainTable(flat::ChainTableId(1), 1, 1, {0, 1}));
  ASSERT_OK(cluster.createTargetsAndChainTable(flat::ChainTableId(2), 20, 1, {1, 2}));
  ASSERT_TRUE(cluster.waitStorageTargetStatus(cluster.targetIds()));
  ASSERT_OK(cluster.createCrEcMapping(flat::ChainTableId(1), flat::ChainTableId(2), 1, 16, 4));

  auto client = cluster.createFsClient();
  auto storage_client =
      std::dynamic_pointer_cast<storage::client::blob::StorageClientBlobImpl>(client->storage_client());
  uint64_t numChunks = 1024;

  for (const auto &chainId : cluster.chainIds(flat::ChainTableId(1))) {
    for (uint64_t chunkIdx = 1; chunkIdx <= numChunks; chunkIdx++) {
      std::vector<uint8_t> chunkData(4_KB, chunkIdx % 256);
      auto regRes = storage_client->registerIOBuffer(&chunkData[0], chunkData.size());
      auto ioBuffer = std::move(*regRes);
      auto chunkId = storage::ChunkId(chunkIdx, chunkIdx);
      auto writeIO = storage_client->createWriteIO(chainId,
                                                   chunkId,
                                                   0 /*offset*/,
                                                   chunkData.size() /*length*/,
                                                   128_KB /*chunkSize*/,
                                                   &chunkData[0],
                                                   &ioBuffer);
      folly::coro::blockingWait(storage_client->write(writeIO, {}, {}));
      ASSERT_EQ(chunkData.size(), *writeIO.result.lengthInfo);
    }
  }

  XLOGF(CRITICAL, "Write chunk done.");
  auto startTime = RelativeTime::now();
  auto convertFinishedCount = 0;
  for (const auto &chainId : cluster.chainIds(flat::ChainTableId(1))) {
    while (startTime + 60_s > RelativeTime::now()) {
      auto range = storage::client::blob::blobIdRange();
      auto listEcOp = storage_client->createListChunksOp(chainId, range.first, range.second, numChunks);
      auto listEcOps = std::span<storage::client::ListChunksOp>(&listEcOp, 1);
      ASSERT_OK(folly::coro::blockingWait(storage_client->listRawChunks(listEcOps, {})));
      ASSERT_OK(listEcOp.result.statusCode);
      if (listEcOp.result.chunkMetaVec.empty()) {
        ++convertFinishedCount;
        break;
      }
      std::this_thread::sleep_for(1_s);
    }
  }
  ASSERT_EQ(convertFinishedCount, cluster.chainIds(flat::ChainTableId(1)).size());

  auto checkPoint = (size_t)ResyncCoordinator::CheckPoint::ReconstructRecoveryTarget;
  for (auto &enabled : ResyncCoordinator::faultInjectionEnabled()) {
    enabled = false;
  }
  for (auto &count : ResyncCoordinator::faultInjectionCount()) {
    count = 0;
  }
  ResyncCoordinator::faultInjectionEnabled()[checkPoint] = true;

  flat::UserInfo dummyUserInfo{};
  auto removeOp = storage_client->createRemoveOp(flat::ChainId(1001),
                                                 storage::client::blob::ecFragmentChunkRange().first,
                                                 storage::client::blob::ecFragmentChunkRange().second);
  auto ops = std::span<storage::client::RemoveChunksOp>(&removeOp, 1);
  ASSERT_OK(folly::coro::blockingWait(storage_client->getRawClient().removeChunks(ops, dummyUserInfo)));
  XLOGF(CRITICAL, "Deleted {} chunks.", ops[0].numProcessedChunks());

  storage::OfflineTargetReq req;
  req.targetId = storage::TargetId(202000001);
  req.force = true;
  ASSERT_OK(folly::coro::blockingWait(storage_client->offlineTarget(flat::NodeId(101), req)));
  XLOGF(CRITICAL, "Remove target complete");

  bool triggered = false;
  for (auto i = 0; i < 90; ++i) {
    if (ResyncCoordinator::faultInjectionCount()[checkPoint].load() > 0) {
      triggered = true;
      break;
    } else {
      std::this_thread::sleep_for(1_s);
    }
  }
  ASSERT_TRUE(triggered) << magic_enum::enum_name(ResyncCoordinator::CheckPoint(checkPoint));

  auto mgmtd_client = client->client_for_admin();
  auto routingInfo = mgmtd_client.routing_info(true);
  for (auto &[targetId, targetInfo] : routingInfo->targets) {
    if (targetInfo.targetId >= 1000000000ull) {
      req.targetId = targetInfo.targetId;
    }
  }
  ASSERT_GT(req.targetId, flat::TargetId{1000000000ull});

  req.force = true;
  ASSERT_OK(folly::coro::blockingWait(storage_client->offlineTarget(flat::NodeId(100), req)));
  std::this_thread::sleep_for(1_s);
  ResyncCoordinator::faultInjectionEnabled()[checkPoint] = false;

  {
    bool succ = false;
    auto startTime = RelativeTime::now();
    while (startTime + 120_s > RelativeTime::now()) {
      auto range = storage::client::blob::ecFragmentChunkRange();
      auto listChunksOp = storage_client->createListChunksOp(flat::ChainId(1001), range.first, range.second, numChunks);
      auto listChunksOps = std::span<storage::client::ListChunksOp>(&listChunksOp, 1);
      auto result = folly::coro::blockingWait(storage_client->listRawChunks(listChunksOps, {}));
      if (result && listChunksOp.result.chunkMetaVec.size() == numChunks) {
        succ = true;
        break;
      }
      std::this_thread::sleep_for(1_s);
    }
    ASSERT_TRUE(succ) << "timeout waiting for ec target recovery";
  }

  ASSERT_TRUE(cluster.waitStorageChainStatus({flat::ChainId(1001)}, 100));

  req.targetId = storage::TargetId(202000002);
  ASSERT_OK(folly::coro::blockingWait(storage_client->offlineTarget(flat::NodeId(101), req)));
  req.targetId = storage::TargetId(202000003);
  ASSERT_OK(folly::coro::blockingWait(storage_client->offlineTarget(flat::NodeId(101), req)));
  req.targetId = storage::TargetId(202000004);
  ASSERT_OK(folly::coro::blockingWait(storage_client->offlineTarget(flat::NodeId(101), req)));
  req.targetId = storage::TargetId(202000005);
  ASSERT_OK(folly::coro::blockingWait(storage_client->offlineTarget(flat::NodeId(101), req)));

  folly::coro::blockingWait(folly::coro::sleep(2_s));

  auto listReconstructedOp = storage_client->createListChunksOp(flat::ChainId(1001),
                                                                storage::client::blob::ecFragmentChunkRange().first,
                                                                storage::client::blob::ecFragmentChunkRange().second,
                                                                numChunks);
  auto listReconstructedOps = std::span<storage::client::ListChunksOp>(&listReconstructedOp, 1);
  ASSERT_OK(folly::coro::blockingWait(storage_client->listRawChunks(listReconstructedOps, dummyUserInfo)));
  ASSERT_EQ(listReconstructedOp.result.chunkMetaVec.size(), numChunks);

  for (const auto &chainId : cluster.chainIds(flat::ChainTableId(1))) {
    for (uint64_t chunkIdx = 1; chunkIdx <= numChunks; chunkIdx++) {
      std::vector<uint8_t> chunkData(4_KB, 0);
      auto regRes = storage_client->registerIOBuffer(&chunkData[0], chunkData.size());
      auto ioBuffer = std::move(*regRes);
      auto chunkId = storage::ChunkId(chunkIdx, chunkIdx);
      auto readIO = storage_client->createReadIO(chainId, chunkId, 0, chunkData.size(), &chunkData[0], &ioBuffer);
      folly::coro::blockingWait(storage_client->read(readIO, {}, {}));
      ASSERT_EQ(chunkData.size(), *readIO.result.lengthInfo);
      for (uint64_t i = 0; i < 4_KB; i++) {
        ASSERT_EQ(chunkData[i], chunkIdx % 256);
      }
    }
  }

  client->stop();
}

// Two chains resync concurrently while the first one is still in TARGET_CREATED; its space
// reservation must steer the second selection to a different backup disk.
TEST(TestErasureCoding, ResyncBackupDiskSpread) {
  ClusterConfig cfg;
  cfg.set_num_storage_servers(3);
  cfg.set_num_disks_per_server(1);
  cfg.set_enable_ec(true);
  cfg.set_num_ec_backup_nodes(2);  // backup disks: (100, 0) and (101, 0)
  Cluster cluster(cfg);
  ASSERT_OK(cluster.start());

  ASSERT_TRUE(cluster.waitStorageNodeStatus(cluster.nodeIds()));
  ASSERT_OK(cluster.createTargetsAndChainTable(flat::ChainTableId(1), 1, 2, {0, 2}));
  ASSERT_OK(cluster.createTargetsAndChainTable(flat::ChainTableId(2), 20, 1, {2, 3}));
  ASSERT_TRUE(cluster.waitStorageTargetStatus(cluster.targetIds()));
  ASSERT_OK(cluster.createCrEcMapping(flat::ChainTableId(1), flat::ChainTableId(2), 1, 16, 4));

  auto client = cluster.createFsClient();
  auto storage_client =
      std::dynamic_pointer_cast<storage::client::blob::StorageClientBlobImpl>(client->storage_client());
  uint64_t numChunks = 1024;

  for (const auto &chainId : cluster.chainIds(flat::ChainTableId(1))) {
    for (uint64_t chunkIdx = 1; chunkIdx <= numChunks; chunkIdx++) {
      std::vector<uint8_t> chunkData(4_KB, chunkIdx % 256);
      auto regRes = storage_client->registerIOBuffer(&chunkData[0], chunkData.size());
      auto ioBuffer = std::move(*regRes);
      auto chunkId = storage::ChunkId(chunkIdx, chunkIdx);
      auto writeIO = storage_client->createWriteIO(chainId,
                                                   chunkId,
                                                   0 /*offset*/,
                                                   chunkData.size() /*length*/,
                                                   128_KB /*chunkSize*/,
                                                   &chunkData[0],
                                                   &ioBuffer);
      folly::coro::blockingWait(storage_client->write(writeIO, {}, {}));
      ASSERT_EQ(chunkData.size(), *writeIO.result.lengthInfo);
    }
  }

  XLOGF(CRITICAL, "Write chunk done.");
  auto startTime = RelativeTime::now();
  auto convertFinishedCount = 0;
  for (const auto &chainId : cluster.chainIds(flat::ChainTableId(1))) {
    while (startTime + 60_s > RelativeTime::now()) {
      auto range = storage::client::blob::blobIdRange();
      auto listEcOp = storage_client->createListChunksOp(chainId, range.first, range.second, numChunks);
      auto listEcOps = std::span<storage::client::ListChunksOp>(&listEcOp, 1);
      ASSERT_OK(folly::coro::blockingWait(storage_client->listRawChunks(listEcOps, {})));
      ASSERT_OK(listEcOp.result.statusCode);
      if (listEcOp.result.chunkMetaVec.empty()) {
        ++convertFinishedCount;
        break;
      }
      std::this_thread::sleep_for(1_s);
    }
  }
  ASSERT_EQ(convertFinishedCount, cluster.chainIds(flat::ChainTableId(1)).size());

  auto checkPoint = (size_t)ResyncCoordinator::CheckPoint::ReconstructRecoveryTarget;
  for (auto &enabled : ResyncCoordinator::faultInjectionEnabled()) {
    enabled = false;
  }
  for (auto &count : ResyncCoordinator::faultInjectionCount()) {
    count = 0;
  }
  ResyncCoordinator::faultInjectionEnabled()[checkPoint] = true;

  storage::OfflineTargetReq req;
  req.force = true;
  req.targetId = storage::TargetId(204000002);
  ASSERT_OK(folly::coro::blockingWait(storage_client->offlineTarget(flat::NodeId(102), req)));
  req.targetId = storage::TargetId(204000003);
  ASSERT_OK(folly::coro::blockingWait(storage_client->offlineTarget(flat::NodeId(102), req)));
  XLOGF(CRITICAL, "Offline targets complete");

  auto mgmtd_client = client->client_for_admin();
  size_t backupTargetCount = 0;
  std::set<std::pair<flat::NodeId, uint32_t>> backupDiskSet;
  startTime = RelativeTime::now();
  while (startTime + 120_s > RelativeTime::now()) {
    auto routingInfo = mgmtd_client.routing_info(true);
    backupTargetCount = 0;
    backupDiskSet.clear();
    for (auto &[targetId, targetInfo] : routingInfo->targets) {
      if (targetId >= 10000000000000ull && targetInfo.nodeId && targetInfo.diskIndex) {
        ++backupTargetCount;
        backupDiskSet.emplace(*targetInfo.nodeId, *targetInfo.diskIndex);
      }
    }
    if (backupTargetCount >= 2) {
      break;
    }
    std::this_thread::sleep_for(1_s);
  }
  ASSERT_EQ(backupTargetCount, 2);
  ASSERT_EQ(backupDiskSet.size(), 2) << "concurrent resyncs selected the same backup disk";

  ResyncCoordinator::faultInjectionEnabled()[checkPoint] = false;

  {
    bool succ = false;
    auto startTime = RelativeTime::now();
    while (startTime + 120_s > RelativeTime::now()) {
      auto range = storage::client::blob::ecFragmentChunkRange();
      std::vector<storage::client::ListChunksOp> listChunksOps;
      listChunksOps.push_back(
          storage_client->createListChunksOp(flat::ChainId(1001), range.first, range.second, numChunks));
      listChunksOps.push_back(
          storage_client->createListChunksOp(flat::ChainId(1002), range.first, range.second, numChunks));
      auto result = folly::coro::blockingWait(storage_client->listRawChunks(std::span(listChunksOps), {}));
      if (result && std::all_of(listChunksOps.begin(), listChunksOps.end(), [=](auto &op) {
            return op.result.chunkMetaVec.size() == numChunks;
          })) {
        succ = true;
        break;
      }
      std::this_thread::sleep_for(1_s);
    }
    ASSERT_TRUE(succ) << "timeout waiting for ec target recovery";
  }

  ASSERT_TRUE(cluster.waitStorageChainStatus({flat::ChainId(1001)}, 100));
  ASSERT_TRUE(cluster.waitStorageChainStatus({flat::ChainId(1002)}, 100));

  client->stop();
}

#endif

}  // namespace hf3fs::testing
