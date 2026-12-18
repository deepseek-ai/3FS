#include <atomic>
#include <chrono>
#include <cstdlib>
#include <double-conversion/utils.h>
#include <fmt/compile.h>
#include <fmt/core.h>
#include <folly/Random.h>
#include <folly/Synchronized.h>
#include <folly/concurrency/ConcurrentHashMap.h>
#include <folly/executors/CPUThreadPoolExecutor.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/Collect.h>
#include <folly/experimental/coro/CurrentExecutor.h>
#include <folly/experimental/coro/GtestHelpers.h>
#include <folly/experimental/coro/Invoke.h>
#include <folly/futures/Future.h>
#include <folly/logging/xlog.h>
#include <gflags/gflags.h>
#include <gtest/gtest.h>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <type_traits>
#include <variant>
#include <vector>

#include "common/kv/IKVEngine.h"
#include "common/kv/mem/MemKVEngine.h"
#include "common/utils/Coroutine.h"
#include "common/utils/Result.h"
#include "common/utils/UtcTime.h"
#include "fbs/mgmtd/ChainRef.h"
#include "fbs/mgmtd/MgmtdTypes.h"
#include "meta/event/Scan.h"
#include "meta/store/DirEntry.h"
#include "meta/store/Inode.h"
#include "meta/store/Utils.h"
#include "tests/GtestHelpers.h"
#include "tests/meta/MetaTestBase.h"

