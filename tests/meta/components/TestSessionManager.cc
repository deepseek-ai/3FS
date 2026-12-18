#include <algorithm>
#include <chrono>
#include <fcntl.h>
#include <fmt/core.h>
#include <folly/Random.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/GtestHelpers.h>
#include <folly/experimental/coro/Sleep.h>
#include <folly/logging/xlog.h>
#include <gtest/gtest-param-test.h>
#include <limits>
#include <map>
#include <memory>
#include <vector>

#include "client/mgmtd/ICommonMgmtdClient.h"
#include "client/storage/StorageClient.h"
#include "common/app/ClientId.h"
#include "common/utils/Coroutine.h"
#include "common/utils/Result.h"
#include "common/utils/UtcTime.h"
#include "common/utils/Uuid.h"
#include "fbs/meta/Common.h"
#include "fbs/meta/Schema.h"
#include "gtest/gtest.h"
#include "meta/components/GcManager.h"
#include "meta/components/SessionManager.h"
#include "meta/store/FileSession.h"
#include "tests/GtestHelpers.h"
#include "tests/meta/MetaTestBase.h"

namespace hf3fs::meta::server {

// A cleanup pass scans all FileSession::kShard shards one transaction at a time, so on a loaded
// FDB it can take seconds after the sessions become dead. Poll instead of a fixed sleep.
#define CO_WAIT_SESSION_CNTS(val)                                  \
  do {                                                             \
    const size_t expected = (val);                                 \
    auto deadline = SteadyClock::now() + std::chrono::seconds(60); \
    while (true) {                                                 \
      GET_SESSION_CNTS(actual);                                    \
      if (actual == expected || SteadyClock::now() > deadline) {   \
        CO_ASSERT_EQ(actual, expected);                            \
        break;                                                     \
      }                                                            \
      co_await folly::coro::sleep(std::chrono::milliseconds(100)); \
    }                                                              \
  } while (0)

template <typename KV>
class TestSessionManager : public MetaTestBase<KV> {};

using KVTypes = ::testing::Types<mem::MemKV, fdb::DB>;
TYPED_TEST_SUITE(TestSessionManager, KVTypes);

TYPED_TEST(TestSessionManager, basic) {
  // for (size_t i = 0; i < 10; i++) {
  //   auto client = Uuid::random();
  //   auto session = Uuid::random();
  //   auto key = FileSession::packKey(client, session);
  //   auto unpacked = FileSession::unpackByClientKey(key);
  //   ASSERT_EQ(unpacked->first, client);
  //   ASSERT_EQ(unpacked->second, session);
  // }

  for (size_t i = 0; i < 10; i++) {
    auto inode = InodeId(folly::Random::rand64());
    auto session = Uuid::random();
    auto key = FileSession::packKey(inode, session);
    auto unpacked = FileSession::unpackByInodeKey(key);
    ASSERT_EQ(unpacked->first, inode);
    ASSERT_EQ(unpacked->second, session);
  }
}

TYPED_TEST(TestSessionManager, byInode) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = this->createMockCluster();
    auto mgmtd = std::dynamic_pointer_cast<tests::FakeMgmtdClient>(cluster.mgmtdClient());

    for (size_t i = 0; i < 10; i++) {
      auto inode = InodeId(folly::Random::rand64());
      size_t numSessions = folly::Random::rand32(5, 32);
      for (size_t j = 0; j < numSessions; j++) {
        READ_WRITE_TRANSACTION_OK({
          auto session = FileSession::create(inode, ClientId::random(), Uuid::random());
          CO_ASSERT_OK(co_await session.store(*txn));
        });
      }
      READ_ONLY_TRANSACTION({
        auto sessions = co_await FileSession::list(*txn, inode, false);
        CO_ASSERT_OK(sessions);
        CO_ASSERT_EQ(sessions->size(), numSessions);
        auto hasSession = co_await FileSession::snapshotCheckExists(*txn, inode);
        CO_ASSERT_OK(hasSession);
        CO_ASSERT_TRUE(*hasSession);
      });

      READ_WRITE_TRANSACTION_OK({ CO_ASSERT_OK(co_await FileSession::removeAll(*txn, inode)); });
      READ_WRITE_TRANSACTION_OK({
        auto sessions = co_await FileSession::list(*txn, inode, false);
        CO_ASSERT_OK(sessions);
        CO_ASSERT_EQ(sessions->size(), 0);
        auto hasSession = co_await FileSession::snapshotCheckExists(*txn, inode);
        CO_ASSERT_OK(hasSession);
        CO_ASSERT_FALSE(*hasSession);
      });
    }
  }());
}

