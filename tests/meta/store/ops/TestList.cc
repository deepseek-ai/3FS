#include <algorithm>
#include <fmt/core.h>
#include <folly/Random.h>
#include <gtest/gtest.h>
#include <limits>
#include <vector>

#include "common/utils/FaultInjection.h"
#include "common/utils/StatusCode.h"
#include "meta/store/MetaStore.h"
#include "meta/store/Operation.h"
#include "tests/meta/MetaTestBase.h"

namespace hf3fs::meta::server {

template <typename KV>
class TestList : public MetaTestBase<KV> {};

using KVTypes = MetaKVTypes;
TYPED_TEST_SUITE(TestList, KVTypes);

TYPED_TEST(TestList, FaultInjection) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = this->createMockCluster();
    auto &meta = cluster.meta().getOperator();
    auto directory = co_await meta.mkdirs({SUPER_USER, "list", p755, false});
    CO_ASSERT_OK(directory);
    auto parent = directory->stat.id;

    std::vector<std::string> paths;
    size_t numFiles = folly::Random::rand32(0, 4096);
    for (size_t i = 0; i < numFiles; i++) {
      std::string path = std::to_string(i);
      auto result = co_await meta.create({SUPER_USER, PathAt(parent, path), {}, O_RDONLY, p644});
      CO_ASSERT_OK(result);
      paths.push_back(path);
    }
    std::sort(paths.begin(), paths.end());
    CO_ASSERT_OK(co_await this->warmList(meta, parent));

    for (size_t i = 0; i < 10; i++) {
      FAULT_INJECTION_SET(10, 3);  // 10%, 3 faults
      std::vector<DirEntry> entries;
      bool hasMore = true;
      const bool needStatus = folly::Random::oneIn(2);
      String prev;

      // do load
      while (hasMore) {
        auto limit = folly::Random::rand32(0, 512);
        auto req = i % 2 == 0 ? ListReq(SUPER_USER, Path("/list"), prev, (int)limit, needStatus)
                              : ListReq(SUPER_USER, parent, prev, (int)limit, needStatus);
        auto list = co_await meta.list(req);
        CO_ASSERT_OK(list);
        if (needStatus) {
          CO_ASSERT_TRUE(list->inodes.size() == list->entries.size());
        }
        for (size_t i = 0; i < list->entries.size(); i++) {
          if (needStatus) {
            auto entry = list->entries.at(i);
            auto inode = list->inodes.at(i);
            entries.push_back(entry);
            CO_ASSERT_EQ(entry.id, inode.id);
          } else {
            entries.push_back(list->entries.at(i));
          }
        }

        hasMore = list->more;
        if (list->entries.size() == 0) {
          CO_ASSERT_FALSE(hasMore);
        }
        if (hasMore) {
          prev = list->entries.at(list->entries.size() - 1).name;
        }
      }

      // check
      CO_ASSERT_EQ(entries.size(), numFiles);
      for (size_t i = 0; i < numFiles; i++) {
        auto entry = entries[i];
        CO_ASSERT_EQ(entry.name, paths[i]);
      }
    }
  }());
}

TYPED_TEST(TestList, LimitHintsAlignPagesAndKeepArbitraryCursors) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = this->createMockCluster();
    auto &meta = cluster.meta().getOperator();
    auto directory = co_await meta.mkdirs({SUPER_USER, "list", p755, false});
    CO_ASSERT_OK(directory);
    auto parent = directory->stat.id;
    for (size_t i = 0; i < 70; ++i) {
      CO_ASSERT_OK(
          co_await meta.create({SUPER_USER, PathAt(parent, fmt::format("entry-{:04}", i)), {}, O_RDONLY, p644}));
    }
    CO_ASSERT_OK(co_await this->warmList(meta, parent));

    for (bool status : {false, true}) {
      auto first = co_await meta.list(ListReq(SUPER_USER, parent, {}, 1, status));
      CO_ASSERT_OK(first);
      CO_ASSERT_EQ(first->entries.size(), 32);
      EXPECT_EQ(first->entries.front().name, "entry-0000");
      EXPECT_EQ(first->entries.back().name, "entry-0031");
      EXPECT_TRUE(first->more);
      EXPECT_EQ(first->inodes.size(), status ? 32 : 0);

      auto wider = co_await meta.list(ListReq(SUPER_USER, parent, {}, 33, status));
      CO_ASSERT_OK(wider);
      CO_ASSERT_EQ(wider->entries.size(), 64);
      EXPECT_EQ(wider->entries.back().name, "entry-0063");
      EXPECT_TRUE(wider->more);

      // A missing name is a valid cursor; its position need not align to 32.
      auto middle = co_await meta.list(ListReq(SUPER_USER, parent, "entry-0009-gap", 1, status));
      CO_ASSERT_OK(middle);
      CO_ASSERT_EQ(middle->entries.size(), 32);
      EXPECT_EQ(middle->entries.front().name, "entry-0010");
      EXPECT_EQ(middle->entries.back().name, "entry-0041");
      EXPECT_TRUE(middle->more);

      auto tail = co_await meta.list(ListReq(SUPER_USER, parent, wider->entries.back().name, 1, status));
      CO_ASSERT_OK(tail);
      CO_ASSERT_EQ(tail->entries.size(), 6);
      EXPECT_EQ(tail->entries.front().name, "entry-0064");
      EXPECT_EQ(tail->entries.back().name, "entry-0069");
      EXPECT_FALSE(tail->more);
      EXPECT_EQ(tail->inodes.size(), status ? 6 : 0);
    }
  }());
}