namespace hf3fs::meta::server {

using InodeMap = folly::ConcurrentHashMap<InodeId, Inode>;
using DirEntryMap = folly::ConcurrentHashMap<InodeId, DirEntry>;

template <typename KV>
class TestScan : public MetaTestBase<KV> {
 protected:
  template <typename Map>
  void create(Map &map) {
    folly::CPUThreadPoolExecutor exec(8);
    std::vector<folly::SemiFuture<Void>> tasks;
    for (size_t i = 0; i < 8; i++) {
      auto task = folly::coro::co_invoke([&]() -> CoTask<void> {
        for (size_t i = 0; i < (1 << 10); i++) {
          READ_WRITE_TRANSACTION_OK({
            if constexpr (std::is_same_v<Map, InodeMap>) {
              auto &inodes = map;
              for (size_t j = 0; j < folly::Random::rand32(8, 12); j++) {
                auto inode = MetaTestHelper::randomInode();
                CO_ASSERT_OK(co_await inode.store(*txn));
                CO_ASSERT_TRUE(inodes.insert(inode.id, inode).second);
              }
            } else {
              auto &entries = map;
              for (size_t j = 0; j < 10; j++) {
                auto entry = MetaTestHelper::randomDirEntry();
                CO_ASSERT_OK(co_await entry.store(*txn));
                CO_ASSERT_TRUE(entries.insert(entry.id, entry).second);
              }
            }
          });
        }
        co_return;
      });
      tasks.push_back(std::move(task).scheduleOn(&exec).start());
    }
    folly::coro::collectAllRange(std::move(tasks)).semi().wait();
  }
};

using KVTypes = ::testing::Types<mem::MemKV, fdb::DB>;
TYPED_TEST_SUITE(TestScan, KVTypes);

TYPED_TEST(TestScan, Inode) {
  folly::ConcurrentHashMap<InodeId, Inode> allInodes;

  // create some inodes
  auto beginCreate = std::chrono::steady_clock::now();
  this->create(allInodes);

  auto beginScan = std::chrono::steady_clock::now();
  MetaScan scan(MetaScan::Options(), this->kvEngine());

  std::atomic_uint64_t scanned{0};
  folly::ConcurrentHashMap<InodeId, Void> scannedInodes;
  std::atomic<size_t> nextShard{0};

  folly::CPUThreadPoolExecutor exec(8);
  std::vector<folly::SemiFuture<Void>> workers;
  for (size_t i = 0; i < 8; i++) {
    auto worker = folly::coro::co_invoke([&]() -> CoTask<void> {
      while (true) {
        auto shard = nextShard.fetch_add(1);
        if (shard >= MetaScan::kNumShards) {
          co_return;
        }
        auto cursor = scan.inodeCursor(shard);
        while (true) {
          auto inodes = co_await cursor.next();
          CO_ASSERT_OK(inodes);
          if (inodes->empty()) {
            break;
          }
          for (auto &inode : *inodes) {
            scanned.fetch_add(1);
            CO_ASSERT_EQ(inode, allInodes[inode.id]);
            CO_ASSERT_TRUE(scannedInodes.insert(inode.id, Void{}).second);
          }
        }
        // an exhausted cursor keeps returning empty batches
        auto again = co_await cursor.next();
        CO_ASSERT_OK(again);
        CO_ASSERT_TRUE(again->empty());
      }
    });
    workers.push_back(std::move(worker).scheduleOn(&exec).start());
  }
  folly::coro::collectAllRange(std::move(workers)).semi().wait();

  ASSERT_EQ(allInodes.size(), scanned.load());
  ASSERT_EQ(scanned.load(), scannedInodes.size());

  auto now = std::chrono::steady_clock::now();
  fmt::print("create {}ms, scan {}ms, total {}\n",
             std::chrono::duration_cast<std::chrono::milliseconds>(beginScan - beginCreate).count(),
             std::chrono::duration_cast<std::chrono::milliseconds>(now - beginScan).count(),
             scanned.load());
}

TYPED_TEST(TestScan, DirEntry) {
  folly::ConcurrentHashMap<InodeId, DirEntry> allEntries;

  // create some inodes
  auto beginCreate = std::chrono::steady_clock::now();
  this->create(allEntries);

  auto beginScan = std::chrono::steady_clock::now();
  MetaScan scan(MetaScan::Options(), this->kvEngine());

  std::atomic_uint64_t scanned{0};
  folly::ConcurrentHashMap<InodeId, DirEntry> scannedEntries;
  std::atomic<size_t> nextShard{0};

  folly::CPUThreadPoolExecutor exec(8);
  std::vector<folly::SemiFuture<Void>> workers;
  for (size_t i = 0; i < 8; i++) {
    auto worker = folly::coro::co_invoke([&]() -> CoTask<void> {
      while (true) {
        auto shard = nextShard.fetch_add(1);
        if (shard >= MetaScan::kNumShards) {
          co_return;
        }
        auto cursor = scan.dirEntryCursor(shard);
        while (true) {
          auto entries = co_await cursor.next();
          CO_ASSERT_OK(entries);
          if (entries->empty()) {
            break;
          }
          for (auto &entry : *entries) {
            scanned.fetch_add(1);
            CO_ASSERT_EQ(entry, allEntries[entry.id]);
            CO_ASSERT_TRUE(scannedEntries.insert(entry.id, entry).second);
          }
        }
        // an exhausted cursor keeps returning empty batches
        auto again = co_await cursor.next();
        CO_ASSERT_OK(again);
        CO_ASSERT_TRUE(again->empty());
      }
    });
    workers.push_back(std::move(worker).scheduleOn(&exec).start());
  }
  folly::coro::collectAllRange(std::move(workers)).semi().wait();

  ASSERT_EQ(allEntries.size(), scanned.load());
  ASSERT_EQ(scanned.load(), scannedEntries.size());

  auto now = std::chrono::steady_clock::now();
  fmt::print("create {}ms, scan {}ms, total {}\n",
             std::chrono::duration_cast<std::chrono::milliseconds>(beginScan - beginCreate).count(),
             std::chrono::duration_cast<std::chrono::milliseconds>(now - beginScan).count(),
             scanned.load());
}

TYPED_TEST(TestScan, Exit) {
  folly::ConcurrentHashMap<InodeId, DirEntry> allEntries;
  this->create(allEntries);

  // fetch one batch, then drop cursor and scan without consuming all entries
  MetaScan scan(MetaScan::Options(), this->kvEngine());
  folly::coro::blockingWait([&]() -> CoTask<void> {
    for (size_t shard = 0; shard < MetaScan::kNumShards; shard++) {
      auto cursor = scan.dirEntryCursor(shard);
      auto entries = co_await cursor.next();
      CO_ASSERT_OK(entries);
      if (!entries->empty()) {
        co_return;
      }
    }
    CO_ASSERT_TRUE(false);
  }());
}

DEFINE_string(fdb_cluster, "", "fdb cluster file path");
DEFINE_bool(scan_all, false, "scan all inodes and direntries");
DEFINE_bool(scan_check, false, "check parent exists");

TEST(TestScanFDB, DISABLED_FDB) {
  MetaScan::Options options;
  options.fdb_cluster_file = FLAGS_fdb_cluster;
  MetaScan scan(options);

  std::set<InodeId> directories;
  std::set<InodeId> missing;

  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto begin = SteadyClock::now();
    size_t totalInodes = 0;
    for (size_t shard = 0; shard < MetaScan::kNumShards; shard++) {
      auto cursor = scan.inodeCursor(shard);
      while (true) {
        auto inodes = co_await cursor.next();
        CO_ASSERT_OK(inodes);
        totalInodes += inodes->size();
        if (inodes->empty() || !FLAGS_scan_all) {
          break;
        }
        if (FLAGS_scan_check) {
          for (auto &inode : *inodes) {
            if (inode.isDirectory()) {
              directories.insert(inode.id);
            }
          }
        }
        XLOGF(DBG, "MetaScan get {} inodes", inodes->size());
      }
      if (!FLAGS_scan_all) {
        break;
      }
    }
    XLOGF(INFO,
          "MetaScan scan Inode finished, duration {}, get {} inodes\n",
          std::chrono::duration_cast<std::chrono::milliseconds>(SteadyClock::now() - begin),
          totalInodes);

    begin = SteadyClock::now();
    size_t totalEntries = 0;
    for (size_t shard = 0; shard < MetaScan::kNumShards; shard++) {
      auto cursor = scan.dirEntryCursor(shard);
      while (true) {
        auto entries = co_await cursor.next();
        CO_ASSERT_OK(entries);
        totalEntries += entries->size();
        if (entries->empty() || !FLAGS_scan_all) {
          break;
        }
        if (FLAGS_scan_check) {
          for (auto &entry : *entries) {
            if (!directories.contains(entry.parent)) {
              missing.insert(entry.parent);
            }
          }
        }
        XLOGF(DBG, "MetaScan get {} entries", entries->size());
      }
      if (!FLAGS_scan_all) {
        break;
      }
    }
    XLOGF(INFO,
          "MetaScan scan DirEntry finished, duration {}, get {} entries",
          std::chrono::duration_cast<std::chrono::milliseconds>(SteadyClock::now() - begin),
          totalEntries);
    XLOGF_IF(WARNING, !missing.empty(), "Missing parent: {}", fmt::join(missing.begin(), missing.end(), ", "));
  }());
}