TYPED_TEST(TestSessionManager, scan) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = this->createMockCluster();
    auto mgmtd = std::dynamic_pointer_cast<tests::FakeMgmtdClient>(cluster.mgmtdClient());

    for (size_t i = 0; i < 100; i++) {
      READ_WRITE_TRANSACTION_OK({
        for (size_t i = 0; i < 500; i++) {
          auto inode = InodeId(folly::Random::rand64(1 << 10, std::numeric_limits<uint64_t>::max()));
          auto session = FileSession::create(inode, ClientId::random(), Uuid::random());
          CO_ASSERT_OK(co_await session.store(*txn));
          auto prune = FileSession::createPrune(session.clientId, session.sessionId);
          CO_ASSERT_OK(co_await prune.store(*txn));
        }
      });
    }

    std::map<Uuid, FileSession> sessions;
    for (size_t i = 0; i < FileSession::kShard; i++) {
      std::vector<FileSession> vec;
      bool more = true;
      while (more) {
        READ_ONLY_TRANSACTION({
          auto page =
              co_await FileSession::scanPage(*txn, i, !vec.empty() ? std::optional(vec.back()) : std::nullopt, 4096);
          CO_ASSERT_OK(page);
          more = page->hasMore;
          vec.insert(vec.end(), page->sessions.begin(), page->sessions.end());
        });
      }
      for (auto &s : vec) {
        sessions.emplace(s.sessionId, s);
      }
    }
    CO_ASSERT_EQ(sessions.size(), 100 * 500);

    std::optional<Uuid> prev;
    bool more = true;
    while (more) {
      READ_ONLY_TRANSACTION({
        auto page = co_await FileSession::listPrunePage(*txn, prev, 4096);
        CO_ASSERT_OK(page);
        more = page->hasMore;
        for (auto &s : page->sessions) {
          CO_ASSERT_TRUE(sessions.erase(s.sessionId));
          prev = s.sessionId;
        }
      });
    }
    CO_ASSERT_TRUE(sessions.empty());
  }());
}

// TYPED_TEST(TestSessionManager, byClient) {
//   folly::coro::blockingWait([&]() -> CoTask<void> {
//     auto cluster = this->createMockCluster();
//     auto &sessionManager = cluster.meta().getSessionManager();
//     auto mgmtd = std::dynamic_pointer_cast<tests::FakeMgmtdClient>(cluster.mgmtdClient());
//     for (auto clientId : mgmtd->getActiveClients()) {
//       size_t numSessions = folly::Random::rand32(5, 32);
//       for (size_t j = 0; j < numSessions; j++) {
//         READ_WRITE_TRANSACTION_OK({
//           auto session = FileSession::create(InodeId(folly::Random::rand32()), ClientId(clientId), Uuid::random());
//           CO_ASSERT_OK(co_await session.store(*txn));
//         });
//       }
//
//       READ_ONLY_TRANSACTION({
//         auto sessions = co_await FileSession::list(*txn, clientId, true);
//         CO_ASSERT_OK(sessions);
//         CO_ASSERT_EQ(sessions->size(), numSessions);
//       });
//     }
//
//     std::vector<std::pair<Uuid, size_t>> deadClients;
//     for (size_t i = 0; i < 10; i++) {
//       auto clientId = Uuid::random();
//       size_t numSessions = folly::Random::rand32(1, 32);
//       deadClients.emplace_back(clientId, numSessions);
//       for (size_t j = 0; j < numSessions; j++) {
//         READ_WRITE_TRANSACTION_OK({
//           auto session = FileSession::create(InodeId(folly::Random::rand32()), ClientId(clientId), Uuid::random());
//           CO_ASSERT_OK(co_await session.store(*txn));
//         });
//       }
//       READ_ONLY_TRANSACTION({
//         auto sessions = co_await FileSession::list(*txn, clientId, false);
//         CO_ASSERT_OK(sessions);
//         CO_ASSERT_EQ(sessions->size(), numSessions);
//       });
//     }
//     READ_ONLY_TRANSACTION({
//       auto all = co_await sessionManager.listClients();
//       CO_ASSERT_OK(all);
//       CO_ASSERT_EQ(all->size(), deadClients.size() + mgmtd->getActiveClients().size());
//       for (auto client : *all) {
//         auto active = mgmtd->getActiveClients().contains(client.clientId.uuid);
//         CO_ASSERT_EQ(active, client.active);
//         CO_ASSERT_NE(client.sessions, 0);
//       }
//     });
//   }());
// }

