#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

#include "KvCacheExport.h"

namespace hf3fs::kvcache::lib {

class HF3FS_KVCACHE_API SmallBytesKey {
  static constexpr size_t kInlineSize = 16;

  uint32_t size_ = 0;
  uint8_t inline_[kInlineSize];
  // Only not null when size_ > kInlineSize.
  uint8_t *heap_ = nullptr;

 public:
  SmallBytesKey() = default;
  SmallBytesKey(const uint8_t *src, size_t len);
  explicit SmallBytesKey(std::span<const uint8_t> s)
      : SmallBytesKey(s.data(), s.size()) {}
  ~SmallBytesKey();

  SmallBytesKey(const SmallBytesKey &o);
  SmallBytesKey &operator=(const SmallBytesKey &o);
  SmallBytesKey(SmallBytesKey &&o) noexcept;
  SmallBytesKey &operator=(SmallBytesKey &&o) noexcept;

  const uint8_t *data() const { return heap_ ? heap_ : inline_; }
  size_t size() const { return size_; }
  bool empty() const { return size_ == 0; }
  bool operator==(const SmallBytesKey &o) const;
};

}  // namespace hf3fs::kvcache::lib
