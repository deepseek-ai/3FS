#include <folly/experimental/coro/BlockingWait.h>
#include <gtest/gtest.h>
#include <limits>
#include <map>
#include <set>

#include "client/blobdir/BlobDirectory.h"
#include "client/storage/StorageClientImpl.h"
#include "tests/GtestHelpers.h"
#include "tests/blobdir/Helpers.h"
#include "tests/common/net/ib/SetupIB.h"
#include "tests/lib/UnitTestFabric.h"

namespace hf3fs::blobdir {
namespace {

class RecordingRemoveStorage : public storage::client::StorageClientImpl {
 public:
  RecordingRemoveStorage(const Config &config, storage::client::StorageClient &backing)
      : StorageClientImpl(ClientId::random(), config, backing.getMgmtdClient()),
        backing_(backing) {}

  CoTask<void> injectErrorOnChain(flat::ChainId chain, Result<Void> error) {
    errors_.insert_or_assign(chain, std::move(error));
    co_return;
  }

  CoTryTask<void> batchWrite(std::span<storage::client::WriteIO> ios,
                             const flat::UserInfo &user,
                             const storage::client::WriteOptions &options = {},
                             std::vector<storage::client::WriteIO *> *failed = nullptr) override {
    co_return co_await backing_.batchWrite(ios, user, options, failed);
  }
  std::vector<flat::ChainId> visited;

  CoTryTask<void> removeChunks(std::span<storage::client::RemoveChunksOp> ops,
                               const flat::UserInfo &user,
                               const storage::client::WriteOptions &options = {},
                               std::vector<storage::client::RemoveChunksOp *> *failed = nullptr) override {
    for (auto &op : ops) {
      visited.push_back(op.chainId());
      auto it = errors_.find(op.chainId());
      if (it != errors_.end()) CO_RETURN_ON_ERROR(it->second);
    }
    co_return co_await backing_.removeChunks(ops, user, options, failed);
  }

 private:
  storage::client::StorageClient &backing_;
  std::map<flat::ChainId, Result<Void>> errors_;
};

class TestBlobDirectoryRemove : public test::UnitTestFabric, public ::testing::Test {
 protected:
  static constexpr uint32_t kChunkSize = 4096;
  TestBlobDirectoryRemove()
      : UnitTestFabric(test::SystemSetupConfig{kChunkSize, 4, 1, 1, {folly::fs::temp_directory_path()}}) {}

  void SetUp() override {
    net::test::SetupIB::SetUpTestSuite();
    ASSERT_FALSE(net::IBDevice::all().empty());
    ASSERT_TRUE(setUpStorageSystem());
    storage = std::make_shared<RecordingRemoveStorage>(config, *storageClient_);
    dir = std::make_unique<BlobDirectory>(storage);
  }

  void TearDown() override {
    dir.reset();
    storage.reset();
    tearDownStorageSystem();
  }

  const meta::InodeId dirId{42};
  storage::client::StorageClient::Config config;
  std::shared_ptr<RecordingRemoveStorage> storage;
  std::unique_ptr<BlobDirectory> dir;

  meta::Layout layout(std::vector<uint32_t> stripes) {
    return meta::Layout::newChainList(flat::ChainTableId(1), flat::ChainTableVersion(1), kChunkSize, stripes);
  }