TYPED_TEST(TestSessionManager, prune) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    config.mock_meta().session_manager().set_enable(true);
    config.mock_meta().session_manager().set_cleanup_interval(10_ms);
    config.mock_meta().session_manager().set_session_timeout(2_s);

    auto cluster = this->createMockCluster(config);
    auto mgmtd = std::dynamic_pointer_cast<tests::FakeMgmtdClient>(cluster.mgmtdClient());

    auto now = UtcClock::now().toMicroseconds();
    auto minutes = 60 * 1000000;

    std::vector<FileSession> active, steal, future;
    for (size_t i = 0; i < folly::Random::rand32(1000); i++) {
      auto client = mgmtd->getOneActiveClient();
      READ_WRITE_TRANSACTION_OK({
        auto session = FileSession::create(InodeId(folly::Random::rand32()),
                                           client,
                                           Uuid::random(),
                                           UtcTime::fromMicroseconds(now - minutes));
        active.push_back(session);
        CO_ASSERT_OK(co_await session.store(*txn));

        auto pruneSessionId = Uuid::random();
        CO_ASSERT_OK(
            co_await FileSession::create(InodeId(folly::Random::rand32()), client, pruneSessionId).store(*txn));
        CO_ASSERT_OK(co_await FileSession::createPrune(client, pruneSessionId).store(*txn));
      });
    }
    for (size_t i = 0; i < folly::Random::rand32(1000); i++) {
      READ_WRITE_TRANSACTION_OK({
        auto session = FileSession::create(InodeId(folly::Random::rand32()),
                                           ClientId(Uuid::random()),
                                           Uuid::random(),
                                           UtcTime::fromMicroseconds(now - minutes));
        steal.push_back(session);
        CO_ASSERT_OK(co_await session.store(*txn));
      });
    }
    for (size_t i = 0; i < folly::Random::rand32(1000); i++) {
      READ_WRITE_TRANSACTION_OK({
        auto session = FileSession::create(InodeId(folly::Random::rand32()),
                                           ClientId(Uuid::random()),
                                           Uuid::random(),
                                           UtcTime::fromMicroseconds(now + minutes));
        future.push_back(session);
        CO_ASSERT_OK(co_await session.store(*txn));
      });
    }

    fmt::print("{} {} {}\n", active.size(), future.size(), steal.size());
    CO_WAIT_SESSION_CNTS(active.size() + future.size());

    mgmtd->clearActiveClient();
    CO_WAIT_SESSION_CNTS(future.size());
  }());
}

TYPED_TEST(TestSessionManager, syncOnPrune) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    // This test calls one MetaOperator directly, without client routing/retries.
    config.set_num_meta(1);
    config.mock_meta().set_sync_on_prune_session(true);
    config.mock_meta().session_manager().set_enable(true);
    config.mock_meta().session_manager().set_cleanup_interval(10_ms);
    config.mock_meta().session_manager().set_sync_on_prune_session(true);
    config.mock_meta().session_manager().set_session_timeout(2_s);
    auto cluster = this->createMockCluster(config);
    auto &meta = cluster.meta().getOperator();
    auto &storage = cluster.meta().getStorageClient();
    auto mgmtd = std::dynamic_pointer_cast<tests::FakeMgmtdClient>(cluster.mgmtdClient());

    auto result = co_await meta.create({SUPER_USER, PathAt("file"), std::nullopt, O_RDONLY, p644});
    CO_ASSERT_OK(result);
    auto &inode = result->stat;
    auto length = folly::Random::rand64(2 << 20, 4 << 20);
    co_await randomWrite(meta, storage, inode, 0, length);

    // create a dead session
    READ_WRITE_TRANSACTION_OK({
      auto session = FileSession::create(
          inode.id,
          ClientId(Uuid::random()),
          Uuid::random(),
          UtcTime::fromMicroseconds(UtcClock::now().toMicroseconds() - 60 * 60 * 1000000L /* 1h */));
      CO_ASSERT_OK(co_await session.store(*txn));
    });

    // wait sometime, inode should be synced
    CO_ASSERT_SESSION_CNTS(1);
    CO_WAIT_SESSION_CNTS(0);

    // The session is removed before the close that syncs the length is enqueued and run
    // asynchronously, so the length may still be stale right after the session is gone.
    auto deadline = SteadyClock::now() + std::chrono::seconds(60);
    while (true) {
      auto stat = co_await meta.stat({SUPER_USER, PathAt("file"), AtFlags()});
      CO_ASSERT_OK(stat);
      if (stat->stat.asFile().length == length || SteadyClock::now() > deadline) {
        CO_ASSERT_EQ(stat->stat.asFile().length, length);
        break;
      }
      co_await folly::coro::sleep(std::chrono::milliseconds(100));
    }
  }());
}

