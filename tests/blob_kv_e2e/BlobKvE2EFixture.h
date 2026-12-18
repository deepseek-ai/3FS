#pragma once

#include <atomic>
#include <cstdint>
#include <folly/experimental/coro/BlockingWait.h>
#include <gtest/gtest.h>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "client/blob_kv/BlobKVClient.h"
#include "client/blob_kv/BlobKVConfig.h"
#include "client/blob_kv/BlobKVTypes.h"
#include "client/blob_kv/PendingMaintenance.h"
#include "client/fs/Client.h"
#include "client/mgmtd/ICommonMgmtdClient.h"
#include "client/storage/StorageClient.h"
#include "common/serde/Serde.h"
#include "common/utils/Size.h"
#include "fbs/mgmtd/MgmtdTypes.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::testing {

class Cluster;

/// One Cluster serves every suite in this binary: started on first use, stopped by the
/// environment below. A suite that changes cluster-wide state (chain table mappings, store
/// configs) restarts it in SetUpTestSuite and stops it in TearDownTestSuite.
///
/// Each test owns a fresh table_. TearDown resets every test hook on the shared Client,
/// restores the shared configs and removes table_'s footprint, so tests cannot leak into
/// each other. Other tables a test writes are its own responsibility.
class BlobKvE2EFixture : public ::testing::Test {
 public:
  static constexpr flat::ChainTableId kSsdTableId{1};
  static constexpr flat::ChainTableId kHddTableId{2};

  BlobKvE2EFixture();
  ~BlobKvE2EFixture() override;

  // A failed start leaves no Client; the next suite starts over instead of running without one.
  static void SetUpTestSuite();
  static void TearDownTestSuite();
  static void startCluster();
  static void stopCluster();

  static std::string_view clusterId();
  static std::string mgmtdAddress();

 protected:
  void TearDown() override;

  // Removes a table's complete footprint. Cleanup prints its progress to stdout; capture it, or every test's
  // teardown would flood the log.
  static Result<blob_kv::Client::CleanupResult> cleanupTable(Uuid table);

  // ─── Foreground operations on table_ ───

  Result<blob_kv::PutRsp> put(const std::string &key, const std::vector<uint8_t> &data);
  Result<blob_kv::PutRsp> putIfAbsent(const std::string &key, const std::vector<uint8_t> &data);
  Result<std::optional<blob_kv::GetRsp>> get(const std::string &key);
  Result<std::optional<blob_kv::GetRsp>> getMeta(const std::string &key);
  Result<blob_kv::DeleteRsp> del(const std::string &key);
  std::vector<Result<blob_kv::PutRsp>> putAll(std::span<const blob_kv::PutReq> reqs);
  std::vector<Result<std::optional<blob_kv::GetRsp>>> getAll(std::span<const blob_kv::GetReq> reqs);
  std::vector<Result<blob_kv::DeleteRsp>> deleteAll(std::span<const blob_kv::DeleteReq> reqs);

  // ─── Raw SSD records of table_ ───

  static blob_kv::KeyStore &keys();

  static std::span<const uint8_t> bytes(std::string_view data) {
    return {reinterpret_cast<const uint8_t *>(data.data()), data.size()};
  }

  Result<blob_kv::KeyStore::ReadResult> readRecord(const blob_kv::ChunkId &id);

  // Unconditional write.
  Result<Void> writeRecord(const blob_kv::ChunkId &id, std::string_view data);

  // Replaces the revision `expected`; an empty `expected` only creates.
  Result<Void> casRecord(const blob_kv::ChunkId &id, std::string_view data, const storage::ETag &expected);

  Result<Void> removeRecord(const blob_kv::ChunkId &id);
  Result<blob_kv::maintenance::PendingScanResult> scanPending();

  // Writers leave each write group's Allocation closed for maintenance. Removes the closed ones, as consuming fully
  // published groups would, for tests about the other Pending records.
  void removeClosedAllocations();

  // ─── Candidates of table_ ───

  static Uuid toUuid(std::string_view raw);

