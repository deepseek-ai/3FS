#include <folly/experimental/coro/Sleep.h>

#include "tests/GtestHelpers.h"
#include "tests/common/net/ib/SetupIB.h"
#include "tests/lib/Helper.h"
#include "tests/lib/UnitTestFabric.h"

namespace hf3fs::test {

struct StorageShutdownTestHelper {
  static bool enqueueResyncRead(storage::Components &components, bool &completed) {
    return components.verifyWorker.resyncPool_.tryEnqueue(readDuringShutdown(components, completed));
  }

  static CoTask<void> readDuringShutdown(storage::Components &components, bool &completed) {
    // Model an in-flight resync that resumes and submits its local read while the worker is draining.
    while (!components.verifyWorker.stopping_) co_await folly::coro::sleep(1_ms);

    // Avoid hanging on a dead AIO queue when testing the broken shutdown order.
    if (components.aioReadWorker.executors_.numThreads() == 0) {
      ADD_FAILURE() << "AIO stopped before the in-flight resync could submit its read";
      co_return;
    }

    storage::ReadIO read;
    storage::IOResult result;
    storage::BatchReadJob batch(read, nullptr, result, storage::ChecksumType::CRC32C);
    // A prepared error exercises queue delivery and completion without requiring an on-disk chunk.
    batch.front().state().preparedResult = makeError(StatusCode::kInterrupted);
    co_await components.aioReadWorker.enqueue(&batch);
    co_await batch.complete();
    CO_ASSERT_ERROR(result.lengthInfo, StatusCode::kInterrupted);
    completed = true;
  }
};

}  // namespace hf3fs::test

namespace hf3fs::storage {
namespace {

class TestStorageShutdown : public hf3fs::test::UnitTestFabric, public ::testing::Test {
 protected:
  TestStorageShutdown()
      : UnitTestFabric(hf3fs::test::SystemSetupConfig{32_KB, 1, 1, 1, {folly::fs::temp_directory_path()}}) {}

  void SetUp() override {
    net::test::SetupIB::SetUpTestSuite();
    ASSERT_TRUE(setUpStorageSystem());
  }

  void TearDown() override { tearDownStorageSystem(); }
};

TEST_F(TestStorageShutdown, ResyncCanCompleteAioDuringShutdown) {
  auto &components = hf3fs::test::StorageServerHelper::components(*storageServers_.front());
  bool completed = false;
  ASSERT_TRUE(hf3fs::test::StorageShutdownTestHelper::enqueueResyncRead(components, completed));
  ASSERT_TRUE(stopAndRemoveStorageServer(uint32_t{0}));
  EXPECT_TRUE(completed);
}

}  // namespace
}  // namespace hf3fs::storage
