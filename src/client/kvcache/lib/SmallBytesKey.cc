#include "client/kvcache/lib/SmallBytesKey.h"

#include <algorithm>
#include <new>

namespace hf3fs::kvcache::lib {

SmallBytesKey::SmallBytesKey(const uint8_t *src, size_t len)
    : size_(static_cast<uint32_t>(len)) {
  if (len == 0) {
    // Defensive: allow (nullptr, 0); memcpy from nullptr is UB even with n == 0.
    return;
  }
  if (len <= kInlineSize) {
    std::memcpy(inline_, src, len);
  } else {
    heap_ = new uint8_t[len];
    std::memcpy(heap_, src, len);
  }
}

SmallBytesKey::~SmallBytesKey() { delete[] heap_; }

SmallBytesKey::SmallBytesKey(const SmallBytesKey &o)
    : size_(o.size_) {
  if (o.heap_) {
    heap_ = new uint8_t[size_];
    std::memcpy(heap_, o.heap_, size_);
  } else {
    std::memcpy(inline_, o.inline_, size_);
  }
}

SmallBytesKey &SmallBytesKey::operator=(const SmallBytesKey &o) {
  if (this == &o) return *this;
  // It's safe to delete nullptr
  delete[] heap_;
  heap_ = nullptr;
  // Note: alloc failed is regarded as fatal, so don't assign
  // sizing after assign.
  size_ = o.size_;
  if (o.heap_) {
    heap_ = new uint8_t[size_];
    std::memcpy(heap_, o.heap_, size_);
  } else {
    std::memcpy(inline_, o.inline_, size_);
  }
  return *this;
}

SmallBytesKey::SmallBytesKey(SmallBytesKey &&o) noexcept
    : size_(o.size_),
      heap_(o.heap_) {
  if (!o.heap_) {
    std::memcpy(inline_, o.inline_, size_);
  }
  o.heap_ = nullptr;
  o.size_ = 0;
}

SmallBytesKey &SmallBytesKey::operator=(SmallBytesKey &&o) noexcept {
  if (this == &o) return *this;
  delete[] heap_;
  size_ = o.size_;
  heap_ = o.heap_;
  if (!o.heap_) {
    std::memcpy(inline_, o.inline_, size_);
  }
  o.heap_ = nullptr;
  o.size_ = 0;
  return *this;
}

bool SmallBytesKey::operator==(const SmallBytesKey &o) const {
  return size_ == o.size_ && std::memcmp(data(), o.data(), size_) == 0;
}

}  // namespace hf3fs::kvcache::lib
