#include "lib/native_client/ChunkIo.h"

namespace hf3fs::native {

Result<std::vector<ChunkSpan>> chunkSpans(const meta::Inode &inode, uint64_t off, uint64_t len) {
  if (!inode.isFile()) {
    return makeError(MetaCode::kNotFile, "not a file");
  }
  const auto &file = inode.asFile();
  const uint64_t chunkSize = file.layout.chunkSize;
  if (chunkSize == 0) {
    return makeError(MetaCode::kInvalidFileLayout, "chunk size = 0");
  }

  std::vector<ChunkSpan> spans;
  spans.reserve(len / chunkSize + 2);

  uint64_t remaining = len;
  uint64_t cur = off;
  while (remaining > 0) {
    const uint32_t chunkOff = (uint32_t)(cur % chunkSize);
    const uint32_t n = (uint32_t)std::min<uint64_t>(chunkSize - chunkOff, remaining);
    auto chunkRes = file.getChunkId(inode.id, cur);
    RETURN_ON_ERROR(chunkRes);
    spans.push_back(ChunkSpan{storage::ChunkId((*chunkRes).pack()), chunkOff, n});
    cur += n;
    remaining -= n;
  }
  return spans;
}

Result<Void> chunkIo(const meta::Inode &inode,
                     const flat::RoutingInfo &routing,
                     uint64_t off,
                     uint64_t len,
                     uint16_t track,
                     const std::function<Result<Void>(storage::ChainId, storage::ChunkId, uint32_t, uint32_t, uint32_t)> &consume) {
  if (!inode.isFile()) {
    return makeError(MetaCode::kNotFile, "not a file");
  }
  const auto &file = inode.asFile();
  const uint64_t chunkSize = file.layout.chunkSize;
  if (chunkSize == 0) {
    return makeError(MetaCode::kInvalidFileLayout, "chunk size = 0");
  }

  auto spansRes = chunkSpans(inode, off, len);
  RETURN_ON_ERROR(spansRes);

  uint64_t cur = off;
  for (const auto &span : *spansRes) {
    auto chainRes = file.getChainId(inode, cur, routing, track);
    RETURN_ON_ERROR(chainRes);
    RETURN_ON_ERROR(consume(*chainRes, span.chunkId, (uint32_t)chunkSize, span.chunkOff, span.len));
    cur += span.len;
  }
  return Void{};
}

}  // namespace hf3fs::native
