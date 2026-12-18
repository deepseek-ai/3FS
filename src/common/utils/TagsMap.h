#pragma once

#include <algorithm>
#include <iterator>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "common/utils/TypeTraits.h"

namespace hf3fs {

/// TagsMap — a flat, cache-friendly replacement for `std::map<std::string, std::string>` used for
/// the small user-attribute sets carried on each object (e.g. kvcache blob metadata).
///
/// Storage is a plain `std::vector<std::pair<...>>` (insertion-ordered, contiguous, no per-element
/// node allocation), so building/deserializing and scanning a handful of tags is much cheaper than
/// building and probing a red-black tree. Lookup is a linear scan by design — it is only intended
/// for tiny tag sets.
///
/// It keeps std::map-like semantics: keys are unique, `emplace`/`insert` ignore duplicates, and the
/// usual lookup API (find/at/contains/operator[]) is provided. The underlying `items` vector is
/// PUBLIC so callers that only need to look up a few known keys can do a single linear scan over
/// contiguous memory instead of repeated method calls.
///
/// # Unique-key contract
/// This type performs **no validation of its own** — it is a thin wrapper that only *states* the
/// invariant "the contained (key, value) pairs have unique keys". The guarantee always lives on the
/// producer side:
///   - methods that insert one pair at a time (`emplace`/`insert`) enforce it (dedup, keep first);
///   - constructing from a whole `std::vector<value_type>` copies/moves the pairs in **without**
///     checking or deduplicating — that is the "unsafe" trust boundary, and callers using it MUST
///     already hold a normalized list with unique keys (e.g. the tags of a kvcache-lib WriteRequest,
///     or tags deserialized from on-disk data that was always a unique-keyed map).
///
/// NOTE: unlike std::map, TagsMap is vector-backed, so insertion (`emplace`/`insert`/`operator[]` on
/// a missing key) can reallocate and invalidate existing references and iterators — do not hold them
/// across an insertion.
///
/// Serde note: the type satisfies both the generic `Container` concept and `hf3fs::is_map_v`
/// (specialized at the bottom of this header), so binary serialization goes through the exact same
/// path as std::map (identical on-disk format, so previously written data keeps round-tripping)
/// while readable (JSON/TOML) serialization emits a key->value table. Serialized bytes are NOT
/// canonical: std::map always emits ascending order, whereas TagsMap emits insertion order, so
/// byte-for-byte identity with a std::map only holds when the tags happened to be inserted already
/// sorted. Do not compare or deduplicate content by its serialized bytes.
class TagsMap {
 public:
  using key_type = std::string;
  using mapped_type = std::string;
  using value_type = std::pair<key_type, mapped_type>;
  using size_type = std::vector<value_type>::size_type;
  using difference_type = std::vector<value_type>::difference_type;
  using iterator = std::vector<value_type>::iterator;
  using const_iterator = std::vector<value_type>::const_iterator;
  using reverse_iterator = std::vector<value_type>::reverse_iterator;
  using const_reverse_iterator = std::vector<value_type>::const_reverse_iterator;

  /// Flat backing storage, exposed to allow cache-friendly linear scans over the tags.
  std::vector<value_type> items;

  TagsMap() = default;

  /// Construct from an existing flat vector of (key, value) pairs. The vector is moved in when
  /// passed as an rvalue and copied when passed as an lvalue — so passing an lvalue (as the kvcache
  /// write path does) leaves the caller's vector intact. No validation/dedup happens here: the
  /// caller must guarantee unique keys (unique-key contract above).
  explicit TagsMap(std::vector<value_type> items)
      : items(std::move(items)) {}

  TagsMap &operator=(std::vector<value_type> init) {
    items = std::move(init);
    return *this;
  }

  // ---- container basics (range-for / serde Container handling) ----
  iterator begin() { return items.begin(); }
  const_iterator begin() const { return items.begin(); }
  iterator end() { return items.end(); }
  const_iterator end() const { return items.end(); }
  const_iterator cbegin() const { return items.cbegin(); }
  const_iterator cend() const { return items.cend(); }
  // rbegin/rend are required by serde's generic-Container binary write path (Serde.h), which emits
  // containers in reverse to match std::map's descending iteration order — keep them, removing them
  // would flip the on-disk byte order.
  reverse_iterator rbegin() { return items.rbegin(); }
  const_reverse_iterator rbegin() const { return items.rbegin(); }
  reverse_iterator rend() { return items.rend(); }
  const_reverse_iterator rend() const { return items.rend(); }

  size_type size() const { return items.size(); }
  size_type max_size() const { return items.max_size(); }
  bool empty() const { return items.empty(); }
  void clear() { items.clear(); }
  void reserve(size_type n) { items.reserve(n); }

  // ---- lookups (linear scan) ----
  iterator find(std::string_view key) {
    return std::find_if(items.begin(), items.end(), [&](const value_type &p) { return p.first == key; });
  }
  const_iterator find(std::string_view key) const {
    return std::find_if(items.begin(), items.end(), [&](const value_type &p) { return p.first == key; });
  }

  bool contains(std::string_view key) const { return find(key) != end(); }

  mapped_type &at(std::string_view key) {
    auto it = find(key);
    if (it == end()) {
      throw std::out_of_range("TagsMap::at: key not found");
    }
    return it->second;
  }
  const mapped_type &at(std::string_view key) const {
    auto it = find(key);
    if (it == end()) {
      throw std::out_of_range("TagsMap::at: key not found");
    }
    return it->second;
  }

  mapped_type &operator[](std::string_view key) {
    auto it = find(key);
    if (it != end()) {
      return it->second;
    }
    items.emplace_back(std::string(key), std::string());
    return items.back().second;
  }

  // ---- mutation (unique keys, keep the first value on duplicates, like std::map) ----
  std::pair<iterator, bool> emplace(key_type key, mapped_type value) {
    auto it = find(key);
    if (it != end()) {
      return {it, false};
    }
    items.emplace_back(std::move(key), std::move(value));
    return {std::prev(items.end()), true};
  }

  std::pair<iterator, bool> insert(const value_type &value) {
    auto it = find(value.first);
    if (it != end()) {
      return {it, false};
    }
    items.push_back(value);
    return {std::prev(items.end()), true};
  }
  std::pair<iterator, bool> insert(value_type &&value) {
    auto it = find(value.first);
    if (it != end()) {
      return {it, false};
    }
    items.push_back(std::move(value));
    return {std::prev(items.end()), true};
  }
  // Hint-taking overloads for std::inserter (serde deserialization). The hint is ignored; lookups
  // are linear scans anyway.
  iterator insert(const_iterator, const value_type &value) { return insert(value).first; }
  iterator insert(const_iterator, value_type &&value) { return insert(std::move(value)).first; }

  /// Map-like equality: same keys with the same values, regardless of insertion order.
  bool operator==(const TagsMap &o) const {
    if (items.size() != o.items.size()) {
      return false;
    }
    for (const auto &p : items) {
      auto it = o.find(p.first);
      if (it == o.end() || it->second != p.second) {
        return false;
      }
    }
    return true;
  }
  bool operator!=(const TagsMap &o) const { return !(*this == o); }
};

// Register TagsMap with the map trait so serde treats it like std::map (readable key->value tables)
// while the generic `Container` handling keeps its binary format identical to std::map.
template <>
inline constexpr bool is_map_v<TagsMap> = true;

}  // namespace hf3fs
