#pragma once

#include <algorithm>
#include <optional>
#include <span>
#include <unordered_map>
#include <utility>
#include <vector>

#include "client/kvcache/KvCacheClient.h"

namespace hf3fs::kvcache {

/// Optional, caller-serialized CHECK index. Each ID must name the entire
/// prefix through that block (including the reuse domain), not just its tail.
/// Use blobKeyToChunkId(makePhysicalKey(table, key)) for both reads and GC.
/// Keep the index local to one routing domain. It does not pin storage.
class KvCachePrefixIndex {
 public:
  struct Block {
    storage::ChunkId id;
    storage::ETag etag;
  };

  using ReadResult = Result<std::optional<KvBlobReadRsp>>;

  /// Publish confirmed blocks in parent-first order. The owner serializes
  /// writes and discards superseded completions before calling this method.
  /// Replacing a live version requires invalidating it and its subtree first.
  bool publish(const Block &block, const Block *parent = nullptr) {
    if (block.etag.empty() || block.id.data().empty()) return false;
    Node *p = nullptr;
    if (parent) {
      auto it = nodes_.find(parent->id);
      if (it == nodes_.end() || it->second.etag != parent->etag) return false;
      p = &it->second;
    }
    auto [it, inserted] = nodes_.try_emplace(block.id);
    auto &node = it->second;
    if (!inserted) {
      return node.etag == block.etag && (parent ? node.parent == parent->id : !node.parent);
    }
    node.etag = block.etag;
    if (p) {
      node.parent = parent->id;
      node.depth = p->depth + 1;
      p->children.push_back(block.id);
    }
    return true;
  }

  /// Binary search is valid only for an ordered path of prefix IDs.
  /// A hit estimates routing cost. It is never proof of readability.
  size_t match(std::span<const storage::ChunkId> path) const {
    return match(path.size(), [&](size_t i) -> const auto & { return path[i]; });
  }

  /// Materialize only the probed physical IDs on the hot CHECK path.
  template <typename KeyAt>
  size_t match(size_t count, KeyAt keyAt) const {
    size_t lo = 0, hi = count;
    while (lo < hi) {
      auto mid = lo + (hi - lo + 1) / 2;
      auto it = nodes_.find(keyAt(mid - 1));
      if (it != nodes_.end() && it->second.depth == mid) {
        lo = mid;
      } else {
        hi = mid - 1;
      }
    }
    return lo;
  }

  size_t size() const { return nodes_.size(); }

  void reserve(size_t count) { nodes_.reserve(count); }

  std::optional<storage::ETag> version(const storage::ChunkId &id) const {
    auto it = nodes_.find(id);
    if (it == nodes_.end()) return std::nullopt;
    return it->second.etag;
  }

  /// Capture the versions when preparing the actual batch, after routing.
  /// Stop if the path changed or a caller spliced two branches together.
  std::vector<Block> plan(std::span<const storage::ChunkId> candidate) const {
    return plan(candidate.size(), [&](size_t i) -> const auto & { return candidate[i]; });
  }

  template <typename KeyAt>
  std::vector<Block> plan(size_t count, KeyAt keyAt) const {
    std::vector<Block> blocks;
    blocks.reserve(count);
    for (size_t i = 0; i < count; ++i) {
      auto id = keyAt(i);
      auto it = nodes_.find(id);
      if (it == nodes_.end()) break;
      const auto &node = it->second;
      if (!node.follows(blocks)) break;
      blocks.push_back({std::move(id), node.etag});
    }
    return blocks;
  }

  /// Called for a confirmed (blobId, etag) GC_DELETE or a definitive read
  /// miss. Ignore legacy unversioned, duplicate and out-of-order hints.
  bool invalidate(const storage::ChunkId &id, const storage::ETag &etag) {
    auto it = nodes_.find(id);
    if (it == nodes_.end() || it->second.etag != etag) return false;
    if (it->second.parent) {
      auto parent = nodes_.find(*it->second.parent);
      std::erase(parent->second.children, id);
    }
    // Erase all direct lookup entries, not just the edge into the subtree.
    // Iterate to avoid recursive destruction on long prompts.
    auto pending = std::move(it->second.children);
    nodes_.erase(it);
    while (!pending.empty()) {
      auto child = nodes_.find(pending.back());
      pending.pop_back();
      for (auto &next : child->second.children) pending.push_back(std::move(next));
      nodes_.erase(child);
    }
    return true;
  }

  /// Consume ordered full-read results for a plan. Never jump a hole. An
  /// I/O error or short read limits this request without evicting shared data.
  /// The caller must still validate the application layout and model state.
  size_t confirm(std::span<const Block> blocks, std::span<const ReadResult> reads) {
    size_t n = 0;
    for (; n < std::min(blocks.size(), reads.size()); ++n) {
      const auto &block = blocks[n];
      auto it = nodes_.find(block.id);
      if (it == nodes_.end() || it->second.etag != block.etag || !it->second.follows(blocks.first(n))) break;
      const auto &read = reads[n];
      if (!read) break;
      if (!*read || (*read)->meta.etag != block.etag) {
        invalidate(block.id, block.etag);
        break;
      }
      if ((*read)->dataLength == 0 || (*read)->dataLength != (*read)->meta.length) break;
    }
    return n;
  }

 private:
  struct Node {
    storage::ETag etag;
    std::optional<storage::ChunkId> parent;
    size_t depth = 1;
    std::vector<storage::ChunkId> children;

    bool follows(std::span<const Block> prefix) const {
      return depth == prefix.size() + 1 && (prefix.empty() || parent == prefix.back().id);
    }
  };

  std::unordered_map<storage::ChunkId, Node> nodes_;
};

}  // namespace hf3fs::kvcache
