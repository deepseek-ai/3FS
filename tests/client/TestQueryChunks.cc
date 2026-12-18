#include <folly/experimental/coro/BlockingWait.h>
#include <gtest/gtest.h>
#include <memory>
#include <string>
#include <vector>

#include "client/cli/admin/AdminEnv.h"
#include "client/cli/admin/QueryChunks.h"
#include "client/cli/common/Dispatcher.h"
#include "client/storage/StorageClientInMem.h"
#include "tests/FakeMgmtdClient.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::client::cli::tests {
namespace {

using storage::ChunkId;

class TestQueryChunks : public ::testing::Test {
 protected:
  void SetUp() override {
    client_ = std::make_shared<storage::client::StorageClientInMem>(ClientId::random(), config_, *mgmtd_);
    env_.storageClientGetter = [this] { return client_; };
    ASSERT_OK(folly::coro::blockingWait(registerQueryChunksHandler(dispatcher_)));
  }

  void write(const ChunkId &id, flat::ChainId chain = flat::ChainId{1}) {
    std::vector<uint8_t> data{'a'};
    auto io = client_->createWriteIO(chain, id, 0, data.size(), 4096, data.data(), nullptr);
    ASSERT_OK(folly::coro::blockingWait(client_->write(io, {})));
    ASSERT_OK(io.result.lengthInfo);
  }

  std::string run(Dispatcher::Args options) {
    Dispatcher::Args args{"query-chunks", "--raw"};
    args.insert(args.end(), options.begin(), options.end());
    ::testing::internal::CaptureStdout();
    auto result = folly::coro::blockingWait(dispatcher_.run(env_, args));
    auto output = ::testing::internal::GetCapturedStdout();
    EXPECT_TRUE(result) << (result ? "" : result.error().describe());
    return output;
  }

  static std::string line(const ChunkId &id, uint32_t chain = 1) { return fmt::format("{} {}\n", chain, id); }

  std::shared_ptr<hf3fs::tests::FakeMgmtdClient> mgmtd_ = std::make_shared<hf3fs::tests::FakeMgmtdClient>();
  storage::client::StorageClient::Config config_;
  std::shared_ptr<storage::client::StorageClientInMem> client_;
  AdminEnv env_;
  Dispatcher dispatcher_;
};

TEST_F(TestQueryChunks, DefaultRawRangeListsLegacyOnlyContents) {
  const auto a = ChunkId(std::string("a"));
  const auto b = ChunkId(std::string("b"));
  ASSERT_NO_FATAL_FAILURE(write(a));
  ASSERT_NO_FATAL_FAILURE(write(b));

  EXPECT_EQ(run({"--chain-id", "1"}), line(b) + line(a));
}

TEST_F(TestQueryChunks, DefaultRawRangeSharesOutputLimitAcrossEncodingRegionsPerChain) {
  const auto a = ChunkId(std::string("a"));
  const auto b = ChunkId(std::string("b"));
  const auto ordered = ChunkId(std::string("\x80", 1));
  const auto child = ordered.rangeEndForCurrentChunk();
  for (const auto &id : {a, b, ordered, child}) ASSERT_NO_FATAL_FAILURE(write(id));
  ASSERT_NO_FATAL_FAILURE(write(a, flat::ChainId{2}));
  ASSERT_NO_FATAL_FAILURE(write(ordered, flat::ChainId{2}));

  EXPECT_EQ(run({"--chain-id", "1", "2", "--batch-size", "3"}),
            line(ordered) + line(child) + line(b) + "1 ...\n" + line(ordered, 2) + line(a, 2));
}

TEST_F(TestQueryChunks, ExplicitLegacyEndExcludesOrderedIds) {
  const auto a = ChunkId(std::string("a"));
  const auto b = ChunkId(std::string("b"));
  const auto ordered = ChunkId(std::string("\x80", 1));
  for (const auto &id : {a, b, ordered}) ASSERT_NO_FATAL_FAILURE(write(id));

  EXPECT_EQ(run({"--chain-id", "1", "--end", "80"}), line(b) + line(a));
}

}  // namespace
}  // namespace hf3fs::client::cli::tests
