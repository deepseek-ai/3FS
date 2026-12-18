#pragma once

#include <folly/executors/thread_factory/ThreadFactory.h>
#include <memory>
#include <string_view>
#include <vector>

namespace hf3fs {

// Bind each shard to an allowed CPU/memory node, round-robin. Single shards retain their inherited policy.
std::vector<std::shared_ptr<folly::ThreadFactory>> createNumaThreadFactories(
    std::string_view name,
    size_t shards,
    std::shared_ptr<folly::ThreadFactory> baseFactory = nullptr);

}  // namespace hf3fs
