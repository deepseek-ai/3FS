#pragma once

#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/Collect.h>
#include <gtest/gtest.h>
#include <memory>
#include <span>

#include "common/utils/CPUExecutorGroup.h"
#include "meta/components/MetaCache.h"
#include "meta_cache_directory/client/ControlView.h"
#include "meta_cache_directory/client/Directory.h"
#include "meta_cache_directory/client/Validator.h"
#include "meta_cache_directory/client/Writer.h"
#include "meta_cache_directory/common/ControlStore.h"
#include "tests/meta/CacheConfig.h"
#include "tests/meta_cache_directory/common/ControlTestHelpers.h"

namespace hf3fs::meta::server {

// The client half of the cache, wired exactly as MetaServer does it over a
// Directory a test provides: ControlStore -> ControlView -> Validator/Writer ->
// MetaCache. Every given shard is activated concurrently so the fixture pays
// the control transition wait once.
struct CacheStack {
  std::unique_ptr<meta_cache_directory::ControlStore> store;
  std::unique_ptr<CPUExecutorGroup> executor;
  std::unique_ptr<meta_cache_directory::client::ControlView> view;
  std::unique_ptr<meta_cache_directory::client::Writer> writer;
  std::unique_ptr<meta_cache_directory::client::Validator> validator;
  std::shared_ptr<MetaCache> metaCache;

  // Real FDB transitions; only the permit duration (2s, double for the
  // transition wait) is shortened for tests.
  Result<Void> start(kv::IKVEngine &engine,
                     meta_cache_directory::client::Directory &directory,
                     std::span<const meta_cache_directory::ShardDescriptor> shards,
                     size_t listPageSize,
                     std::string_view executorName) {
    store = std::make_unique<meta_cache_directory::ControlStore>(
        meta_cache_directory::ControlStore::forTesting(engine, 2_s, 4_s));
    RETURN_ON_ERROR(folly::coro::blockingWait([&]() -> CoTryTask<void> {
      std::vector<CoTryTask<meta_cache_directory::Control>> tasks;
      for (const auto &shard : shards) tasks.push_back(meta_cache_directory::activate(*store, shard));
      for (auto &result : co_await folly::coro::collectAllRange(std::move(tasks))) CO_RETURN_ON_ERROR(result);
      co_return Void{};
    }()));
    executor = std::make_unique<CPUExecutorGroup>(2, String(executorName));
    view = std::make_unique<meta_cache_directory::client::ControlView>(*store);
    RETURN_ON_ERROR(folly::coro::blockingWait(view->refresh()));
    if (!view->start(*executor)) return makeError(StatusCode::kUnknown, "control view did not start");
    writer = std::make_unique<meta_cache_directory::client::Writer>(directory, *view);
    validator = std::make_unique<meta_cache_directory::client::Validator>(directory, *view);
    // The engine supplies fresh read versions for re-enable refreshes.
    metaCache = std::make_shared<MetaCache>(*validator, TestCacheConfig(64 << 20, 64, listPageSize), &engine);
    return Void{};
  }

  // Drain accepted writers before stopping permit refresh and their dependencies.
  void stop() {
    if (writer) folly::coro::blockingWait(writer->stop());
    if (view) folly::coro::blockingWait(view->stop());
    writer.reset();
    view.reset();
  }
};

}  // namespace hf3fs::meta::server
