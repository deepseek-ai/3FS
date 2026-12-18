#include "client/fs/Client.h"
#include "common/serde/Serde.h"
#include "tests/lib/Cluster.h"

namespace hf3fs::testing {

TEST(TestIntegration, SetupCluster) {
  ClusterConfig cfg;
  Cluster cluster(cfg);
  ASSERT_OK(cluster.start());

  ASSERT_TRUE(cluster.waitStorageNodeStatus(cluster.nodeIds()));
  ASSERT_OK(cluster.createTargetsAndChainTable());
  ASSERT_TRUE(cluster.waitStorageTargetStatus(cluster.targetIds()));
}

TEST(TestIntegration, DISABLED_ManyTargets) {
  ClusterConfig cfg;
  cfg.set_num_storage_servers(2);
  cfg.set_num_disks_per_server(32);
  Cluster cluster(cfg);
  ASSERT_OK(cluster.start());

  ASSERT_TRUE(cluster.waitStorageNodeStatus(cluster.nodeIds()));
  ASSERT_OK(
      cluster.createTargetsAndChainTable(kChainTableId, 200 /*num_targets_per_disk*/, 1 /*num_targets_per_chain*/));
  ASSERT_TRUE(cluster.waitStorageTargetStatus(cluster.targetIds()));
}

TEST(TestIntegration, BasicReadWrite) {
  ClusterConfig cfg;
  cfg.set_num_storage_servers(2);
  Cluster cluster(cfg);
  ASSERT_OK(cluster.start());

  ASSERT_TRUE(cluster.waitStorageNodeStatus(cluster.nodeIds()));
  ASSERT_OK(cluster.createTargetsAndChainTable());
  ASSERT_TRUE(cluster.waitStorageTargetStatus(cluster.targetIds()));

  auto client = cluster.createFsClient();
  auto admin = client->client_for_admin();

  {
    auto routing_info = admin.routing_info();
    XLOGF(ERR, "{}", serde::toJsonString(routing_info, true, true));

    {
      auto fileResult = folly::coro::blockingWait(client->open("test.txt", O_CREAT | O_RDWR | O_TRUNC));
      ASSERT_OK(fileResult);
      auto file = std::move(*fileResult);
      ASSERT_OK(folly::coro::blockingWait(file.write("hello", 0)));
    }
    {
      auto fileResult = folly::coro::blockingWait(client->open("test.txt", O_RDONLY));
      ASSERT_OK(fileResult);
      auto file = std::move(*fileResult);
      std::string data(1_KB, '\0');
      auto readResult = folly::coro::blockingWait(file.read(data, 0));
      ASSERT_OK(readResult);
      ASSERT_EQ(data.substr(0, *readResult), "hello");
    }
  }
}

}  // namespace hf3fs::testing