  // The Candidate of a Chunk named by its raw UUID bytes, as stored in Locations and Pending records.
  blob_kv::ChunkId candidateId(std::string_view chunkUuid) const;

  struct CandidateRead {
    blob_kv::maintenance::ChunkCandidateRecord record;
    storage::ETag etag;
  };

  static Result<blob_kv::maintenance::ChunkCandidateRecord> decodeCandidate(const blob_kv::KeyStore::ReadResult &read);
  Result<CandidateRead> readCandidate(const blob_kv::ChunkId &id);

  // Backdates a zero-reference observation past the reader grace.
  Result<Void> ageCandidate(const blob_kv::ChunkId &id);

  // A pass over fixture writes, which are already drained; small pages exercise end-exclusive pagination.
  Result<blob_kv::maintenance::CandidatePassResult> pass(blob_kv::maintenance::CandidatePassOptions::Mode mode);

  // ─── Cluster helpers ───

  struct Stop {
    template <class T>
    void operator()(T *started) const {
      started->stop();
      delete started;
    }
  };
  template <class T>
  using Started = std::unique_ptr<T, Stop>;

  // Another Client on the shared cluster. It borrows both configs, which must outlive it.
  static Result<Started<blob_kv::Client>> startClient(const blob_kv::TableConfig &table,
                                                      const blob_kv::ClientConfig &config);

  // A ChunkStore separate from the shared Client's, for HDD test hooks.
  static Result<Started<blob_kv::ChunkStore>> startChunkStore();

  static std::vector<flat::ChainId> hddChains(flat::ChainTableVersion version);

  // Appends an HDD chain table version and returns it.
  static Result<flat::ChainTableVersion> appendHddChainTable(const std::vector<flat::ChainId> &chains);

  static void setupHddEcMapping(flat::ChainTableId ecTableId,
                                uint32_t numTargetsPerDisk,
                                uint32_t numTargetsPerChain,
                                std::pair<int32_t, int32_t> nodeRange,
                                uint32_t crGroupSize,
                                uint32_t dataFragments,
                                uint32_t parityFragments);

  // Rewrites a committed storage write as the conflict a storage retry re-executing it returns.
  // `current` is the revision that retry finds: the write's own desiredTag unless something replaced it.
  static void reportAsReplayed(storage::client::UpdateOp &write, status_code_t code, const storage::ETag &current);

  // Returns and resets blobkv.keystore_replayed_commit for one record category (meta, pending, candidate).
  static int64_t takeReplayedCommits(std::string_view instance);

  static std::unique_ptr<Cluster> cluster_;
  static std::shared_ptr<client::fs::Client> fsClient_;
  static blob_kv::TableConfig bkvConfig_;
  static blob_kv::ClientConfig bkvClientConfig_;
  static storage::client::StorageClient::Config keyStoreCfg_;
  static storage::client::StorageClient::Config chunkStoreCfg_;
  static std::unique_ptr<blob_kv::Client> bkvClient_;

  Uuid table_ = Uuid::random();
  std::atomic<bool> stop_{false};
  // Journal changes of maintenance passes; tests that check the counts merge their own.
  blob_kv::TableStatsDelta statsDelta_;

 private:
  Result<blob_kv::PutRsp> putOne(const std::string &key, const std::vector<uint8_t> &data, bool overwrite);
  Result<std::optional<blob_kv::GetRsp>> getOne(const std::string &key, bool metaOnly);
  Result<Void> writeOp(blob_kv::KeyStore::WriteOp op);

  // Snapshots of the shared configs, restored after each test. Taken when the fixture is constructed, after
  // SetUpTestSuite: suite-level changes persist for the whole suite, changes in SetUp or a test body do not.
  const blob_kv::TableConfig savedTableConfig_ = bkvConfig_.clone();
  const blob_kv::ClientConfig savedClientConfig_ = bkvClientConfig_.clone();
  const storage::client::StorageClient::Config savedKeyStoreConfig_ = keyStoreCfg_.clone();
  const storage::client::StorageClient::Config savedChunkStoreConfig_ = chunkStoreCfg_.clone();
};

}  // namespace hf3fs::testing
