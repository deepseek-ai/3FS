#include "tests/blob_kv_e2e/BlobKvE2EFixture.h"

#include <algorithm>
#include <cstring>
#include <folly/executors/GlobalExecutor.h>

#include "client/blob_kv/Metrics.h"
#include "common/utils/Duration.h"
#include "tests/lib/Cluster.h"

namespace hf3fs::testing {

std::unique_ptr<Cluster> BlobKvE2EFixture::cluster_;
std::shared_ptr<client::fs::Client> BlobKvE2EFixture::fsClient_;
blob_kv::TableConfig BlobKvE2EFixture::bkvConfig_;
blob_kv::ClientConfig BlobKvE2EFixture::bkvClientConfig_;
storage::client::StorageClient::Config BlobKvE2EFixture::keyStoreCfg_;
storage::client::StorageClient::Config BlobKvE2EFixture::chunkStoreCfg_;
std::unique_ptr<blob_kv::Client> BlobKvE2EFixture::bkvClient_;

namespace {

// Stops the shared cluster after the last suite.
class BlobKvClusterEnvironment : public ::testing::Environment {
 public:
  void TearDown() override { BlobKvE2EFixture::stopCluster(); }
};

auto *const kBlobKvClusterEnvironment = ::testing::AddGlobalTestEnvironment(new BlobKvClusterEnvironment);

}  // namespace

BlobKvE2EFixture::BlobKvE2EFixture() = default;
BlobKvE2EFixture::~BlobKvE2EFixture() = default;

void BlobKvE2EFixture::SetUpTestSuite() {
  if (bkvClient_) {
    return;
  }
  stopCluster();
  startCluster();
}

void BlobKvE2EFixture::TearDownTestSuite() {}

void BlobKvE2EFixture::startCluster() {
  // Cluster keeps a reference; derived suite setup also uses it after this function returns.
  static ClusterConfig clusterCfg;
  clusterCfg.set_num_storage_servers(2);
  clusterCfg.set_num_disks_per_server(1);
  clusterCfg.set_disable_meta(true);

  cluster_ = std::make_unique<Cluster>(clusterCfg);
  ASSERT_OK(cluster_->start());
  ASSERT_TRUE(cluster_->waitStorageNodeStatus(cluster_->nodeIds()));

  ASSERT_OK(cluster_->createTargetsAndChainTable(kSsdTableId, 2, 2, {0, 2}));
  ASSERT_OK(cluster_->createTargetsAndChainTable(kHddTableId, 2, 2, {0, 2}));
  ASSERT_TRUE(cluster_->waitStorageTargetStatus(cluster_->targetIds()));

  fsClient_ = cluster_->createFsClient();
  ASSERT_TRUE(fsClient_);

  auto &mgmtdClient = *fsClient_->mgmtd_client();
  folly::coro::blockingWait(mgmtdClient.refreshRoutingInfo(true));

  bkvConfig_.copy(blob_kv::TableConfig{});
  bkvConfig_.set_key_chain_table_id(kSsdTableId);
  bkvConfig_.set_key_chain_table_version(flat::ChainTableVersion(1));
  bkvConfig_.set_chunk_chain_table_id(kHddTableId);
  bkvConfig_.set_chunk_chain_table_version(flat::ChainTableVersion(1));
  bkvClientConfig_.copy(blob_kv::ClientConfig{});
  bkvClientConfig_.set_chunk_buf_total(64_MB);
  // Keep historical layout tests fixed-size; adaptive-size tests explicitly enable the production policy.
  bkvClientConfig_.set_adaptive_chunk_size(false);

  keyStoreCfg_.copy(storage::client::StorageClient::Config{});
  keyStoreCfg_.set_implementation_type(storage::client::StorageClient::ImplementationType::Txn);
  chunkStoreCfg_.copy(storage::client::StorageClient::Config{});
  chunkStoreCfg_.set_implementation_type(storage::client::StorageClient::ImplementationType::Blob);

  bkvClient_ = std::make_unique<blob_kv::Client>(ClientId::random(),
                                                 ClientId::random(),
                                                 bkvConfig_,
                                                 bkvClientConfig_,
                                                 keyStoreCfg_,
                                                 mgmtdClient,
                                                 chunkStoreCfg_,
                                                 mgmtdClient);
  auto startRes = bkvClient_->start(folly::getGlobalCPUExecutor());
  ASSERT_TRUE(startRes.hasValue()) << startRes.error().describe();
}

void BlobKvE2EFixture::stopCluster() {
  if (bkvClient_) {
    bkvClient_->stop();
    bkvClient_.reset();
  }
  if (fsClient_) {
    fsClient_->stop();
    fsClient_.reset();
  }
  if (cluster_) {
    cluster_->stop();
    cluster_.reset();
  }
}

std::string_view BlobKvE2EFixture::clusterId() { return Cluster::clusterId(); }

std::string BlobKvE2EFixture::mgmtdAddress() { return cluster_->mgmtdAddress().str(); }

void BlobKvE2EFixture::TearDown() {
  if (!bkvClient_) {
    return;
  }
  auto &store = bkvClient_->keyStore();
  store.TEST_setListChunksError(std::nullopt);
  store.TEST_setBatchReadError(std::nullopt);
  store.TEST_setBeforeBatchRead({});
  store.TEST_setAfterListChunks({});
  store.TEST_setAfterStorageWrite({});
  bkvClient_->TEST_setAbortBeforeStep(std::nullopt);
  bkvClient_->TEST_setBeforeGetHddRead({});
  bkvConfig_.copy(savedTableConfig_);
  bkvClientConfig_.copy(savedClientConfig_);
  keyStoreCfg_.copy(savedKeyStoreConfig_);
  chunkStoreCfg_.copy(savedChunkStoreConfig_);
  ASSERT_OK(cleanupTable(table_));
}

Result<blob_kv::Client::CleanupResult> BlobKvE2EFixture::cleanupTable(Uuid table) {
  ::testing::internal::CaptureStdout();
  auto result =
      folly::coro::blockingWait(bkvClient_->cleanupTable(table, blob_kv::Client::CleanupOptions{.execute = true}));
  ::testing::internal::GetCapturedStdout();
  return result;
}

Result<blob_kv::PutRsp> BlobKvE2EFixture::put(const std::string &key, const std::vector<uint8_t> &data) {
  return putOne(key, data, true);
}

Result<blob_kv::PutRsp> BlobKvE2EFixture::putIfAbsent(const std::string &key, const std::vector<uint8_t> &data) {
  return putOne(key, data, false);
}

Result<std::optional<blob_kv::GetRsp>> BlobKvE2EFixture::get(const std::string &key) { return getOne(key, false); }

Result<std::optional<blob_kv::GetRsp>> BlobKvE2EFixture::getMeta(const std::string &key) { return getOne(key, true); }

Result<blob_kv::DeleteRsp> BlobKvE2EFixture::del(const std::string &key) {
  blob_kv::DeleteReq req{.key = key};
  return std::move(deleteAll({&req, 1}).front());
}

std::vector<Result<blob_kv::PutRsp>> BlobKvE2EFixture::putAll(std::span<const blob_kv::PutReq> reqs) {
  return folly::coro::blockingWait(bkvClient_->batchPut(table_, reqs, true, std::nullopt));
}

std::vector<Result<std::optional<blob_kv::GetRsp>>> BlobKvE2EFixture::getAll(std::span<const blob_kv::GetReq> reqs) {
  return folly::coro::blockingWait(bkvClient_->batchGet(table_, reqs, false, std::nullopt));
}

std::vector<Result<blob_kv::DeleteRsp>> BlobKvE2EFixture::deleteAll(std::span<const blob_kv::DeleteReq> reqs) {
  return folly::coro::blockingWait(bkvClient_->batchDelete(table_, reqs, std::nullopt));
}

blob_kv::KeyStore &BlobKvE2EFixture::keys() { return bkvClient_->keyStore(); }

Result<blob_kv::KeyStore::ReadResult> BlobKvE2EFixture::readRecord(const blob_kv::ChunkId &id) {
  auto read = folly::coro::blockingWait(keys().batchRead(table_, {&id, 1}, {}, blob_kv::Deadline::infinite()));
  RETURN_ON_ERROR(read);
  return std::move(read->front());
}

Result<Void> BlobKvE2EFixture::writeRecord(const blob_kv::ChunkId &id, std::string_view data) {
  return writeOp({.chunkId = id, .data = bytes(data)});
}

Result<Void> BlobKvE2EFixture::casRecord(const blob_kv::ChunkId &id,
                                         std::string_view data,
                                         const storage::ETag &expected) {
  return writeOp({.chunkId = id, .data = bytes(data), .expectedTag = expected, .failIfExists = expected.empty()});
}

Result<Void> BlobKvE2EFixture::removeRecord(const blob_kv::ChunkId &id) {
  blob_kv::KeyStore::RemoveOp op{.chunkId = id, .result = Status::OK};
  RETURN_ON_ERROR(folly::coro::blockingWait(keys().batchRemove(table_, {&op, 1}, {}, blob_kv::Deadline::infinite())));
  if (!op.result.isOK()) {
    return makeError(op.result);
  }
  return Void{};
}

Result<blob_kv::maintenance::PendingScanResult> BlobKvE2EFixture::scanPending() {
  return folly::coro::blockingWait(
      blob_kv::maintenance::scanAllPending(keys(), table_, 1000, {}, blob_kv::Deadline::infinite()));
}

void BlobKvE2EFixture::removeClosedAllocations() {
  auto pending = scanPending();
  ASSERT_OK(pending);
  std::vector<blob_kv::KeyStore::RemoveOp> removes;
  for (auto &item : pending->items) {
    if (!item.record.outcome) {
      continue;
    }
    removes.push_back({.chunkId = item.pendingChunkId, .expectedTag = item.etag, .result = Status::OK});
  }
  if (removes.empty()) {
    return;
  }
  ASSERT_OK(folly::coro::blockingWait(keys().batchRemove(table_, removes, {}, blob_kv::Deadline::infinite())));
  for (const auto &op : removes) {
    ASSERT_TRUE(op.result.isOK()) << op.result.describe();
  }
}

Uuid BlobKvE2EFixture::toUuid(std::string_view raw) {
  EXPECT_EQ(raw.size(), sizeof(Uuid));
  Uuid uuid;
  std::memcpy(uuid.data, raw.data(), std::min(raw.size(), sizeof(uuid.data)));
  return uuid;
}

blob_kv::ChunkId BlobKvE2EFixture::candidateId(std::string_view chunkUuid) const {
  return blob_kv::maintenance::makeCandidateChunkId(table_, toUuid(chunkUuid));
}

Result<blob_kv::maintenance::ChunkCandidateRecord> BlobKvE2EFixture::decodeCandidate(
    const blob_kv::KeyStore::ReadResult &read) {
  return blob_kv::maintenance::deserializeCandidateRecord(
      {reinterpret_cast<const char *>(read.data.data()), read.data.size()});
}

Result<BlobKvE2EFixture::CandidateRead> BlobKvE2EFixture::readCandidate(const blob_kv::ChunkId &id) {
  CHECK_RESULT(read, readRecord(id));
  if (!read.found) {
    return makeError(StorageClientCode::kChunkNotFound, "Candidate is absent");
  }
  CHECK_RESULT(record, decodeCandidate(read));
  return CandidateRead{std::move(record), std::move(read.etag)};
}

Result<Void> BlobKvE2EFixture::ageCandidate(const blob_kv::ChunkId &id) {
  CHECK_RESULT(current, readCandidate(id));
  if (!current.record.unreferencedSinceUs) {
    return makeError(StatusCode::kInvalidArg, "Expected a zero-live candidate");
  }
  current.record.unreferencedSinceUs -= blob_kv::maintenance::kCandidateReclaimGrace.asUs().count();
  return casRecord(id, serde::serialize(current.record), current.etag);
}

Result<blob_kv::maintenance::CandidatePassResult> BlobKvE2EFixture::pass(
    blob_kv::maintenance::CandidatePassOptions::Mode mode) {
  blob_kv::maintenance::CandidatePassOptions options{.mode = mode};
  options.pendingMinAge = 0_s;
  options.scan.pageSize = 1;
  options.scan.chainConcurrency = 2;
  options.checkInterval = 0_s;
  return folly::coro::blockingWait(bkvClient_->maintainCandidates(table_, bkvConfig_, options, stop_, {}, statsDelta_));
}

Result<BlobKvE2EFixture::Started<blob_kv::Client>> BlobKvE2EFixture::startClient(const blob_kv::TableConfig &table,
                                                                                 const blob_kv::ClientConfig &config) {
  auto &mgmtd = *fsClient_->mgmtd_client();
  Started<blob_kv::Client> client(new blob_kv::Client(ClientId::random(),
                                                      ClientId::random(),
                                                      table,
                                                      config,
                                                      keyStoreCfg_,
                                                      mgmtd,
                                                      chunkStoreCfg_,
                                                      mgmtd));
  RETURN_ON_ERROR(client->start(folly::getGlobalCPUExecutor()));
  return client;
}

Result<BlobKvE2EFixture::Started<blob_kv::ChunkStore>> BlobKvE2EFixture::startChunkStore() {
  Started<blob_kv::ChunkStore> store(new blob_kv::ChunkStore(ClientId::random(),
                                                             bkvConfig_.chunkStoreRoute(),
                                                             bkvClientConfig_.placement(),
                                                             chunkStoreCfg_,
                                                             *fsClient_->mgmtd_client()));
  RETURN_ON_ERROR(store->start(folly::getGlobalCPUExecutor()));
  return store;
}

std::vector<flat::ChainId> BlobKvE2EFixture::hddChains(flat::ChainTableVersion version) {
  return fsClient_->mgmtd_client()->getRoutingInfo()->raw()->getChainTable(kHddTableId, version)->chains;
}

Result<flat::ChainTableVersion> BlobKvE2EFixture::appendHddChainTable(const std::vector<flat::ChainId> &chains) {
  auto &mgmtd = *fsClient_->mgmtd_client();
  RETURN_ON_ERROR(folly::coro::blockingWait(
      fsClient_->client_for_admin().set_chain_table(kHddTableId, chains, Uuid::random().toHexString())));
  RETURN_ON_ERROR(folly::coro::blockingWait(mgmtd.refreshRoutingInfo(true)));
  return mgmtd.getRoutingInfo()->raw()->getChainTable(kHddTableId, flat::ChainTableVersion(0))->chainTableVersion;
}

void BlobKvE2EFixture::setupHddEcMapping(flat::ChainTableId ecTableId,
                                         uint32_t numTargetsPerDisk,
                                         uint32_t numTargetsPerChain,
                                         std::pair<int32_t, int32_t> nodeRange,
                                         uint32_t crGroupSize,
                                         uint32_t dataFragments,
                                         uint32_t parityFragments) {
  ASSERT_OK(cluster_->createTargetsAndChainTable(ecTableId, numTargetsPerDisk, numTargetsPerChain, nodeRange));
  ASSERT_TRUE(cluster_->waitStorageTargetStatus(cluster_->targetIds()));
  ASSERT_OK(cluster_->createCrEcMapping(kHddTableId, ecTableId, crGroupSize, dataFragments, parityFragments));
  folly::coro::blockingWait(fsClient_->mgmtd_client()->refreshRoutingInfo(true));
}

void BlobKvE2EFixture::reportAsReplayed(storage::client::UpdateOp &write,
                                        status_code_t code,
                                        const storage::ETag &current) {
  write.result.lengthInfo = makeError(code);
  write.result.etag = current;
}

int64_t BlobKvE2EFixture::takeReplayedCommits(std::string_view instance) {
  std::vector<monitor::Sample> samples;
  blob_kv::keystore_replayed_commit
      .getRecoderWithTag(monitor::TagSet::create(monitor::TagKey::kInstance, std::string(instance)))
      ->collect(samples);
  int64_t total = 0;
  for (const auto &sample : samples) {
    total += sample.number();
  }
  return total;
}

Result<blob_kv::PutRsp> BlobKvE2EFixture::putOne(const std::string &key,
                                                 const std::vector<uint8_t> &data,
                                                 bool overwrite) {
  blob_kv::PutReq req{.key = key, .data = data.data(), .size = data.size()};
  return std::move(folly::coro::blockingWait(bkvClient_->batchPut(table_, {&req, 1}, overwrite, std::nullopt)).front());
}

Result<std::optional<blob_kv::GetRsp>> BlobKvE2EFixture::getOne(const std::string &key, bool metaOnly) {
  blob_kv::GetReq req{.key = key};
  return std::move(folly::coro::blockingWait(bkvClient_->batchGet(table_, {&req, 1}, metaOnly, std::nullopt)).front());
}

Result<Void> BlobKvE2EFixture::writeOp(blob_kv::KeyStore::WriteOp op) {
  RETURN_ON_ERROR(folly::coro::blockingWait(keys().batchWrite(table_, {&op, 1}, {}, blob_kv::Deadline::infinite())));
  if (!op.result.isOK()) {
    return makeError(op.result);
  }
  return Void{};
}

}  // namespace hf3fs::testing
