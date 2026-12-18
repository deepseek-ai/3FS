#include <folly/experimental/coro/Baton.h>
#include <future>

#include "client/storage/StorageClientHelper.h"
#include "client/storage/StorageClientImpl.h"
#include "tests/lib/UnitTestFabric.h"

namespace hf3fs::storage::client {
namespace {

class DelayedRefreshMgmtdClient : public test::FakeMgmtdClient {
 public:
  DelayedRefreshMgmtdClient()
      : FakeMgmtdClient(std::make_shared<flat::RoutingInfo>()) {}

  CoTryTask<void> refreshRoutingInfo(bool force, std::string_view reason, bool async) override {
    EXPECT_FALSE(force);
    EXPECT_EQ(reason, "storage_client_retry");
    EXPECT_TRUE(async);
    ++admissions;
    if (!async) co_await release;
    co_return Void{};
  }

  folly::coro::Baton release;
  int admissions = 0;
};

class RoutingRefreshClient : public StorageClientImpl {
 public:
  RoutingRefreshClient(const Config &config, DelayedRefreshMgmtdClient &mgmtd)
      : StorageClientImpl(ClientId::random(), config, *mgmtd.asCommon()) {}

  using StorageClientImpl::sendOpsWithRetry;
};

TEST(TestStorageClientRoutingRefresh, RetryContinuesAfterAsyncRefreshAdmission) {
  StorageClient::Config config;
  config.retry().set_init_wait_time(2_ms);
  config.retry().set_max_wait_time(2_ms);
  config.retry().set_max_retry_time(1_s);
  DelayedRefreshMgmtdClient mgmtd;
  RoutingRefreshClient client(config, mgmtd);
  for (auto error : {StorageClientCode::kRoutingVersionMismatch, StorageClientCode::kTargetOffline}) {
    SCOPED_TRACE(error);
    mgmtd.admissions = 0;
    mgmtd.release.reset();
    ClientRequestContext ctx(StorageClient::MethodType::batchRead, {}, nullptr, config);
    auto io = client.createReadIO(ChainId(1), ChunkId(1, 1), 0, 0, nullptr, nullptr);
    int attempts = 0;
    auto retry = std::async(std::launch::async, [&] {
      folly::coro::blockingWait(client.sendOpsWithRetry<ReadIO>(
          ctx,
          {&io},
          [&](const auto &ops) -> CoTryTask<void> {
            ++attempts;
            for (auto op : ops) {
              if (attempts == 1)
                op->setErrorCode(Status(error));
              else
                op->setResult(IOResult(0, ChunkVer(0), ChunkVer(0)));
            }
            co_return Void{};
          },
          config.retry()));
    });
    auto status = retry.wait_for(std::chrono::seconds(1));
    mgmtd.release.post();
    retry.get();
    EXPECT_EQ(status, std::future_status::ready);
    EXPECT_EQ(mgmtd.admissions, 1);
    EXPECT_EQ(attempts, 2);
    EXPECT_TRUE(io.success());
  }
}

}  // namespace
}  // namespace hf3fs::storage::client
