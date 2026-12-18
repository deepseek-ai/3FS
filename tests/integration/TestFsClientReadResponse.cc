#include <atomic>
#include <folly/experimental/coro/BlockingWait.h>
#include <memory>
#include <string>

#include "client/fs/Client.h"
#include "common/net/Server.h"
#include "common/serde/CallContext.h"
#include "common/serde/Service.h"
#include "tests/GtestHelpers.h"
#include "tests/lib/Cluster.h"

namespace hf3fs::testing {
namespace {

// Use the storage wire IDs to exercise a malformed successful response through
// the real RPC and storage client paths, without modifying a storage server.
SERDE_SERVICE(OversizedReadSerde, 3) {
  static constexpr bool kAccessControl = false;
  SERDE_SERVICE_METHOD(batchRead, 1, storage::BatchReadReq, storage::BatchReadRsp);
};

class OversizedReadService : public serde::ServiceWrapper<OversizedReadService, OversizedReadSerde> {
 public:
  CoTryTask<storage::BatchReadRsp> batchRead(serde::CallContext &, const storage::BatchReadReq &request) {
    calls.fetch_add(1);
    storage::BatchReadRsp response;
    response.tag = request.tag;
    for (const auto &io : request.payloads) {
      storage::IOResult result(io.length + 1, storage::ChunkVer{}, storage::ChunkVer{});
      // Inline transfer copies only the requested bytes into the RDMA staging
      // buffer. NONE avoids touching the extra, uninitialized staging byte when
      // the storage client checks the server-supplied checksum.
      result.allocatedBuf.data.assign(io.length + 1, 'x');
      response.results.push_back(std::move(result));
    }
    co_return response;
  }

  std::atomic<size_t> calls{0};
};

TEST(TestFsClientReadResponse, OversizedReadIsRejectedBeforeCopying) {
  using folly::coro::blockingWait;
  ClusterConfig clusterConfig;
  Cluster cluster(clusterConfig);
  ASSERT_OK(cluster.start());
  ASSERT_TRUE(cluster.waitStorageNodeStatus(cluster.nodeIds()));
  ASSERT_OK(cluster.createTargetsAndChainTable());
  ASSERT_TRUE(cluster.waitStorageTargetStatus(cluster.targetIds()));

  net::Server::Config serverConfig;
  serverConfig.groups(0).set_network_type(net::Address::RDMA);
  net::Server server(serverConfig);
  ASSERT_OK(server.setup());
  auto service = std::make_shared<OversizedReadService>();
  ASSERT_OK(server.addSerdeService(service));
  ASSERT_OK(server.start());

  client::fs::Client::Config config;
  config.set_cluster_id(std::string(Cluster::clusterId()));
  config.user_info().set_uid(flat::Uid{0});
  config.user_info().set_gid(flat::Gid{0});
  config.user_info().set_gids({});
  config.user_info().set_token(kFDBToken);
  config.mgmtd().set_mgmtd_server_addresses({cluster.mgmtdAddress()});
  // Keep automatic refresh from replacing the test's storage routing snapshot.
  config.mgmtd().set_enable_auto_refresh(false);
  config.storage().set_max_inline_read_bytes(64_KB);
  client::fs::Client client(config);
  ASSERT_OK(client.start());

  const Path path("/oversized-read-response");
  {
    auto writer = blockingWait(client.open(path, O_CREAT | O_WRONLY));
    ASSERT_OK(writer);
    ASSERT_OK(blockingWait(writer->write("data", 0)));
    ASSERT_OK(blockingWait(writer->close()));
  }
  auto reader = blockingWait(client.open(path));
  ASSERT_OK(reader);

  auto storage = client.storage_client_impl();
  ASSERT_TRUE(storage);
  auto routing = std::make_shared<flat::RoutingInfo>(*storage->getCurrentRoutingInfo()->raw());
  ++routing->routingInfoVersion;
  for (auto &[id, node] : routing->nodes) {
    if (node.type == flat::NodeType::STORAGE) node.app.serviceGroups = server.getServiceGroupInfos();
  }
  storage->setCurrentRoutingInfo(std::make_shared<client::RoutingInfo>(routing, SteadyClock::now()));

  for (bool fillZero : {false, true}) {
    SCOPED_TRACE(fillZero);
    // Spare capacity keeps the pre-fix failure from overrunning the allocation.
    std::string data(16, '!');
    data.resize(4);
    ASSERT_ERROR(blockingWait(reader->read(data, 0, fillZero)), StatusCode::kInvalidFormat);
    EXPECT_EQ(data, "!!!!");
  }
  EXPECT_EQ(service->calls.load(), 2);
  ASSERT_OK(blockingWait(reader->close()));
}

}  // namespace
}  // namespace hf3fs::testing
