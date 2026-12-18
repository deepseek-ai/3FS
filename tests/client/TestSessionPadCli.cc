#include <folly/experimental/coro/BlockingWait.h>
#include <gtest/gtest.h>

#include "client/cli/admin/AdminEnv.h"
#include "client/cli/admin/SessionPad.h"
#include "client/cli/common/Dispatcher.h"
#include "common/kv/mem/MemKVEngine.h"
#include "meta/store/FileSession.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::client::cli::tests {
namespace {
using meta::server::FileSession;
class TestSessionPadCli : public ::testing::Test {
 protected:
  void SetUp() override {
    env.kvEngineGetter = [&] { return engine; };
    ASSERT_OK(folly::coro::blockingWait(registerSessionPadHandler(dispatcher)));
  }
  auto run(Dispatcher::Args args) { return folly::coro::blockingWait(dispatcher.run(env, args)); }
  auto get(std::string key) { return folly::coro::blockingWait(engine->createReadonlyTransaction()->get(key)); }
  std::shared_ptr<kv::MemKVEngine> engine = std::make_shared<kv::MemKVEngine>();
  AdminEnv env;
  Dispatcher dispatcher;
};

TEST_F(TestSessionPadCli, SelectionAndValidation) {
  auto preview = run({"session-pad", "--boundaries", "3", "--dry-run"});
  ASSERT_OK(preview);
  ASSERT_EQ(preview->size(), 5u);
  EXPECT_EQ((*preview)[1][0], "0");
  EXPECT_EQ((*preview)[1][4], "640");
  EXPECT_EQ(preview->back()[2], "31457280");
  EXPECT_EQ(preview->back()[4], "1920");
  ASSERT_OK(run({"session-pad", "--shard", "0", "--bytes", "200MB", "--dry-run"}));
  EXPECT_EQ((*preview)[2][0], "85");
  EXPECT_EQ((*preview)[3][0], "170");
  EXPECT_FALSE(get(FileSession::paddingKey(0, 0))->has_value());
  for (auto args : std::vector<Dispatcher::Args>{{"session-pad"},
                                                 {"session-pad", "--clear", "--bytes", "invalid"},
                                                 {"session-pad", "--clear", "--bytes", "10MB"},
                                                 {"session-pad", "--shard", "0", "--bytes", "209715201"},
                                                 {"session-pad", "--boundaries", "0"},
                                                 {"session-pad", "--boundaries", "257"},
                                                 {"session-pad", "--shard", "256"},
                                                 {"session-pad", "--shard", "1", "--boundaries", "2"},
                                                 {"session-pad", "--shard", "1", "--bytes", "0"}}) {
    EXPECT_FALSE(run(args));
  }
}

TEST_F(TestSessionPadCli, PaddingIsInvisibleAndClearPreservesSessions) {
  // Include both edge shards and verify the predecessor never sees padding either.
  for (size_t shard = 0; shard < FileSession::kShard; ++shard) {
    auto session = FileSession::create(meta::InodeId(4096 + shard), ClientId::zero(), Uuid::random());
    auto txn = engine->createReadWriteTransaction();
    ASSERT_OK(folly::coro::blockingWait(session.store(*txn)));
    ASSERT_OK(folly::coro::blockingWait(txn->commit()));
  }
  ASSERT_OK(run({"session-pad", "--boundaries", "256", "--bytes", "17"}));
  for (size_t shard = 0; shard < FileSession::kShard; ++shard) {
    auto txn = engine->createReadonlyTransaction();
    auto page = folly::coro::blockingWait(FileSession::scanPage(*txn, shard, std::nullopt, 1));
    ASSERT_OK(page);
    ASSERT_EQ(page->sessions.size(), 1u);
    EXPECT_EQ(page->sessions[0].inodeId, meta::InodeId(4096 + shard));
    auto padding = get(FileSession::paddingKey(shard, 0));
    ASSERT_OK(padding);
    ASSERT_TRUE(padding->has_value());
    EXPECT_EQ((**padding).size(), 17u);
  }
  ASSERT_OK(run({"session-pad", "--clear", "--shard", "0"}));
  EXPECT_FALSE(get(FileSession::paddingKey(0, 0))->has_value());
  EXPECT_TRUE(get(FileSession::paddingKey(1, 0))->has_value());
  ASSERT_OK(run({"session-pad", "--clear"}));
  ASSERT_OK(run({"session-pad", "--clear"}));
  for (size_t shard = 0; shard < FileSession::kShard; ++shard) {
    EXPECT_FALSE(get(FileSession::paddingKey(shard, 0))->has_value());
    auto txn = engine->createReadonlyTransaction();
    auto sessions = folly::coro::blockingWait(FileSession::list(*txn, meta::InodeId(4096 + shard), true));
    ASSERT_OK(sessions);
    EXPECT_EQ(sessions->size(), 1u);
  }
}

TEST_F(TestSessionPadCli, InvalidPaddingShard) {
  EXPECT_DEATH(FileSession::paddingPrefix(256), "Invalid padding shard");
  EXPECT_DEATH(FileSession::paddingKey(300, 0), "Invalid padding shard");
}

TEST_F(TestSessionPadCli, MultipleBatchesAndRepeatFill) {
  ASSERT_OK(run({"session-pad", "--shard", "255", "--bytes", "1048577"}));
  for (uint32_t i = 0; i < 64; ++i) {
    auto value = get(FileSession::paddingKey(255, i));
    ASSERT_OK(value);
    ASSERT_TRUE(value->has_value());
    EXPECT_EQ((**value).size(), 16384u);
  }
  auto tail = get(FileSession::paddingKey(255, 64));
  ASSERT_OK(tail);
  ASSERT_TRUE(tail->has_value());
  EXPECT_EQ((**tail).size(), 1u);
  ASSERT_OK(run({"session-pad", "--shard", "255", "--bytes", "17"}));
  auto first = get(FileSession::paddingKey(255, 0));
  ASSERT_OK(first);
  ASSERT_TRUE(first->has_value());
  EXPECT_EQ((**first).size(), 17u);
  EXPECT_TRUE(get(FileSession::paddingKey(255, 64))->has_value());
  ASSERT_OK(run({"session-pad", "--clear", "--shard", "255"}));
  EXPECT_FALSE(get(FileSession::paddingKey(255, 64))->has_value());
}
}  // namespace
}  // namespace hf3fs::client::cli::tests
