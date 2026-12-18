#pragma once

#include <cstdint>
#include <span>
#include <sys/types.h>

#include "common/utils/Coroutine.h"
#include "fbs/meta/Schema.h"

namespace hf3fs::storage::client {
class IOBuffer;
}  // namespace hf3fs::storage::client

namespace hf3fs::fuse {

// One USRBIO submission addressed to a blob directory's `.hf3fs_usrbio` control file.
// The record [record, record + length) lies in the
// submitter's registered buffer, `buffer` is that buffer's registration.
struct BlobUsrbioIo {
  uint64_t fileIid = 0;
  uint64_t fileOff = 0;
  uint8_t *record = nullptr;
  uint64_t length = 0;
  storage::client::IOBuffer *buffer = nullptr;
  ssize_t result = 0;  // bytes or a negative status code, like IoRing results
};

inline bool isBlobUsrbio(uint64_t fileIid) {
  return meta::InodeId(fileIid).virtTag() == meta::InodeId::VirtTag::kBlobUsrbio;
}

// Serve a ring job's blob submissions concurrently through the single-blob APIs, on
// behalf of the ring owner `ui`. Read rings accept READ records, write rings PUT/PUT_EXCL/DELETE records.
CoTask<void> processBlobUsrbio(const meta::UserInfo &ui, bool forRead, std::span<BlobUsrbioIo> ios);

}  // namespace hf3fs::fuse