  flat::ChainId resolve(const flat::ChainRef &ref) {
    return *storage->getMgmtdClient().getRoutingInfo()->raw()->getChainId(ref);
  }
};

// Exercise the actual sweep over real storage chunks: small generations must ignore
// errors on every unused chain, reclaim all their data, and preserve other UUIDs.
TEST_F(TestBlobDirectoryRemove, LengthBoundsChainsAndPreservesOtherGenerations) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    for (auto stripes : {std::vector<uint32_t>{1, 2, 3, 4}, std::vector<uint32_t>{1, 2, 1, 2}}) {
      auto l = layout(stripes);
      for (uint64_t length : {0ULL, 1ULL, 4096ULL, 4097ULL, 8192ULL, 12289ULL, 16385ULL, 32769ULL}) {
        const auto uuid = Uuid::from(2, length + 1);
        const auto other = Uuid::from(2, length + 2);
        const uint32_t count = (length + kChunkSize - 1) / kChunkSize;
        std::set<flat::ChainId> expected;
        uint8_t byte = 17;
        for (uint32_t i = 0; i < count; ++i) {
          auto ref = BlobDirectory::dataChain(l, std::nullopt, "blob", uuid, i);
          CO_ASSERT_OK(ref);
          auto chain = resolve(*ref);
          expected.insert(chain);
          co_await storage->injectErrorOnChain(chain, Void{});
          auto id = BlobDirectory::dataChunkId(dirId, uuid, i);
          CO_ASSERT_OK(id);
          auto write = storage->createWriteIO(chain, *id, 0, 1, kChunkSize, &byte, nullptr);
          CO_ASSERT_OK(co_await storage->write(write, {}));
          CO_ASSERT_OK(write.result.lengthInfo);
        }
        // The second UUID's chunk 0 shares the name chain and must survive the sweep.
        const auto chain0 = resolve(*BlobDirectory::indexChain(l, "blob"));
        co_await storage->injectErrorOnChain(chain0, Void{});
        auto otherId = *BlobDirectory::dataChunkId(dirId, other, 0);
        auto write = storage->createWriteIO(chain0, otherId, 0, 1, kChunkSize, &byte, nullptr);
        CO_ASSERT_OK(co_await storage->write(write, {}));
        CO_ASSERT_OK(write.result.lengthInfo);
        for (auto index : stripes) {
          const auto chain = resolve(flat::ChainRef(l.tableId, l.tableVersion, index));
          co_await storage->injectErrorOnChain(
              chain,
              expected.contains(chain) ? Result<Void>(Void{}) : makeError(StorageClientCode::kTimeout));
        }
        storage->visited.clear();
        auto removed = co_await dir->removeGeneration({}, dirId, l, std::nullopt, "blob", uuid, length);
        CO_ASSERT_OK(removed);
        CO_ASSERT_EQ(*removed, count);
        // A chain may need multiple batches; only the set of visited chains is constrained.
        const std::set<flat::ChainId> visited(storage->visited.begin(), storage->visited.end());
        CO_ASSERT_EQ(visited, expected);
        for (auto index : stripes) {
          co_await storage->injectErrorOnChain(resolve(flat::ChainRef(l.tableId, l.tableVersion, index)), Void{});
        }
        auto leftover = co_await hf3fs::tests::sweepGeneration(*storage, {}, dirId, l, uuid);
        CO_ASSERT_OK(leftover);
        CO_ASSERT_EQ(*leftover, 0);
        auto survivor = co_await hf3fs::tests::sweepGeneration(*storage, {}, dirId, l, other);
        CO_ASSERT_OK(survivor);
        CO_ASSERT_EQ(*survivor, 1);
      }
    }
  }());
}

TEST_F(TestBlobDirectoryRemove, SweepVisitsAllChainsAndInvalidArgumentsSendNothing) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto l = layout({1, 2, 1, 4});
    const auto uuid = Uuid::random();
    auto removed = co_await dir->removeDirChunks({}, dirId, l);
    CO_ASSERT_OK(removed);
    std::vector<flat::ChainId> expected;
    for (int namespaceIndex = 0; namespaceIndex < 2; ++namespaceIndex) {
      for (uint32_t chain : {1u, 2u, 4u}) {
        expected.push_back(resolve(flat::ChainRef(l.tableId, l.tableVersion, chain)));
      }
    }
    CO_ASSERT_EQ(storage->visited, expected);
    storage->visited.clear();
    for (auto length :
         {uint64_t(BlobDirectory::kMaxDataChunks) * kChunkSize + 1, std::numeric_limits<uint64_t>::max()}) {
      auto invalid = co_await dir->removeGeneration({}, dirId, l, std::nullopt, "blob", uuid, length);
      CO_ASSERT_ERROR(invalid, StatusCode::kInvalidArg);
      CO_ASSERT_TRUE(storage->visited.empty());
    }
    // Name is required even when the length would skip IO or select every chain.
    for (auto name : {"", "bad/name"}) {
      for (uint64_t length : {0ULL, 1ULL, 16385ULL}) {
        auto invalid = co_await dir->removeGeneration({}, dirId, l, std::nullopt, name, uuid, length);
        CO_ASSERT_ERROR(invalid, StatusCode::kInvalidArg);
        CO_ASSERT_TRUE(storage->visited.empty());
      }
    }
    auto empty = meta::Layout::newEmpty(flat::ChainTableId(1), kChunkSize, 4);
    auto invalid = co_await dir->removeGeneration({}, dirId, empty, std::nullopt, "blob", uuid, 1);
    CO_ASSERT_ERROR(invalid, StatusCode::kInvalidArg);
    CO_ASSERT_TRUE(storage->visited.empty());
  }());
}

}  // namespace
}  // namespace hf3fs::blobdir