namespace {

class ShortPageTransaction : public IReadOnlyTransaction {
 public:
  explicit ShortPageTransaction(IReadOnlyTransaction &base)
      : base_(base) {}

  void setReadVersion(int64_t version) override { base_.setReadVersion(version); }
  CoTryTask<int64_t> getReadVersion() override { co_return co_await base_.getReadVersion(); }
  CoTryTask<std::optional<String>> snapshotGet(std::string_view key) override {
    co_return co_await base_.snapshotGet(key);
  }
  CoTryTask<GetRangeResult> snapshotGetRange(const KeySelector &begin, const KeySelector &end, int32_t limit) override {
    ++rangeReads;
    if (rangeReads == emptyMoreOnRead) co_return GetRangeResult({}, true);
    co_return co_await base_.snapshotGetRange(begin, end, std::min(limit, 7));
  }
  CoTryTask<GetRangeResult> getRange(const KeySelector &begin, const KeySelector &end, int32_t limit) override {
    co_return co_await base_.getRange(begin, end, limit);
  }
  CoTryTask<void> cancel() override { co_return co_await base_.cancel(); }
  void reset() override { base_.reset(); }

  size_t rangeReads = 0;
  size_t emptyMoreOnRead = 0;

 private:
  IReadOnlyTransaction &base_;
};

using TestListShortPages = MetaTestBase<mem::MemKV>;

TEST_F(TestListShortPages, InternalSnapshotLoadKeepsNaturalShortPages) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = this->createMockCluster();
    auto &meta = cluster.meta().getOperator();
    auto directory = co_await meta.mkdirs({SUPER_USER, "list", p755, false});
    CO_ASSERT_OK(directory);
    auto parent = directory->stat.id;
    for (size_t i = 0; i < 10; ++i) {
      CO_ASSERT_OK(
          co_await meta.create({SUPER_USER, PathAt(parent, fmt::format("entry-{:04}", i)), {}, O_RDONLY, p644}));
    }

    for (bool status : {false, true}) {
      auto base = this->kvEngine()->createReadonlyTransaction();
      ShortPageTransaction txn(*base);
      auto page = co_await DirEntryList::snapshotLoad(txn, parent, {}, 32, status);
      CO_ASSERT_OK(page);
      EXPECT_EQ(page->entries.size(), 7);
      EXPECT_EQ(page->inodes.size(), status ? 7 : 0);
      EXPECT_TRUE(page->more);
      EXPECT_EQ(txn.rangeReads, 1);
    }
  }());
}

TEST_F(TestListShortPages, UncachedOperationRejectsEmptyPageWithMore) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = this->createMockCluster();
    auto &meta = cluster.meta().getOperator();
    auto directory = co_await meta.mkdirs({SUPER_USER, "list", p755, false});
    CO_ASSERT_OK(directory);
    auto parent = directory->stat.id;
    for (size_t i = 0; i < 10; ++i) {
      CO_ASSERT_OK(
          co_await meta.create({SUPER_USER, PathAt(parent, fmt::format("entry-{:04}", i)), {}, O_RDONLY, p644}));
    }

    for (size_t failOn : {1, 2}) {
      auto base = this->kvEngine()->createReadonlyTransaction();
      ShortPageTransaction txn(*base);
      txn.emptyMoreOnRead = failOn;
      ListReq req(SUPER_USER, parent, {}, 1, false);
      auto op = cluster.meta().getStore().list(req);
      CO_ASSERT_ERROR(co_await dynamic_cast<ReadOnlyOperation<ListRsp> &>(*op).run(txn), StatusCode::kDataCorruption);
      EXPECT_EQ(txn.rangeReads, failOn);
    }
  }());
}

