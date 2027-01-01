#pragma once

#include "client/kvcache/FragmentLayout.h"
#include "client/storage/gdr/CudaContext.h"

namespace hf3fs::kvcache::detail {

// Host pools reserve k+m fragments. A CUDA slice owns only the logical bytes;
// the partial data fragment (including all padding) and parity must not spill
// into the next slice. A healthy aligned data-only read needs no workspace.
class ECBuffer : public FragmentLayout {
 public:
  ECBuffer(net::RDMABuf data, uint64_t length, uint32_t k, uint32_t m)
      : FragmentLayout(length, k, m, data.isCuda()),
        data(std::move(data)) {}

  Result<Void> validate() const {
    if (!fragmentLen || fragmentLen > UINT32_MAX || data.size() < userBytes()) {
      return makeError(StorageClientCode::kInvalidArg, "invalid EC buffer size");
    }
    return Void{};
  }

  bool needsScratch(std::span<const uint32_t> indices) const {
    if (scratch || direct == total) return false;
    return direct < k || std::ranges::any_of(indices, [&](uint32_t i) { return i >= direct; });
  }

  Result<Void> prepare() {
    if (direct < total && !scratch) {
      auto buf = data.cuda()->workspace(scratchBytes());
      RETURN_ON_ERROR(buf);
      scratch = std::move(*buf);
    }
    return Void{};
  }

  uint8_t *address(uint32_t i) const {
    auto base = i < direct ? data.address() : scratch.address();
    return reinterpret_cast<uint8_t *>(reinterpret_cast<uintptr_t>(base) + offset(i));
  }

  net::RDMABuf fragment(uint32_t i) const { return (i < direct ? data : scratch).subrange(offset(i), fragmentLen); }

  // Very short blobs can have multiple padding-only fragments. Copy the
  // remaining logical bytes once and clear the entire padded data suffix.
  Result<Void> copyTail(bool encoding) const {
    if (direct >= k) return Void{};
    auto tail = data.subrange(size_t(direct) * fragmentLen, this->tail());
    auto padded = scratch.first(size_t(k - direct) * fragmentLen);
    return encoding ? data.cuda()->copy(padded, tail, tail.size(), true) : data.cuda()->copy(tail, padded, tail.size());
  }

  net::RDMABuf data, scratch;
};

}  // namespace hf3fs::kvcache::detail