DEFINE_int64(inode_id, 0, "inode id");

TEST(TestScanFDB, DISABLED_PrintInode) {
  MetaScan::Options options;
  options.fdb_cluster_file = FLAGS_fdb_cluster;
  MetaScan scan(options);
  auto &kv = scan.kvEngine();

  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto txn = kv.createReadonlyTransaction();
    auto inodeId = InodeId(FLAGS_inode_id);
    auto inode = co_await Inode::snapshotLoad(*txn, inodeId);
    CO_ASSERT_OK(inode);
    if (inode->has_value()) {
      fmt::print("inode: {}\n", **inode);
    } else {
      fmt::print("inode {} doesn't exist!", inodeId);
    }
    fmt::print("============\n");

    std::string prev;
    while (true) {
      auto txn = kv.createReadonlyTransaction();
      auto entries = co_await DirEntryList::snapshotLoad(*txn, inodeId, prev, -1);
      CO_ASSERT_OK(entries);
      for (auto entry : entries->entries) {
        auto inode = co_await Inode::snapshotLoad(*kv.createReadWriteTransaction(), entry.id);
        CO_ASSERT_OK(inode);
        fmt::print("entry: {} inode: {}\n", entry, inode->has_value() ? fmt::format("{}", **inode) : "");
        prev = entry.name;
      }
      if (!entries->more) break;
    }
    fmt::print("============\n");

    if (inode->has_value() && inode->value().isDirectory()) {
      auto txn = kv.createReadonlyTransaction();
      auto entry = co_await inode->value().snapshotLoadDirEntry(*txn);
      CO_ASSERT_OK(entry);
      fmt::print("entry points to {}: {}\n", inodeId, *entry);
    }
  }());
}

}  // namespace hf3fs::meta::server
