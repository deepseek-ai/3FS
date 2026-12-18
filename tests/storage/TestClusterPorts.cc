#include <algorithm>
#include <folly/ScopeGuard.h>
#include <folly/experimental/coro/BlockingWait.h>

#include "tests/GtestHelpers.h"
#include "tests/lib/Cluster.h"

namespace hf3fs::testing {
namespace {

void checkMgmtdAddress(Cluster &cluster) {
  ASSERT_NE(cluster.mgmtdAddress().port, 0);
  auto client = cluster.createFsClient();
  ASSERT_NE(client, nullptr);
  SCOPE_EXIT { client->stop(); };

  auto config =
      folly::coro::blockingWait(client->mgmtd_client()->getConfig(flat::NodeType::MGMTD, flat::ConfigVersion{0}));
  ASSERT_OK(config);
  ASSERT_TRUE(config->has_value());
  const auto parsed = toml::parse(config->value().content);
  const auto listenPort = parsed["server"]["base"]["groups"][size_t{0}]["listener"]["listen_port"].value<int64_t>();
  ASSERT_TRUE(listenPort);
  EXPECT_EQ(*listenPort, 0);

  auto routingInfo = client->mgmtd_client()->getRoutingInfo();
  ASSERT_NE(routingInfo, nullptr);
  const auto *mgmtd = routingInfo->raw()->getNode(flat::NodeId{1});
  ASSERT_NE(mgmtd, nullptr);
  const auto addresses = mgmtd->extractAddresses("Mgmtd");
  EXPECT_NE(std::find(addresses.begin(), addresses.end(), cluster.mgmtdAddress()), addresses.end());
}

TEST(ClusterPortsTest, PublishesKernelAssignedMgmtdAddresses) {
  ClusterConfig storageConfig;
  storageConfig.set_disable_meta(true);
  storageConfig.set_num_storage_servers(1);
  Cluster storageCluster(storageConfig);
  ASSERT_OK(storageCluster.start());
  ASSERT_TRUE(storageCluster.waitStorageNodeStatus(storageCluster.nodeIds()));

  // Keep the first cluster listening while another cluster acquires its ports.
  // Start sequentially because Cluster startup also modifies process-wide flags.
  ClusterConfig emptyConfig;
  emptyConfig.set_disable_meta(true);
  emptyConfig.set_num_storage_servers(0);
  Cluster emptyCluster(emptyConfig);
  ASSERT_OK(emptyCluster.start());

  EXPECT_NE(storageCluster.mgmtdAddress(), emptyCluster.mgmtdAddress());
  checkMgmtdAddress(storageCluster);
  checkMgmtdAddress(emptyCluster);
}

}  // namespace
}  // namespace hf3fs::testing
