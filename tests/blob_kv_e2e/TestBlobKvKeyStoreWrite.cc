#include <string>

#include "tests/blob_kv_e2e/BlobKvE2EFixture.h"

namespace hf3fs::testing {
using namespace hf3fs::blob_kv;

using BlobKvKeyStoreWriteTest = BlobKvE2EFixture;

TEST_F(BlobKvKeyStoreWriteTest, SuccessReportsInstalledEtag) {
  const auto id = makeMetaChunkId(table_, "installed");
  const std::string data = "value";
  KeyStore::WriteOp op{.chunkId = id, .data = bytes(data), .failIfExists = true};
  ASSERT_OK(folly::coro::blockingWait(keys().batchWrite(table_, {&op, 1}, {}, Deadline::infinite())));
  ASSERT_TRUE(op.result.isOK()) << op.result.describe();
  auto current = readRecord(id);
  ASSERT_OK(current);
  ASSERT_TRUE(current->found);
  EXPECT_EQ(op.resultEtag, current->etag);

  // A rejected write reports the revision that blocked it.
  KeyStore::WriteOp again{.chunkId = id, .data = bytes(data), .failIfExists = true};
  ASSERT_OK(folly::coro::blockingWait(keys().batchWrite(table_, {&again, 1}, {}, Deadline::infinite())));
  EXPECT_EQ(again.result.code(), StorageClientCode::kChunkAlreadyExists);
  EXPECT_EQ(again.resultEtag, current->etag);
}

// A lost response followed by a storage retry that conflicts with the write's own revision is a commit.
TEST_F(BlobKvKeyStoreWriteTest, ReplayedCommitIsReported) {
  for (bool cas : {false, true}) {
    SCOPED_TRACE(cas);
    // Creates are exercised on a Pending ID, as Allocation creates are.
    const auto id = cas ? makeMetaChunkId(table_, "replayed-cas") : makePendingChunkId(table_, Uuid::random());
    ETag expected;
    if (cas) {
      ASSERT_OK(writeRecord(id, "original"));
      auto before = readRecord(id);
      ASSERT_OK(before);
      expected = before->etag;
    }
    const std::string data = "data";
    KeyStore::WriteOp op{.chunkId = id, .data = bytes(data), .expectedTag = expected, .failIfExists = !cas};
    keys().TEST_setAfterStorageWrite([&](std::span<storage::client::UpdateOp> writes) {
      ASSERT_TRUE(writes.front().success());
      reportAsReplayed(writes.front(),
                       cas ? StorageClientCode::kChunkETagMismatch : StorageClientCode::kChunkAlreadyExists,
                       writes.front().desiredTag);
    });
    takeReplayedCommits(cas ? "meta" : "pending");
    ASSERT_OK(folly::coro::blockingWait(keys().batchWrite(table_, {&op, 1}, {}, Deadline::infinite())));
    keys().TEST_setAfterStorageWrite({});
    ASSERT_TRUE(op.result.isOK()) << op.result.describe();
    EXPECT_EQ(takeReplayedCommits(cas ? "meta" : "pending"), 1);
    auto current = readRecord(id);
    ASSERT_OK(current);
    EXPECT_EQ(op.resultEtag, current->etag);
  }
}

// A conflict against another revision stays a condition failure.
TEST_F(BlobKvKeyStoreWriteTest, ForeignConflictIsNotReplay) {
  const auto id = makeMetaChunkId(table_, "foreign-conflict");
  const std::string data = "data";
  const ETag foreign = Uuid::random().asString();
  KeyStore::WriteOp op{.chunkId = id, .data = bytes(data), .failIfExists = true};
  keys().TEST_setAfterStorageWrite([&](std::span<storage::client::UpdateOp> writes) {
    reportAsReplayed(writes.front(), StorageClientCode::kChunkAlreadyExists, foreign);
  });
  takeReplayedCommits("meta");
  ASSERT_OK(folly::coro::blockingWait(keys().batchWrite(table_, {&op, 1}, {}, Deadline::infinite())));
  EXPECT_EQ(op.result.code(), StorageClientCode::kChunkAlreadyExists);
  EXPECT_EQ(op.resultEtag, foreign);
  EXPECT_EQ(takeReplayedCommits("meta"), 0);
}

}  // namespace hf3fs::testing
