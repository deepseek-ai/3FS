#include <cstdlib>
#include <folly/logging/LoggerDB.h>
#include <gtest/gtest.h>
#include <optional>

#include "client/blob_kv/internal/IbRuntime.h"

namespace hf3fs::test {
namespace {

void checkRuntime(bool borrowed) {
  ASSERT_FALSE(net::IBManager::initialized());
  // Exercise IB shutdown logging before the child exits and destroys logging TLS.
  folly::LoggerDB::get().setLevel("", folly::LogLevel::INFO);
  net::IBConfig config;
  config.set_device_filter({"blobkv-test-no-such-device"});
  config.set_allow_no_usable_devices(true);

  if (borrowed) {
    ASSERT_TRUE(net::IBManager::start(config).hasValue());
  } else {
    auto invalid = config.clone();
    invalid.set_allow_no_usable_devices(false);
    EXPECT_THROW(blob_kv::internal::IbRuntime{invalid}, std::runtime_error);
    EXPECT_FALSE(net::IBManager::initialized());
    EXPECT_EQ(net::IBManager::socketManager(), nullptr);
  }
  for (int round = 0; round < 2; ++round) {
    std::optional<blob_kv::internal::IbRuntime> first(std::in_place, config);
    std::optional<blob_kv::internal::IbRuntime> second(std::in_place, config);
    auto *manager = net::IBManager::socketManager().get();
    first.reset();
    EXPECT_TRUE(net::IBManager::initialized());
    EXPECT_EQ(net::IBManager::socketManager().get(), manager);
    second.reset();
    EXPECT_EQ(net::IBManager::initialized(), borrowed);
  }
  if (borrowed) net::IBManager::stop();
  EXPECT_FALSE(net::IBManager::initialized());
  EXPECT_EQ(net::IBManager::socketManager(), nullptr);
}

class BlobKvIbRuntimeDeathTest : public ::testing::TestWithParam<bool> {};

TEST_P(BlobKvIbRuntimeDeathTest, OwnershipAndExit) {
  int count = 0;
  auto *devices = ibv_get_device_list(&count);
  if (devices) ibv_free_device_list(devices);
  if (count == 0) GTEST_SKIP() << "No RDMA devices";
  ::testing::FLAGS_gtest_death_test_style = "threadsafe";
  ASSERT_EXIT(
      {
        checkRuntime(GetParam());
        // No TestMain cleanup: the SDK leases must have already stopped owned IB.
        std::exit(::testing::Test::HasFailure() ? EXIT_FAILURE : EXIT_SUCCESS);
      },
      ::testing::ExitedWithCode(EXIT_SUCCESS),
      "");
}

INSTANTIATE_TEST_SUITE_P(Sdk, BlobKvIbRuntimeDeathTest, ::testing::Bool());

}  // namespace
}  // namespace hf3fs::test
