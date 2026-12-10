#pragma once

#include <memory>
#include <variant>

#include "client/storage/StorageClient.h"
#include "lib/common/Shm.h"

namespace hf3fs::fuse {

// Offset view into a GDR-registered GPU IOV. Holding it keeps the MR alive until the IO finishes.
struct GpuBufForIO {
  std::shared_ptr<storage::client::IOBuffer> buf;
  size_t off = 0;

  uint8_t *ptr() const { return buf ? buf->dataAtOffset(off) : nullptr; }
  Result<storage::client::IOBuffer *> memh(size_t len) const {
    if (!buf || off > buf->size() || len > buf->size() - off) {
      return makeError(StatusCode::kInvalidArg, "invalid GPU buf off and/or io len");
    }
    return buf.get();
  }
};

using IoBufForIO = std::variant<lib::ShmBufForIO, GpuBufForIO>;

}  // namespace hf3fs::fuse
