#include <array>
#include <chrono>
#include <folly/experimental/coro/BlockingWait.h>
#include <functional>
#include <future>
#include <thread>

#include "analytics/StructuredTraceLog.h"
#include "client/kvcache/prefix/KvCachePrefixCheck.h"
#include "gc_worker/protocol/EventLog.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::kvcache {
namespace {

using folly::coro::blockingWait;
using Checker = KvCachePrefixCheck;
using Event = gc_worker::server::GcWorkerEventTrace;
using Replies = std::vector<KvCachePrefixIndex::ReadResult>;

class KvCachePrefixCheckTest : public ::testing::Test {
 protected:
  void selectPath(const std::string &keys) {
    ASSERT_EQ(keys.size(), path.size());
    replies.clear();
    for (uint32_t i = 0; i < path.size(); ++i) {
      const auto key = keys.substr(0, i + 1);
      path[i].key = KvBlobKey(key, keys.substr(0, 1), i);
      KvBlobReadRsp rsp;
      rsp.meta.root = path[i].key.root;
      rsp.meta.depth = i;
      if (i) rsp.meta.parentKey = path[i - 1].key.key;
      rsp.meta.etag = storage::ETag(key);
      rsp.meta.length = rsp.dataLength = 128;
      replies.emplace_back(std::optional{std::move(rsp)});
    }
  }

  void SetUp() override {
    selectPath("ABC");
    openChecker();
  }

  void openChecker(size_t maxBlocks = Checker::Options{}.maxBlocks) {
    auto backend = [this](Checker::Batch requests, bool metaOnly, Checker::Timeout) -> CoTask<Replies> {
      Replies snapshot;
      for (const auto &req : requests) {
        if (req.key.depth >= replies.size()) {
          ADD_FAILURE() << "unexpected depth " << req.key.depth;
          co_return Replies{};
        }
        snapshot.push_back(replies[req.key.depth]);
      }
      if (metaOnly) {
        ++metadataCalls;
        metadataKeys += requests.size();
        for (auto &r : snapshot) {
          if (r && *r) (*r)->dataLength = 0;
        }
      } else {
        ++dataCalls;
        dataKeys += requests.size();
      }
      if (afterSnapshot) afterSnapshot();
      co_return snapshot;
    };
    auto opened = Checker::open(std::move(backend),
                                "kv",
                                {.traceDir = dir.path().string(),
                                 .pollInterval = std::chrono::milliseconds(5),
                                 .missTtl = std::chrono::minutes(1),
                                 .maxBlocks = maxBlocks});
    ASSERT_OK(opened);
    checker = std::move(*opened);
  }

  Result<size_t> check() { return blockingWait(checker->check(path)); }
  Result<size_t> read() { return blockingWait(checker->read(path)); }

  // Deliver a real trace from another thread while the backend holds a
  // pre-delete snapshot. Bound the wait in case the checker holds its lock.
  Result<size_t> deleteDuring(auto lookup) {
    std::future<void> gc;
    afterSnapshot = [&] {
      gc = std::async(std::launch::async, [this] {
        emitDelete("AB");
        ASSERT_OK(checker->poll());
      });
      EXPECT_EQ(gc.wait_for(std::chrono::seconds(5)), std::future_status::ready);
    };
    auto result = lookup();
    afterSnapshot = {};
    EXPECT_TRUE(gc.valid());
    if (gc.valid()) gc.get();
    return result;
  }

  void emitDelete(const std::string &version, const std::string &table = "kv") {
    using Log = analytics::StructuredTraceLog<Event>;
    Log::Config config;
    config.set_enabled(true);
    config.set_trace_file_dir(Path{dir.path().string()} / std::to_string(file++));
    Log log(config);
    ASSERT_TRUE(log.open());
    log.append(Event{.blobId = blobKeyToChunkId(makePhysicalKey(table, "AB")), .numDeleted = 1, .etag = version});
    log.close();
  }

