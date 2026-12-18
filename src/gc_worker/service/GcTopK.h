#pragma once

#include <algorithm>
#include <cstddef>
#include <vector>

namespace hf3fs::gc_worker::server {

/// Select entries in ranking order without copying the map's keys or values.
/// compare(a, b) is true when a ranks ahead of b. The heap keeps its lowest
/// ranked entry at the front, using O(k) additional memory. Returned pointers
/// remain valid only while the corresponding map entries remain valid.
template <typename Map, typename Compare>
std::vector<const typename Map::value_type *> selectTopK(const Map &entries, size_t k, Compare compare) {
  using Entry = typename Map::value_type;
  std::vector<const Entry *> top;
  k = std::min(k, entries.size());
  if (k == 0) {
    return top;
  }
  top.reserve(k);
  auto rankBefore = [&](const Entry *left, const Entry *right) { return compare(*left, *right); };
  for (const auto &entry : entries) {
    if (top.size() < k) {
      top.push_back(&entry);
      std::push_heap(top.begin(), top.end(), rankBefore);
    } else if (compare(entry, *top.front())) {
      std::pop_heap(top.begin(), top.end(), rankBefore);
      top.back() = &entry;
      std::push_heap(top.begin(), top.end(), rankBefore);
    }
  }
  std::sort_heap(top.begin(), top.end(), rankBefore);
  return top;
}

}  // namespace hf3fs::gc_worker::server
