#pragma once

#include <algorithm>
#include <array>
#include <folly/experimental/coro/BlockingWait.h>
#include <functional>
#include <gtest/gtest.h>
#include <memory>

#include "meta/components/MetaCache.h"
#include "tests/GtestHelpers.h"
#include "tests/meta/CacheStack.h"
#include "tests/meta/MetaTestBase.h"
#include "tests/meta_cache_directory/common/ControlTestHelpers.h"
#include "tests/meta_cache_directory/common/MemoryDirectory.h"

namespace hf3fs::meta::server {

// A test-only read hook between the cached operation's successive lookups.
// Forwarding stays identical when no hook is installed.
class CachedOpDirectory final : public meta_cache_directory::client::Directory {
 public:
  using Directory = meta_cache_directory::client::Directory;
  using WordRead = meta_cache_directory::client::WordRead;
  explicit CachedOpDirectory(Directory &base)
      : base_(base) {}

  CoTryTask<std::vector<meta_cache_directory::client::BeginResult>> beginBatch(
      std::vector<meta_cache_directory::client::Registration> requests) override {
    co_return co_await base_.beginBatch(std::move(requests));
  }
  CoTryTask<std::vector<Result<Void>>> finishBatch(
      std::vector<meta_cache_directory::client::Completion> requests) override {
    co_return co_await base_.finishBatch(std::move(requests));
  }
  CoTask<void> readWords(std::span<const WordRead> reads, std::span<Result<uint64_t>> words) override {
    if (beforeRead) beforeRead(reads);
    co_await base_.readWords(reads, words);
  }
  CoTryTask<std::vector<Result<Void>>> probeBatch(std::vector<meta_cache_directory::ShardDescriptor> shards) override {
    co_return co_await base_.probeBatch(std::move(shards));
  }
  std::function<void(std::span<const WordRead>)> beforeRead;

 private:
  Directory &base_;
};

// The whole meta stack over the cache: every shard is served by one in-process
// directory, mock metas read through MetaCache and write through the
// cache-aware engine, exactly as MetaServer wires them. The control plane,
// fence barriers and tracked transactions run on the backend engine, so the
// same tests cover FDB and MemKV.
template <typename KV>
class CachedOpTestBase : public MetaTestBase<KV> {
 protected:
  // Small pages so that a handful of entries spans several of them.
  static constexpr size_t kPageSize = 3;

  void SetUp() override {
    MetaTestBase<KV>::SetUp();
    if (this->HasFatalFailure() || this->IsSkipped()) return;
    config_.mock_meta().meta_cache().set_enable_read(true);
    config_.mock_meta().meta_cache().set_list_page_size(kPageSize);
    config_.mock_meta().set_acl_cache_time(0_s);  // parents go through the cache too

    std::vector<meta_cache_directory::ShardDescriptor> shards;
    for (uint32_t shard = 0; shard < meta_cache_directory::Layout::shardCount(); ++shard)
      shards.push_back(directory_.descriptorOf(shard));
    ASSERT_OK(stack_.start(*this->kvEngine(), hookedDirectory_, shards, kPageSize, "cached_op"));
    cacheAware_ = std::make_shared<CacheAwareKVEngine>(this->kvEngine(), *stack_.writer, *stack_.metaCache);
  }

  void TearDown() override {
    stack_.stop();
    MetaTestBase<KV>::TearDown();
  }

  // Mock metas over the cache-aware engine; the cluster must be destroyed
  // before the writer stops, so tests keep it on their own stack.
  MockCluster createCluster() { return MockCluster::create(cacheAware_, config_, stack_.metaCache); }

  // A file inode for tests that write the store directly.
  static Inode file(InodeId id) {
    return Inode::newFile(id,
                          Acl::root(),
                          meta::Layout::newChainList(512 << 10, {flat::ChainId(100001)}),
                          UtcClock::now());
  }
  // The local copy of an inode, if it validates now.
  CoTask<std::optional<Inode>> cached(InodeId id) {
    auto txn = cacheAware_->createReadonlyTransaction();
    auto cached = co_await stack_.metaCache->tryInode([&]() -> IReadOnlyTransaction & { return *txn; },
                                                      id,
                                                      [](const Inode &) -> CoTask<bool> { co_return true; });
    co_return std::move(cached.inode);
  }
  void erase(InodeId id) {
    const std::array<String, 1> keys{Inode::packKey(id)};
    stack_.metaCache->erase(keys);
  }

  // Every registration the writer began is finished, so directory words of
  // past writes carry versions rather than LOCKED.
  void expectFinished() { EXPECT_EQ(directory_.finishCalls, directory_.beginCalls); }

  // Earlier dentry/list/parent reads remain unsampled; the chosen inode hit
  // switches sampling on immediately before that lookup completes validation.
  void auditAtInode(InodeId id) {
    stack_.metaCache->setAuditOptions(0.0, 64);
    const auto bucket = meta_cache_directory::Dependency::point(Inode::packKey(id)).bucket();
    hookedDirectory_.beforeRead = [this, bucket](std::span<const CachedOpDirectory::WordRead> reads) {
      for (const auto &read : reads) {
        if (read.bucket == bucket) stack_.metaCache->setAuditOptions(1.0, 64);
      }
    };
  }

  MockCluster::Config config_;
  meta_cache_directory::test::AllShardsDirectory directory_;
  CachedOpDirectory hookedDirectory_{directory_};
  CacheStack stack_;
  std::shared_ptr<CacheAwareKVEngine> cacheAware_;
};

// MemKV needs no FDB cluster; the FDB variant skips without one.
using CachedOpTestTypes = ::testing::Types<kv::fdb::DB, kv::mem::MemKV>;

}  // namespace hf3fs::meta::server
