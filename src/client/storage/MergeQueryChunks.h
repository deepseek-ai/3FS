#pragma once

#include <queue>

#include "StorageClient.h"

namespace hf3fs::storage::client::detail {

// Each input is sorted by chunk ID. Its position is the user's chain order,
// independent of how requests were batched, scheduled, or retried.
inline MergeQueryChunksRsp mergeQueryResults(std::span<ListChunksOp> ops, uint32_t maxCount) {
  using Cursor = std::pair<size_t, size_t>;
  auto greater = [&ops](const Cursor &left, const Cursor &right) {
    const auto &l = ops[left.first].result.chunkMetaVec[left.second].chunkId;
    const auto &r = ops[right.first].result.chunkMetaVec[right.second].chunkId;
    return l != r ? l > r : left.first > right.first;
  };
  std::priority_queue<Cursor, std::vector<Cursor>, decltype(greater)> heap(greater);
  for (size_t i = 0; i < ops.size(); ++i) {
    if (!ops[i].result.chunkMetaVec.empty()) heap.emplace(i, 0);
  }

  MergeQueryChunksRsp response;
  while (!heap.empty() && response.chunks.size() < maxCount) {
    auto [source, index] = heap.top();
    heap.pop();
    auto &op = ops[source];
    response.chunks.push_back({op.chainId(), std::move(op.result.chunkMetaVec[index])});
    if (++index < op.result.chunkMetaVec.size()) heap.emplace(source, index);
  }
  return response;
}

}  // namespace hf3fs::storage::client::detail
