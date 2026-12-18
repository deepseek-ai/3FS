#pragma once

#include <boost/intrusive/list.hpp>
#include <cstddef>
#include <cstdint>

namespace hf3fs::meta::eviction {

// Least recently used first. A lookup or a new value moves the entry to the
// front; the back is evicted. It needs no per-entry state.
template <class Entry, class Ops>
class LruQueue {
 public:
  static constexpr size_t kStateBytes = 0;
  struct Tuning {};

  void hit(Entry &entry, const Tuning &) { list_.splice(list_.begin(), list_, list_.iterator_to(entry)); }
  void insert(Entry &entry, size_t, uint64_t, const Tuning &) { list_.push_front(entry); }
  void replace(Entry &old, Entry &fresh, size_t, size_t, const Tuning &) {
    list_.erase(list_.iterator_to(old));
    list_.push_front(fresh);
  }
  void erase(Entry &entry, size_t, const Tuning &) { list_.erase(list_.iterator_to(entry)); }
  Entry *evict(size_t, const Tuning &) {
    if (list_.empty()) return nullptr;
    auto &victim = list_.back();
    list_.pop_back();
    return &victim;
  }

 private:
  boost::intrusive::list<Entry, boost::intrusive::constant_time_size<false>> list_;
};

}  // namespace hf3fs::meta::eviction
