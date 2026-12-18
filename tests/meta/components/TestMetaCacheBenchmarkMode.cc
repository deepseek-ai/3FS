#include <array>
#include <folly/experimental/coro/BlockingWait.h>
#include <gtest/gtest.h>

#include "common/kv/mem/MemKVEngine.h"
#include "meta/base/Config.h"
#include "meta/components/MetaCache.h"
#include "tests/GtestHelpers.h"
#include "tests/meta/CacheConfig.h"
#include "tests/meta/UntrackedTestTransaction.h"
#include "tests/meta_cache_directory/common/DirectoryTestHelpers.h"

namespace hf3fs::meta::server {
namespace {
class NoDirectory final : public meta_cache_directory::test::ItemwiseDirectory {
 public:
  using Descriptor = meta_cache_directory::ShardDescriptor;
  using Attempt = meta_cache_directory::AttemptId;
  CoTryTask<Void> begin(const Descriptor &,
                        const Attempt &,
                        const std::vector<uint64_t> &,
                        const meta_cache_directory::CommitFence &) override {
    co_return makeError(RPCCode::kTimeout);
  }
  CoTryTask<Void> finish(const Descriptor &, const Attempt &, std::optional<uint64_t>) override {
    co_return makeError(RPCCode::kTimeout);
  }
  CoTryTask<std::vector<uint64_t>> read(const Descriptor &, std::vector<uint64_t>) override {
    ++reads;
    co_return makeError(RPCCode::kTimeout);
  }
  CoTryTask<Void> probe(const Descriptor &) override { co_return makeError(RPCCode::kTimeout); }
  size_t reads = 0;
};

TEST(TestMetaCacheBenchmarkMode, DefaultIsValidated) {
  EXPECT_FALSE(MetaCacheConfig{}.unsafe_skip_validation_for_benchmark());
}

TEST(TestMetaCacheBenchmarkMode, HitsSkipDirectoryAndBackingReadsButMissesAndEraseStillWork) {
  tests::UntrackedTestMemKVEngine engine;
  meta_cache_directory::ControlStore store(engine);
  meta_cache_directory::client::ControlView view(store);  // No permits, no background threads.
  NoDirectory directory;
  meta_cache_directory::client::Validator validator(directory, view);
  TestCacheConfig config(1 << 20, 4, 3);
  config.set_unsafe_skip_validation_for_benchmark(true);
  MetaCache cache(validator, config);
  folly::coro::blockingWait([&]() -> CoTask<void> {
    const auto id = InodeId(42);
    const auto parent = InodeId(84);
    auto inode =
        Inode::newFile(id, Acl::root(), meta::Layout::newEmpty(ChainTableId(1), 512 << 10, 1), UtcClock::now());
    auto entry = DirEntry::newFile(parent, "file", id);
    auto write = engine.createReadWriteTransaction();
    CO_ASSERT_TRUE(co_await write->set(inode.packKey(), serde::serialize(inode.data())));
    CO_ASSERT_TRUE(co_await write->set(entry.packKey(), serde::serialize(entry.data())));
    CO_ASSERT_TRUE(co_await write->commit());

    auto read = engine.createReadonlyTransaction();
    CO_ASSERT_TRUE(co_await cache.inode(*read, id));
    CO_ASSERT_TRUE(co_await cache.dirEntry(*read, parent, "file"));
    auto absent = co_await cache.dirEntry(*read, parent, "missing");
    CO_ASSERT_TRUE(absent);
    EXPECT_FALSE(absent->value);
    auto listing = co_await cache.list(*read, parent, "", 10);
    CO_ASSERT_TRUE(listing);
    EXPECT_EQ(listing->entries.size(), 1);
    EXPECT_GT(cache.bytes(), 0);
    EXPECT_GT(cache.listBytes(), 0);

    // Model a remote write: deliberately do not invalidate this local cache.
    auto remove = engine.createReadWriteTransaction();
    CO_ASSERT_TRUE(co_await remove->clear(inode.packKey()));
    CO_ASSERT_TRUE(co_await remove->clear(entry.packKey()));
    CO_ASSERT_TRUE(co_await remove->commit());
    CO_ASSERT_TRUE(co_await read->cancel());
    // A cancelled backing transaction proves these are pure local hits.
    CO_ASSERT_TRUE(co_await cache.inode(*read, id));
    CO_ASSERT_TRUE(co_await cache.dirEntry(*read, parent, "file"));
    absent = co_await cache.dirEntry(*read, parent, "missing");
    CO_ASSERT_TRUE(absent);
    EXPECT_FALSE(absent->value);
    const std::array<InodeId, 1> ids{id};
    auto batch = co_await cache.inodes(*read, ids, 1);
    CO_ASSERT_TRUE(batch.front());
    EXPECT_TRUE(batch.front()->value);
    listing = co_await cache.list(*read, parent, "", 10);
    CO_ASSERT_TRUE(listing);
    EXPECT_EQ(listing->entries.size(), 1);
    EXPECT_EQ(directory.reads, 0);
    EXPECT_FALSE(co_await cache.inode(*read, InodeId(99)));
    EXPECT_FALSE(co_await cache.list(*read, InodeId(99), "", 10));

    const std::array<String, 1> keys{inode.packKey()};
    cache.erase(keys);
    auto fresh = engine.createReadonlyTransaction();
    auto reloaded = co_await cache.inode(*fresh, id);
    CO_ASSERT_TRUE(reloaded);
    EXPECT_FALSE(reloaded->value);

    config.set_unsafe_skip_validation_for_benchmark(false);
    MetaCache validated(validator, config);
    // Without a readable Directory permit, the ordinary mode admits no entries.
    auto freshListing = co_await validated.list(*fresh, parent, "", 10);
    CO_ASSERT_TRUE(freshListing);
    EXPECT_TRUE(freshListing->entries.empty());
    EXPECT_EQ(validated.listBytes(), 0);
  }());
}
}  // namespace
}  // namespace hf3fs::meta::server
