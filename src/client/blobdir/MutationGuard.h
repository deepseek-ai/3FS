#pragma once

#include <folly/logging/xlog.h>
#include <string_view>

#include "client/blobdir/BlobDirectory.h"
#include "fbs/storage/ChunkIdPrefix.h"

namespace hf3fs::blobdir::detail {

enum class MutationChunkKind { Data, Index, CommitMarker };

inline bool hasBlobDirPrefix(std::string_view bytes, storage::ChunkIdPrefix type) {
  return bytes.size() >= 2 && uint8_t(bytes[0]) == uint8_t(type) &&
         uint8_t(bytes[1]) == uint8_t(storage::DataChunkSubtype::BlobDir);
}

// Decode the inode independently of the id builders; do not infer the expected
// inode from another id in the same batch, since the entire batch could be wrong.
inline bool hasExpectedInode(std::string_view bytes, meta::InodeId expectedInode) {
  if (bytes.size() < 10) return false;
  uint64_t inode = 0;
  for (size_t i = 2; i < 10; ++i) inode = (inode << 8) | uint8_t(bytes[i]);
  return inode == expectedInode.u64();
}

// Validate at mutation boundaries, independently of the chunk-id builders. In
// particular, Data alone is insufficient: ordinary files share its first byte.
inline Result<Void> validateMutationChunkId(const storage::ChunkId &id,
                                            MutationChunkKind kind,
                                            meta::InodeId expectedInode) {
  const std::string_view bytes = id.data();
  bool valid = false;
  if (kind == MutationChunkKind::Data) {
    valid = hasBlobDirPrefix(bytes, storage::ChunkIdPrefix::Data) && bytes.size() == BlobDirectory::kDataIdLength;
  } else if (hasBlobDirPrefix(bytes, storage::ChunkIdPrefix::BlobDirIndex) && bytes.size() >= 11) {
    const auto nameLength = uint8_t(bytes[10]);
    if (kind == MutationChunkKind::CommitMarker) {
      valid = nameLength == 0 && bytes.size() == 27;
    } else {
      valid = nameLength != 0 && bytes.size() == 11 + size_t(nameLength) &&
              !BlobDirectory::validateName(bytes.substr(11)).hasError();
    }
  }
  if (!valid || !hasExpectedInode(bytes, expectedInode)) {
    auto message = fmt::format("refusing blob directory {} mutation of invalid chunk id {} (kind {})",
                               expectedInode,
                               id,
                               int(kind));
    XLOGF(CRITICAL, "{}", message);
    return makeError(StatusCode::kInvalidArg, std::move(message));
  }
  return Void{};
}

// Only whole-directory prefixes (type/subtype/inode) and data-generation
// prefixes (plus UUID) may be swept. Checking just the first id would allow a
// range to escape into another directory or namespace. The exclusive endpoint
// may carry into the next inode/subtype for all-0xff suffixes, so validate the
// exact prefix successor instead of requiring the endpoint's prefix to match.
inline Result<Void> validateMutationRange(const std::pair<storage::ChunkId, storage::ChunkId> &range,
                                          meta::InodeId expectedInode) {
  const std::string_view begin = range.first.data();
  const bool data = hasBlobDirPrefix(begin, storage::ChunkIdPrefix::Data);
  const bool index = hasBlobDirPrefix(begin, storage::ChunkIdPrefix::BlobDirIndex);
  if (((data || index) && begin.size() == 10) || (data && begin.size() == 26)) {
    if (hasExpectedInode(begin, expectedInode) && range.first < range.second &&
        range.second == range.first.incrementedAsBigEndian()) {
      return Void{};
    }
  }
  auto message = fmt::format("refusing blob directory {} mutation of invalid range [{}, {})",
                             expectedInode,
                             range.first,
                             range.second);
  XLOGF(CRITICAL, "{}", message);
  return makeError(StatusCode::kInvalidArg, std::move(message));
}

}  // namespace hf3fs::blobdir::detail