TYPED_TEST(TestSessionManager, updateTimeOnPrune) {
  for (auto update : {true, false}) {
    folly::coro::blockingWait([&]() -> CoTask<void> {
      MockCluster::Config config;
      config.set_num_meta(1);
      config.mock_meta().session_manager().set_enable(true);
      config.mock_meta().session_manager().set_cleanup_interval(10_ms);
      config.mock_meta().session_manager().set_scan_interval(100_ms);
      config.mock_meta().session_manager().set_session_timeout(2_s);
      config.mock_meta().session_manager().set_update_time_on_prune(update);
      // The files keep their length, so the close sets no times: it must not drop the stamp.
      config.mock_meta().session_manager().set_sync_on_prune_session(true);
      auto cluster = this->createMockCluster(config);
      auto &meta = cluster.meta().getOperator();

      // "future" carries an explicit future mtime, which must still advance.
      auto future = UtcTime::fromMicroseconds(UtcClock::now().toMicroseconds() + 3600 * 1000000L);
      // name -> (whether the prune stamps it, inode before the prune)
      std::map<std::string, std::pair<bool, Inode>> before;
      // Both rounds share the fixture's KV engine, so each uses its own names.
      for (std::string kind : {"plain", "future", "immutable", "dir"}) {
        auto name = fmt::format("{}-{}", kind, update);
        if (kind == "dir") {
          CO_ASSERT_OK(co_await meta.mkdirs({SUPER_USER, PathAt(name), p755, false}));
        } else {
          CO_ASSERT_OK(co_await meta.create({SUPER_USER, PathAt(name), std::nullopt, O_RDONLY, p644}));
        }
        if (kind == "future") {
          CO_ASSERT_OK(
              co_await meta.setAttr(SetAttrReq::utimes(SUPER_USER, PathAt(name), AtFlags(), std::nullopt, future)));
        }
        if (kind == "immutable") {
          CO_ASSERT_OK(co_await meta.setAttr(SetAttrReq::setIFlags(SUPER_USER, PathAt(name), IFlags(FS_IMMUTABLE_FL))));
        }
        auto stat = co_await meta.stat({SUPER_USER, PathAt(name), AtFlags()});
        CO_ASSERT_OK(stat);
        before.emplace(name, std::pair(update && kind != "immutable" && kind != "dir", stat->stat));
        // A dead client's write session, plus one on an inode that no longer exists.
        READ_WRITE_TRANSACTION_OK({
          auto old = UtcTime::fromMicroseconds(UtcClock::now().toMicroseconds() - 3600 * 1000000L);
          CO_ASSERT_OK(
              co_await FileSession::create(stat->stat.id, ClientId(Uuid::random()), Uuid::random(), old).store(*txn));
          CO_ASSERT_OK(co_await FileSession::create(InodeId(folly::Random::rand64()),
                                                    ClientId(Uuid::random()),
                                                    Uuid::random(),
                                                    old)
                           .store(*txn));
        });
      }

      CO_ASSERT_SESSION_CNTS(8);
      CO_WAIT_SESSION_CNTS(0);

      for (auto &[name, expect] : before) {
        auto &[stamped, prev] = expect;
        auto stat = co_await meta.stat({SUPER_USER, PathAt(name), AtFlags()});
        CO_ASSERT_OK(stat);
        const auto &curr = stat->stat;
        if (stamped) {
          CO_ASSERT_GT(curr.mtime, prev.mtime) << name;
          CO_ASSERT_GT(curr.ctime, prev.ctime) << name;
          CO_ASSERT_EQ(curr.asFile().length, prev.asFile().length) << name;
        } else {
          CO_ASSERT_EQ(curr.mtime, prev.mtime) << name;
          CO_ASSERT_EQ(curr.ctime, prev.ctime) << name;
        }
        CO_ASSERT_EQ(curr.atime, prev.atime) << name;
      }
    }());
  }
}

}  // namespace hf3fs::meta::server