  std::array<KvBlobReadReq, 3> path;
  Replies replies;
  size_t metadataCalls = 0, metadataKeys = 0, dataCalls = 0, dataKeys = 0, file = 0;
  std::function<void()> afterSnapshot;
  folly::test::TemporaryDirectory dir;
  std::unique_ptr<Checker> checker;
};

TEST_F(KvCachePrefixCheckTest, WatcherPrunesWithoutAnotherMetadataCallAndIgnoresReplays) {
  ASSERT_RESULT_EQ(3u, check());
  ASSERT_RESULT_EQ(3u, check());
  ASSERT_EQ(metadataCalls, 1u);

  // The middle block has been rewritten. Replaying the old version must leave it live.
  (*replies[1])->meta.etag = storage::ETag("new");
  ASSERT_RESULT_EQ(1u, blockingWait(checker->read(path)));
  ASSERT_RESULT_EQ(3u, check());
  emitDelete("AB");
  emitDelete("AB");
  ASSERT_RESULT_EQ(0u, checker->poll());
  ASSERT_RESULT_EQ(3u, check());
  ASSERT_EQ(metadataCalls, 2u);

  replies[1] = std::optional<KvBlobReadRsp>{};
  emitDelete("new");
  // Only the background watcher can deliver this event.
  auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (std::chrono::steady_clock::now() < deadline) {
    auto n = check();
    ASSERT_OK(n);
    if (*n == 1) break;
    ASSERT_EQ(*n, 3u);
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  ASSERT_RESULT_EQ(1u, check());
  EXPECT_EQ(metadataCalls, 2u);
}

TEST_F(KvCachePrefixCheckTest, FullReadRepairsLostNotificationAtFirstGap) {
  ASSERT_RESULT_EQ(3u, check());
  replies[1] = std::optional<KvBlobReadRsp>{};
  ASSERT_RESULT_EQ(3u, check());
  ASSERT_RESULT_EQ(1u, blockingWait(checker->read(path)));
  ASSERT_RESULT_EQ(1u, check());
  EXPECT_EQ(metadataCalls, 1u);
  EXPECT_EQ(dataCalls, 1u);
}

TEST_F(KvCachePrefixCheckTest, DeleteFencesUnpublishedMetadata) {
  // Deliver the deletion after storage took its snapshot but before CHECK receives it.
  afterSnapshot = [&] {
    replies[1] = std::optional<KvBlobReadRsp>{};
    emitDelete("AB");
    ASSERT_OK(checker->poll());
  };
  ASSERT_RESULT_EQ(0u, check());
  afterSnapshot = {};
  ASSERT_RESULT_EQ(1u, check());
  EXPECT_EQ(metadataCalls, 2u);
}

TEST_F(KvCachePrefixCheckTest, UnrelatedAndStaleDeletesDoNotCancelColdLookup) {
  afterSnapshot = [&] {
    emitDelete("AB", "other");
    emitDelete("old");
    ASSERT_OK(checker->poll());
  };
  ASSERT_RESULT_EQ(3u, check());
  EXPECT_EQ(metadataCalls, 1u);
}

TEST_F(KvCachePrefixCheckTest, LateMissCannotInvalidateNewerPublication) {
  auto replacement = replies[1];
  replies[1] = std::optional<KvBlobReadRsp>{};
  bool nested = false;
  afterSnapshot = [&] {
    if (nested) return;
    nested = true;
    replies[1] = replacement;
    ASSERT_RESULT_EQ(3u, check());
  };
  ASSERT_RESULT_EQ(3u, check());
  ASSERT_RESULT_EQ(3u, check());
  EXPECT_EQ(metadataCalls, 2u);
}

TEST_F(KvCachePrefixCheckTest, AppendsOnlySuffixAndValidatesItsBoundary) {
  ASSERT_RESULT_EQ(2u, blockingWait(checker->check(std::span(path).first(2))));
  (*replies[2])->meta.parentKey = "AX";
  ASSERT_ERROR(check(), StatusCode::kInvalidArg);
  (*replies[2])->meta.parentKey = "AB";
  (*replies[2])->meta.depth = 0;
  ASSERT_ERROR(check(), StatusCode::kInvalidArg);
  (*replies[2])->meta.depth = 2;
  ASSERT_RESULT_EQ(3u, check());
  EXPECT_EQ(metadataKeys, 2u + 1 + 1 + 1);
}

TEST_F(KvCachePrefixCheckTest, DeleteFencesUnpublishedSuffix) {
  ASSERT_RESULT_EQ(1u, blockingWait(checker->check(std::span(path).first(1))));
  ASSERT_RESULT_EQ(1u, deleteDuring([&] { return check(); }));
  EXPECT_EQ(metadataKeys, 3u);
  replies[1] = std::optional<KvBlobReadRsp>{};
  ASSERT_RESULT_EQ(1u, check());
}

TEST_F(KvCachePrefixCheckTest, DeleteOfParentCancelsSuffixFill) {
  ASSERT_RESULT_EQ(2u, blockingWait(checker->check(std::span(path).first(2))));
  ASSERT_RESULT_EQ(1u, deleteDuring([&] { return check(); }));
  ASSERT_RESULT_EQ(1u, check());
  EXPECT_EQ(metadataKeys, 3u);
}

TEST_F(KvCachePrefixCheckTest, DeleteDuringRepeatedReadTruncatesInFlightPlan) {
  ASSERT_RESULT_EQ(3u, read());
  ASSERT_RESULT_EQ(1u, deleteDuring([&] { return read(); }));
  ASSERT_RESULT_EQ(1u, read());
  EXPECT_EQ(metadataCalls, 1u);
  EXPECT_EQ(dataCalls, 3u);
}

TEST_F(KvCachePrefixCheckTest, SwitchesBranchesAndRechecksVersionsAndLengths) {
  // Reuse the request array, including when switching back to a previous branch.
  for (auto keys : {"ABC", "ABD", "AXY", "ABC", "ABD", "AXY"}) {
    selectPath(keys);
    ASSERT_RESULT_EQ(3u, read());
  }
  ASSERT_EQ(metadataKeys, 3u + 1 + 2);
  (*replies[1])->dataLength = 127;
  ASSERT_RESULT_EQ(1u, read());
  (*replies[1])->dataLength = 128;
  ASSERT_RESULT_EQ(3u, read());
  EXPECT_EQ(metadataKeys, 6u);
  (*replies[1])->meta.etag = storage::ETag("new");
  ASSERT_RESULT_EQ(1u, read());
  ASSERT_RESULT_EQ(3u, read());
  selectPath("ABC");
  ASSERT_RESULT_EQ(3u, read());
  EXPECT_EQ(metadataKeys, 8u);
}

TEST_F(KvCachePrefixCheckTest, MatchingLeafCannotReuseAPlanAcrossDifferentParents) {
  selectPath("AXY");
  ASSERT_RESULT_EQ(3u, read());
  selectPath("ABC");
  ASSERT_RESULT_EQ(3u, read());
  selectPath("AXY");
  path[2].key.key = "ABC";
  ASSERT_RESULT_EQ(2u, read());
  EXPECT_EQ(dataKeys, 3u + 3 + 2);
  selectPath("ABC");
  ASSERT_RESULT_EQ(3u, read());
  EXPECT_EQ(metadataKeys, 5u);
}

TEST_F(KvCachePrefixCheckTest, CapacityResetKeepsPathsConnected) {
  openChecker(3);
  for (auto keys : {"ABC", "ABD", "ABC"}) {
    selectPath(keys);
    ASSERT_RESULT_EQ(3u, read());
    ASSERT_RESULT_EQ(3u, read());
  }
}

TEST_F(KvCachePrefixCheckTest, RejectsMalformedPathsAndPropagatesMetadataErrors) {
  path[1].key.root = "other";
  ASSERT_ERROR(check(), StatusCode::kInvalidArg);
  path[1].key.root = "A";
  ASSERT_ERROR(blockingWait(checker->check(std::span(path).subspan(1))), StatusCode::kInvalidArg);
  ASSERT_EQ(metadataCalls, 0u);
  (*replies[1])->meta.parentKey = "other";
  ASSERT_ERROR(check(), StatusCode::kInvalidArg);
  replies[1] = makeError(StorageClientCode::kTimeout, "metadata timeout");
  ASSERT_ERROR(check(), StorageClientCode::kTimeout);
}

}  // namespace
}  // namespace hf3fs::kvcache
