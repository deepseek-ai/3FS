#include <cstdlib>
#include <folly/FileUtil.h>
#include <folly/experimental/TestUtil.h>
#include <gtest/gtest.h>

#include "client/blob_kv/lib/BlobKvLib.h"
#include "common/net/ib/IBDevice.h"

namespace hf3fs::test {
namespace {

void checkFailedClient(bool borrowIb) {
  ASSERT_FALSE(net::IBManager::initialized());
  net::IBConfig config;
  config.set_device_filter({"blobkv-test-no-such-device"});
  config.set_allow_no_usable_devices(true);
  if (borrowIb) ASSERT_TRUE(net::IBManager::start(config).hasValue());

  folly::test::TemporaryFile cluster, service;
  ASSERT_TRUE(folly::writeFile(std::string("key_cluster_id = 'blobkv-test'\n"), cluster.path().c_str()));
  ASSERT_TRUE(folly::writeFile(fmt::format(R"(
cluster_config = "{}"
log = "INFO:normal; normal=stream:stream=stderr"
[ib_devices]
device_filter = ["blobkv-test-no-such-device"]
allow_no_usable_devices = true
)",
                                           cluster.path().string()),
                               service.path().c_str()));
  for (int attempt = 0; attempt < 2; ++attempt) {
    EXPECT_THROW(blob_kv::lib::BlobKvLibClient{service.path().string()}, std::runtime_error);
    EXPECT_EQ(net::IBManager::initialized(), borrowIb);
    EXPECT_EQ(net::IBManager::socketManager() != nullptr, borrowIb);
  }
  if (borrowIb) net::IBManager::stop();
}

class BlobKvFailedClientDeathTest : public ::testing::TestWithParam<bool> {};

TEST_P(BlobKvFailedClientDeathTest, ReleasesOnlyOwnedIb) {
  ::testing::FLAGS_gtest_death_test_style = "threadsafe";
  ASSERT_EXIT(
      {
        checkFailedClient(GetParam());
        std::exit(::testing::Test::HasFailure() ? EXIT_FAILURE : EXIT_SUCCESS);
      },
      ::testing::ExitedWithCode(EXIT_SUCCESS),
      "");
}

INSTANTIATE_TEST_SUITE_P(Sdk, BlobKvFailedClientDeathTest, ::testing::Bool());

TEST(BlobKvRuntime, RejectsInvalidConfigTemplate) {
  folly::test::TemporaryFile service;
  ASSERT_TRUE(folly::writeFile(std::string("client_name = \"{{ unclosed\"\n"), service.path().c_str()));
  try {
    blob_kv::lib::BlobKvLibClient client(service.path().string());
    FAIL() << "An unrenderable config must be rejected";
  } catch (const std::runtime_error &e) {
    EXPECT_NE(std::string_view(e.what()).find("Failed to render config"), std::string_view::npos) << e.what();
  }
}

TEST(BlobKvRuntime, RendersServiceAndClusterTemplates) {
  // The rendered service selects the cluster file; its rendered key is rejected
  // before any cluster access, so the error proves both files were rendered.
  folly::test::TemporaryFile cluster, service;
  ASSERT_EQ(setenv("BLOBKV_TEST_CLUSTER_CONFIG", cluster.path().c_str(), /*overwrite=*/1), 0);
  ASSERT_EQ(setenv("BLOBKV_TEST_CLUSTER_KEY", "rendered_cluster_key", /*overwrite=*/1), 0);
  ASSERT_TRUE(folly::writeFile(std::string("{{ env.BLOBKV_TEST_CLUSTER_KEY }} = 1\n"), cluster.path().c_str()));
  ASSERT_TRUE(folly::writeFile(std::string("cluster_config = \"{{ env.BLOBKV_TEST_CLUSTER_CONFIG }}\"\n"),
                               service.path().c_str()));
  try {
    blob_kv::lib::BlobKvLibClient client(service.path().string());
    ADD_FAILURE() << "The rendered cluster key must be rejected";
  } catch (const std::runtime_error &e) {
    EXPECT_NE(std::string_view(e.what()).find("Invalid key: rendered_cluster_key"), std::string_view::npos) << e.what();
  }
  unsetenv("BLOBKV_TEST_CLUSTER_CONFIG");
  unsetenv("BLOBKV_TEST_CLUSTER_KEY");
}

// Writes a service config whose cluster has no mgmtd, so the client fails after logging starts.
void writeServiceWithLog(const folly::test::TemporaryFile &cluster,
                         const folly::test::TemporaryFile &service,
                         const std::string &logPath,
                         bool createLogDirectories) {
  ASSERT_TRUE(folly::writeFile(std::string("key_cluster_id = 'blobkv-test'\n"), cluster.path().c_str()));
  ASSERT_TRUE(folly::writeFile(fmt::format(R"(
cluster_config = "{}"
log = "INFO:normal; normal=file:path={},async=false"
create_log_directories = {}
[ib_devices]
device_filter = ["blobkv-test-no-such-device"]
allow_no_usable_devices = true
)",
                                           cluster.path().string(),
                                           logPath,
                                           createLogDirectories),
                               service.path().c_str()));
}

// Runs in a death-test child because initOrDie replaces the process's log handlers.
void checkCreatesRenderedLogDirectory() {
  folly::test::TemporaryDirectory root;
  folly::test::TemporaryFile cluster, service;
  writeServiceWithLog(cluster,
                      service,
                      (root.path() / "task-0/blob_kv.{{ app.pid }}.log").string(),
                      /*createLogDirectories=*/true);
  EXPECT_THROW(blob_kv::lib::BlobKvLibClient{service.path().string()}, std::runtime_error);
  EXPECT_TRUE(boost::filesystem::exists(root.path() / fmt::format("task-0/blob_kv.{}.log", getpid())));
}

TEST(BlobKvRuntimeDeathTest, CreatesRenderedLogDirectory) {
  ::testing::FLAGS_gtest_death_test_style = "threadsafe";
  ASSERT_EXIT(
      {
        checkCreatesRenderedLogDirectory();
        std::exit(::testing::Test::HasFailure() ? EXIT_FAILURE : EXIT_SUCCESS);
      },
      ::testing::ExitedWithCode(EXIT_SUCCESS),
      "");
}

void startWithMissingLogDirectory(const Path &root) {
  folly::test::TemporaryFile cluster, service;
  writeServiceWithLog(cluster, service, (root / "missing/blob_kv.log").string(), /*createLogDirectories=*/false);
  blob_kv::lib::BlobKvLibClient client(service.path().string());
}

TEST(BlobKvRuntimeDeathTest, RequiresLogDirectoryWhenCreationDisabled) {
  ::testing::FLAGS_gtest_death_test_style = "threadsafe";
  folly::test::TemporaryDirectory root;
  ASSERT_DEATH(startWithMissingLogDirectory(root.path()), "");
  EXPECT_FALSE(boost::filesystem::exists(root.path() / "missing"));
}

TEST(BlobKvRuntime, RejectsUncreatableLogDirectory) {
  // A regular file in the path makes directory creation fail before logging is replaced.
  folly::test::TemporaryFile cluster, service, blocker;
  writeServiceWithLog(cluster, service, (blocker.path() / "logs/blob_kv.log").string(), /*createLogDirectories=*/true);
  try {
    blob_kv::lib::BlobKvLibClient client(service.path().string());
    FAIL() << "An uncreatable log directory must be rejected";
  } catch (const std::runtime_error &e) {
    EXPECT_NE(std::string_view(e.what()).find("for log handler normal failed"), std::string_view::npos) << e.what();
  }
}

}  // namespace
}  // namespace hf3fs::test
