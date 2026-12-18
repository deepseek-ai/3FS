#pragma once

#include <cstddef>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace hf3fs::fuse {

// A reverse trie lets a lookup stop at the first matching suffix or missing byte.
class SessionlessSuffixes {
 public:
  SessionlessSuffixes() = default;

  explicit SessionlessSuffixes(const std::vector<std::string> &suffixes) {
    for (const auto &suffix : suffixes) {
      if (suffix.empty()) continue;
      std::size_t node = 0;
      for (auto byte = suffix.rbegin(); byte != suffix.rend(); ++byte) {
        auto [edge, inserted] = nodes_[node].children.try_emplace(*byte, nodes_.size());
        node = edge->second;
        if (inserted) nodes_.emplace_back();
      }
      nodes_[node].matches = true;
    }
  }

  bool matches(std::string_view name) const {
    std::size_t node = 0;
    for (auto byte = name.rbegin(); byte != name.rend(); ++byte) {
      const auto &children = nodes_[node].children;
      auto edge = children.find(*byte);
      if (edge == children.end()) return false;
      node = edge->second;
      if (nodes_[node].matches) return true;
    }
    return false;
  }

 private:
  struct Node {
    std::map<char, std::size_t> children;
    bool matches = false;
  };
  std::vector<Node> nodes_{1};
};

}  // namespace hf3fs::fuse
