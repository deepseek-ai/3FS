#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>

#include "client/blobdir/BlobDirectory.h"
#include "common/utils/Result.h"
#include "common/utils/StatusCode.h"
#include "lib/api/hf3fs_blob_usrbio.h"

namespace hf3fs::fuse {

static_assert(HF3FS_BLOB_IO_NAME_MAX == blobdir::BlobDirectory::kMaxNameLength);

// The blob bytes USRBIO addresses: puts, read ranges and the blobs a read accepts.
constexpr uint64_t kBlobUsrbioMaxLength = UINT32_MAX;

// A validated blob USRBIO record (lib/api/hf3fs_blob_usrbio.h). The header, name included,
// is copied out of the shared buffer exactly once, so later changes by the submitter
// cannot affect validation; only the data area is used in place.
struct BlobUsrbioRecord {
  uint32_t op = 0;
  std::string name;
  uint8_t *data = nullptr;
  uint32_t dataLen = 0;
  uint32_t blobOff = 0;  // READ only: the IO's file offset
};

inline Result<BlobUsrbioRecord> parseBlobUsrbioRecord(uint8_t *record,
                                                      uint64_t length,
                                                      uint64_t fileOff,
                                                      bool forRead) {
  hf3fs_blob_io header;
  if (!record || length < sizeof(header)) {
    return makeError(StatusCode::kInvalidArg, "blob usrbio record shorter than its header");
  }
  std::memcpy(&header, record, sizeof(header));
  BlobUsrbioRecord parsed;
  parsed.op = header.op;
  switch (header.op) {
    case HF3FS_BLOB_IO_READ:
      if (!forRead) return makeError(StatusCode::kInvalidArg, "blob usrbio read on a write ring");
      break;
    case HF3FS_BLOB_IO_PUT:
    case HF3FS_BLOB_IO_PUT_EXCL:
    case HF3FS_BLOB_IO_DELETE:
      if (forRead) return makeError(StatusCode::kInvalidArg, "blob usrbio mutation on a read ring");
      if (fileOff != 0) return makeError(StatusCode::kInvalidArg, "blob usrbio mutations use file offset 0");
      break;
    default:
      return makeError(StatusCode::kInvalidArg, "unknown blob usrbio op");
  }
  if (header.name_len == 0) {
    return makeError(StatusCode::kInvalidArg, "empty blob name");
  }
  if (header.name_len > HF3FS_BLOB_IO_NAME_MAX) {
    return makeError(MetaCode::kNameTooLong, "blob name too long");
  }
  parsed.name.assign(header.name, header.name_len);
  RETURN_ON_ERROR(blobdir::BlobDirectory::validateName(parsed.name));
  if (header.op == HF3FS_BLOB_IO_DELETE) {
    return parsed;
  }
  const uint64_t dataOff = header.data_off ? header.data_off : sizeof(header);
  if (dataOff < sizeof(header)) {
    return makeError(StatusCode::kInvalidArg, "blob usrbio data overlaps the header");
  }
  if (dataOff > length) {
    return makeError(StatusCode::kInvalidArg, "blob usrbio data starts past the record");
  }
  const uint64_t dataLen = length - dataOff;
  if (fileOff > kBlobUsrbioMaxLength || dataLen > kBlobUsrbioMaxLength - fileOff) {
    return makeError(MetaCode::kFileTooLarge, "blob usrbio addresses at most 4 GiB of a blob");
  }
  parsed.data = record + dataOff;
  parsed.dataLen = uint32_t(dataLen);
  parsed.blobOff = uint32_t(fileOff);
  return parsed;
}

// Report the blob length of a successful read in the record header.
inline void setBlobUsrbioLength(uint8_t *record, uint32_t blobLength) {
  std::memcpy(record + offsetof(hf3fs_blob_io, blob_len), &blobLength, sizeof(blobLength));
}

}  // namespace hf3fs::fuse
