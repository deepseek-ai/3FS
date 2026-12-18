#include <array>
#include <fcntl.h>
#include <folly/executors/CPUThreadPoolExecutor.h>
#include <folly/executors/ManualExecutor.h>
#include <gtest/gtest.h>
#include <stdexcept>
#include <vector>

#include "client/meta/StatCoalescer.h"
#include "common/monitor/Monitor.h"

namespace hf3fs::meta::client::tests {
namespace {

StatReq request() { return StatReq(UserInfo{}, PathAt(InodeId::root(), Path("file")), AtFlags{}); }

Inode inode(uint64_t version) { return Inode(InodeId(version), InodeData{File{}}); }

auto start(StatCoalescer &coalescer, folly::ManualExecutor &executor, StatReq req, StatCoalescer::Read read) {
  // Drive tasks to their suspended batons, without sleeps or timing assumptions.
  auto future = coalescer.stat(std::move(req), std::move(read)).scheduleOn(&executor).start();
  executor.drain();
  return future;
}

TEST(StatCoalescer, LateReadersUseFreshBatch) {
  StatCoalescer coalescer;
  folly::ManualExecutor executor;
  std::array<folly::coro::Baton, 3> replies;
  size_t calls = 0;
  uint64_t version = 1;
  auto read = [&](StatReq &) -> CoTryTask<Inode> {
    const auto call = calls++;
    const auto snapshot = version;
    co_await replies.at(call);
    co_return inode(snapshot);
  };

  auto first = start(coalescer, executor, request(), read);
  ASSERT_EQ(calls, 1);
  // An external write completes AFTER Q1 read its snapshot, BEFORE these reads.
  version = 2;
  std::vector<folly::SemiFuture<Result<Inode>>> pending;
  for (int i = 0; i < 32; ++i) {
    pending.push_back(start(coalescer, executor, request(), read));
  }
  EXPECT_EQ(calls, 1);
  replies[0].post();
  executor.drain();
  EXPECT_EQ(calls, 2);
  EXPECT_EQ(std::move(first).get().value().id, InodeId(1));

  // Q2 is sealed: a later reader must use Q3, even though Q2 hasn't replied.
  version = 3;
  auto third = start(coalescer, executor, request(), read);
  EXPECT_EQ(calls, 2);
  replies[1].post();
  executor.drain();
  EXPECT_EQ(calls, 3);
  for (auto &future : pending) {
    EXPECT_EQ(std::move(future).get().value().id, InodeId(2));
  }
  replies[2].post();
  executor.drain();
  EXPECT_EQ(std::move(third).get().value().id, InodeId(3));

  // No cache of completed results.
  auto fresh = start(coalescer, executor, request(), [](StatReq &) -> CoTryTask<Inode> { co_return inode(4); });
  EXPECT_EQ(std::move(fresh).get().value().id, InodeId(4));
}

TEST(StatCoalescer, QueryIdentityIsNotMixed) {
  StatCoalescer coalescer;
  folly::ManualExecutor executor;
  folly::coro::Baton release;
  size_t calls = 0;
  auto read = [&](StatReq &) -> CoTryTask<Inode> {
    ++calls;
    co_await release;
    co_return inode(1);
  };
  std::vector<StatReq> requests(8, request());
  requests[1].user.uid = flat::Uid(1);
  requests[2].user.gid = flat::Gid(1);
  requests[3].user.groups = {flat::Gid(1)};
  requests[4].user.token = "different-token";
  requests[5].path = PathAt(InodeId(42));
  requests[6].path.path = Path("other");
  requests[7].flags = AtFlags(AT_SYMLINK_NOFOLLOW);
  std::vector<folly::SemiFuture<Result<Inode>>> futures;
  for (auto &req : requests) {
    futures.push_back(start(coalescer, executor, req, read));
  }
  EXPECT_EQ(calls, requests.size());
  release.post();
  executor.drain();
  for (auto &future : futures) {
    EXPECT_TRUE(std::move(future).get().hasValue());
  }
}

TEST(StatCoalescer, ErrorsAndExceptionsReleaseNextBatch) {
  for (bool throwException : {false, true}) {
    StatCoalescer coalescer;
    folly::ManualExecutor executor;
    folly::coro::Baton release;
    auto first = start(coalescer, executor, request(), [&](StatReq &) -> CoTryTask<Inode> {
      co_await release;
      co_return inode(1);
    });
    // A synchronously throwing callback also must publish a terminal result.
    auto failure = [throwException](StatReq &) -> CoTryTask<Inode> {
      if (throwException) {
        throw std::runtime_error("injected");
      }
      return []() -> CoTryTask<Inode> { co_return makeError(MetaCode::kNotFound); }();
    };
    auto second = start(coalescer, executor, request(), failure);
    auto follower = start(coalescer, executor, request(), failure);
    release.post();
    executor.drain();
    EXPECT_TRUE(std::move(first).get().hasValue());
    if (throwException) {
      EXPECT_THROW(std::move(second).get(), std::runtime_error);
      EXPECT_THROW(std::move(follower).get(), std::runtime_error);
    } else {
      EXPECT_EQ(std::move(second).get().error().code(), MetaCode::kNotFound);
      EXPECT_EQ(std::move(follower).get().error().code(), MetaCode::kNotFound);
    }
    auto next = start(coalescer, executor, request(), [](StatReq &) -> CoTryTask<Inode> { co_return inode(3); });
    EXPECT_TRUE(std::move(next).get().hasValue());
  }
}

TEST(StatCoalescer, CancellationDoesNotStrandBatch) {
  StatCoalescer coalescer;
  folly::ManualExecutor executor;
  folly::coro::Baton releaseFirst;
  folly::coro::Baton releaseSecond;
  CancellationSource firstCancellation;
  CancellationSource secondCancellation;
  auto firstRead = [&](StatReq &) -> CoTryTask<Inode> {
    co_await releaseFirst;
    co_return inode(1);
  };
  auto secondRead = [&](StatReq &) -> CoTryTask<Inode> {
    auto token = co_await folly::coro::co_current_cancellation_token;
    EXPECT_FALSE(token.isCancellationRequested());
    co_await releaseSecond;
    co_return inode(2);
  };
  auto first = folly::coro::co_withCancellation(firstCancellation.getToken(), coalescer.stat(request(), firstRead))
                   .scheduleOn(&executor)
                   .start();
  auto second = folly::coro::co_withCancellation(secondCancellation.getToken(), coalescer.stat(request(), secondRead))
                    .scheduleOn(&executor)
                    .start();
  auto follower = start(coalescer, executor, request(), secondRead);
  firstCancellation.requestCancellation();
  secondCancellation.requestCancellation();
  releaseFirst.post();
  executor.drain();
  releaseSecond.post();
  executor.drain();
  EXPECT_EQ(std::move(first).get().value().id, InodeId(1));
  EXPECT_EQ(std::move(second).get().value().id, InodeId(2));
  EXPECT_EQ(std::move(follower).get().value().id, InodeId(2));
}

TEST(StatCoalescer, ConcurrentCompletionAndAdmission) {
  StatCoalescer coalescer;
  folly::CPUThreadPoolExecutor executor(8);
  std::vector<folly::SemiFuture<Result<Inode>>> futures;
  for (size_t i = 0; i < 1000; ++i) {
    futures.push_back(coalescer.stat(request(), [](StatReq &) -> CoTryTask<Inode> { co_return inode(7); })
                          .scheduleOn(&executor)
                          .start());
  }
  for (auto &future : futures) {
    EXPECT_EQ(std::move(future).get().value().id, InodeId(7));
  }
}

TEST(StatCoalescer, MetricsCountSavedQueriesByOperationAndInodeType) {
  auto &collector = monitor::Monitor::getDefaultInstance().getCollector();
  for (bool byPath : {false, true}) {
    for (int kind = 0; kind < 5; ++kind) {
      SCOPED_TRACE(::testing::Message() << "byPath=" << byPath << " kind=" << kind);
      std::vector<monitor::Sample> samples;
      collector.collectAll(0, samples, false);  // Drain earlier tests/iterations.
      samples.clear();
      StatCoalescer coalescer;
      folly::ManualExecutor executor;
      folly::coro::Baton release;
      auto req = request();
      if (!byPath) req.path.path.reset();
      auto read = [&](StatReq &) -> CoTryTask<Inode> {
        co_await release;
        if (kind == 4) throw std::runtime_error("injected");
        if (kind == 3) co_return makeError(MetaCode::kNotFound);
        if (kind == 2) co_return Inode(InodeId(1), InodeData{Symlink{}});
        if (kind == 1) co_return Inode(InodeId(1), InodeData{Directory{}});
        co_return inode(1);
      };
      auto first = start(coalescer, executor, req, read);
      auto nextLeader = start(coalescer, executor, req, read);
      auto follower = start(coalescer, executor, req, read);
      release.post();
      executor.drain();
      for (auto *future : {&first, &nextLeader, &follower}) {
        if (kind == 4) {
          EXPECT_THROW(std::move(*future).get(), std::runtime_error);
        } else {
          EXPECT_EQ(std::move(*future).get().hasError(), kind == 3);
        }
      }
      collector.collectAll(0, samples, false);
      const std::string type = kind == 0 ? "file" : kind == 1 ? "dir" : kind == 2 ? "symlink" : "unknown";
      auto count = [&](const std::string &metric) {
        int64_t total = 0;
        for (const auto &sample : samples) {
          if (sample.name != "meta_client.stat_coalesce." + metric || !sample.isNumber() || sample.number() == 0)
            continue;
          EXPECT_EQ(sample.tags.asMap().at("io"), byPath ? "lookup" : "getattr");
          EXPECT_EQ(sample.tags.asMap().at("tag"), type);
          total += sample.number();
        }
        return total;
      };
      EXPECT_EQ(count("requests"), 3);
      EXPECT_EQ(count("queries"), 2);
      EXPECT_EQ(count("merged"), 1);  // The pending leader is NOT a saved query.

      // A fresh request after completion has no in-flight result to reuse.
      auto fresh = start(coalescer, executor, req, read);
      if (kind == 4) {
        EXPECT_THROW(std::move(fresh).get(), std::runtime_error);
      } else {
        EXPECT_EQ(std::move(fresh).get().hasError(), kind == 3);
      }
      samples.clear();
      collector.collectAll(0, samples, false);
      EXPECT_EQ(count("requests"), 1);
      EXPECT_EQ(count("queries"), 1);
      EXPECT_EQ(count("merged"), 0);
    }
  }
}

}  // namespace
}  // namespace hf3fs::meta::client::tests
