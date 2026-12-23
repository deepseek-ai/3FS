#include <cstdint>
#include <folly/FileUtil.h>
#include <folly/experimental/TestUtil.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <gtest/gtest.h>
#include <limits>
#include <memory>
#include <string>
#include <utility>

#include "client/cli/admin/AdminEnv.h"
#include "client/cli/admin/Sync.h"
#include "client/cli/common/Dispatcher.h"
#include "client/meta/MetaClientImpl.h"
#include "stubs/MetaService/MockMetaServiceStub.h"
#include "tests/FakeMgmtdClient.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::client::cli::tests {
namespace {
using meta::client::MetaClientImpl;

struct SyncService : meta::DummyMetaServiceStub {
  CoTryTask<meta::SyncRsp> sync(const meta::SyncReq &req) override {
    if (req.inode == meta::InodeId(42)) co_return makeError(MetaCode::kNotFound);
    meta::Inode inode(req.inode, meta::InodeData{meta::File{}});
    inode.asFile().length = std::numeric_limits<uint64_t>::max();
    co_return meta::SyncRsp(std::move(inode));
  }
};

TEST(TestForceSync, PrintsNegativeErrorsAndUnsignedLengthsInOrder) {
  auto holder = std::make_shared<meta::MockMetaStubHolder>();
  holder->setStub(std::make_unique<SyncService>());
  auto factory = std::make_unique<MetaClientImpl::StubFactory>(stubs::StubMockContext<meta::IMetaServiceStub>{holder});
  MetaClientImpl::Config config;
  auto client = std::make_shared<MetaClientImpl>(ClientId::random(),
                                                 config,
                                                 std::move(factory),
                                                 hf3fs::tests::FakeMgmtdClient::create(),
                                                 nullptr,
                                                 false);
  AdminEnv env;
  env.metaClientGetter = [client] { return client; };
  Dispatcher dispatcher;
  ASSERT_OK(folly::coro::blockingWait(registerSyncHandler(dispatcher)));

  folly::test::TemporaryFile file;
  auto path = file.path().string();
  ASSERT_TRUE(folly::writeFile(std::string("42\n43\n"), path.c_str()));
  auto result = folly::coro::blockingWait(dispatcher.run(env, {"force-sync", path, "--inodes"}));
  ASSERT_OK(result);
  ASSERT_EQ(result->size(), 2);
  EXPECT_EQ(result->at(0), (Dispatcher::OutputRow{meta::InodeId(42).toHexString(), "-3000"}));
  EXPECT_EQ(result->at(1), (Dispatcher::OutputRow{meta::InodeId(43).toHexString(), "18446744073709551615"}));
}
}  // namespace
}  // namespace hf3fs::client::cli::tests