TEST_F(TestListShortPages, UncachedOperationFillsPagesOnTheSameTransaction) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = this->createMockCluster();
    auto &meta = cluster.meta().getOperator();
    auto directory = co_await meta.mkdirs({SUPER_USER, "list", p755, false});
    CO_ASSERT_OK(directory);
    auto parent = directory->stat.id;
    for (size_t i = 0; i < 36; ++i) {
      CO_ASSERT_OK(
          co_await meta.create({SUPER_USER, PathAt(parent, fmt::format("entry-{:04}", i)), {}, O_RDONLY, p644}));
    }

    for (bool status : {false, true}) {
      auto base = this->kvEngine()->createReadonlyTransaction();
      ShortPageTransaction txn(*base);
      ListReq req(SUPER_USER, parent, {}, 1, status);
      auto op = cluster.meta().getStore().list(req);
      auto first = co_await dynamic_cast<ReadOnlyOperation<ListRsp> &>(*op).run(txn);
      CO_ASSERT_OK(first);
      CO_ASSERT_EQ(first->entries.size(), 32);
      EXPECT_EQ(first->entries.front().name, "entry-0000");
      EXPECT_EQ(first->entries.back().name, "entry-0031");
      EXPECT_TRUE(first->more);
      EXPECT_EQ(first->inodes.size(), status ? 32 : 0);
      EXPECT_EQ(txn.rangeReads, 5);

      req.prev = first->entries.back().name;
      auto tail = co_await dynamic_cast<ReadOnlyOperation<ListRsp> &>(*op).run(txn);
      CO_ASSERT_OK(tail);
      CO_ASSERT_EQ(tail->entries.size(), 4);
      EXPECT_EQ(tail->entries.front().name, "entry-0032");
      EXPECT_EQ(tail->entries.back().name, "entry-0035");
      EXPECT_FALSE(tail->more);
      EXPECT_EQ(tail->inodes.size(), status ? 4 : 0);
      EXPECT_EQ(txn.rangeReads, 6);
    }
  }());
}

TEST_F(TestListShortPages, LargeLimitHintReturnsABoundedPage) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = this->createMockCluster();
    auto &meta = cluster.meta().getOperator();
    auto directory = co_await meta.mkdirs({SUPER_USER, "list", p755, false});
    CO_ASSERT_OK(directory);
    auto parent = directory->stat.id;
    // Only names are listed, so populate raw directory entries in one commit.
    auto write = this->kvEngine()->createReadWriteTransaction();
    for (size_t i = 0; i < 4100; ++i) {
      auto entry = DirEntry::newFile(parent, fmt::format("entry-{:04}", i), InodeId(10000 + i));
      CO_ASSERT_OK(co_await write->set(entry.packKey(), serde::serialize(entry.data())));
    }
    CO_ASSERT_OK(co_await write->commit());

    for (auto limit : {1000000, std::numeric_limits<int32_t>::max()}) {
      auto first = co_await meta.list(ListReq(SUPER_USER, parent, {}, limit, false));
      CO_ASSERT_OK(first);
      CO_ASSERT_EQ(first->entries.size(), 4096);
      EXPECT_EQ(first->entries.front().name, "entry-0000");
      EXPECT_EQ(first->entries.back().name, "entry-4095");
      EXPECT_TRUE(first->more);

      auto tail = co_await meta.list(ListReq(SUPER_USER, parent, first->entries.back().name, limit, false));
      CO_ASSERT_OK(tail);
      CO_ASSERT_EQ(tail->entries.size(), 4);
      EXPECT_EQ(tail->entries.front().name, "entry-4096");
      EXPECT_EQ(tail->entries.back().name, "entry-4099");
      EXPECT_FALSE(tail->more);
    }
  }());
}

TEST(ListPageLimit, HintIsCappedBeforeAlignmentWithoutOverflow) {
  const auto maximum = std::numeric_limits<int32_t>::max();
  EXPECT_EQ(DirEntryList::alignLimit(maximum, 32), 4096);
  EXPECT_EQ(DirEntryList::alignLimit(1000000, 32), 4096);
  EXPECT_EQ(DirEntryList::alignLimit(4096, 3), 4098);
  EXPECT_EQ(DirEntryList::alignLimit(maximum, 8192), 8192);
  EXPECT_EQ(DirEntryList::alignLimit(1, std::numeric_limits<size_t>::max()), maximum);
  EXPECT_EQ(DirEntryList::alignLimit(1, 0), 1);
  EXPECT_EQ(DirEntryList::alignLimit(-1, 32), 128);
}

}  // namespace

}  // namespace hf3fs::meta::server
