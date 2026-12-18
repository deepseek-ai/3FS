#include <folly/FileUtil.h>
#include <folly/experimental/TestUtil.h>
#include <string>
#include <string_view>

#include "common/utils/Address.h"
#include "tests/GtestHelpers.h"
#include "tests/lib/Cluster.h"

namespace hf3fs::testing {
namespace {

TEST(ClusterFDBTest, RejectsOccupiedPortAndCanRetry) {
  folly::test::TemporaryDirectory directory;
  FDBApp first;
  ASSERT_OK(first.start(directory.path() / "first"));

  std::string firstConnection;
  ASSERT_TRUE(folly::readFile(first.cluster_file().c_str(), firstConnection));
  const auto firstSeparator = firstConnection.find('@');
  ASSERT_NE(firstSeparator, std::string::npos);
  const auto firstIdentity = firstConnection.substr(0, firstSeparator);
  const auto firstAddress = net::Address::from(std::string_view(firstConnection).substr(firstSeparator + 1));
  ASSERT_OK(firstAddress);
  ASSERT_EQ(firstAddress->ipStr(), "127.0.0.1");
  ASSERT_NE(firstAddress->port, 0);

  // Deterministically reproduce two test clusters selecting the same FDB port.
  // The second startup must fail before connecting to the first database.
  FDBApp second;
  const auto secondPath = directory.path() / "second";
  auto conflict = second.start(secondPath, firstAddress->port);
  ASSERT_TRUE(conflict.hasError());
  EXPECT_NE(conflict.error().describe().find("fdbserver"), std::string::npos) << conflict.error().describe();

  std::string failedConnection;
  ASSERT_TRUE(folly::readFile(second.cluster_file().c_str(), failedConnection));
  const auto failedSeparator = failedConnection.find('@');
  ASSERT_NE(failedSeparator, std::string::npos);
  EXPECT_NE(failedConnection.substr(0, failedSeparator), firstIdentity);
  ASSERT_OK(first.init_node_config(flat::NodeType::MGMTD, "test = 'first'"));

  // A failed child must be reaped and reset so the same app and directory can
  // start a fresh database on an automatically selected loopback port.
  ASSERT_OK(second.start(secondPath));
  std::string secondConnection;
  ASSERT_TRUE(folly::readFile(second.cluster_file().c_str(), secondConnection));
  const auto secondSeparator = secondConnection.find('@');
  ASSERT_NE(secondSeparator, std::string::npos);
  EXPECT_NE(secondConnection.substr(0, secondSeparator), firstIdentity);
  EXPECT_NE(secondConnection.substr(0, secondSeparator), failedConnection.substr(0, failedSeparator));
  const auto secondAddress = net::Address::from(std::string_view(secondConnection).substr(secondSeparator + 1));
  ASSERT_OK(secondAddress);
  EXPECT_EQ(secondAddress->ipStr(), "127.0.0.1");
  EXPECT_NE(secondAddress->port, 0);
  EXPECT_NE(secondAddress->port, firstAddress->port);

  // Rejecting a duplicate start must leave the running database usable.
  const auto secondClusterFile = second.cluster_file();
  auto duplicate = second.start(directory.path() / "duplicate");
  ASSERT_TRUE(duplicate.hasError());
  EXPECT_EQ(second.cluster_file(), secondClusterFile);
  ASSERT_OK(second.init_node_config(flat::NodeType::MGMTD, "test = 'second'"));
}

}  // namespace
}  // namespace hf3fs::testing
