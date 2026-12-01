#pragma once

#include <cstdint>
#include <functional>
#include <vector>

#include "common/utils/Result.h"
#include "fbs/mgmtd/RoutingInfo.h"
#include "fbs/meta/Schema.h"
#include "fbs/storage/Common.h"

namespace hf3fs::native {

/**
 * Pure offset->chunk decomposition, extracted as a free function so it is
 * unit-testable without a live cluster (only needs an Inode + RoutingInfo,
 * both plain data). This is the same math as fuse/PioV::chunkIo, pulled out
 * so both the native client and (later) the FUSE path can share it.
 *
 * For each chunk intersecting [off, off+len), invokes `consume` with:
 *   (chainId, chunkId, chunkSize, chunkOff, chunkLen)
 *
 * track: replica track selector (0 = primary), matches File::getChainId.
 *
 * Returns the first error from File::getChainId/getChunkId, or a consumer
 * error propagated verbatim.
 */
Result<Void> chunkIo(const meta::Inode &inode,
                     const flat::RoutingInfo &routing,
                     uint64_t off,
                     uint64_t len,
                     uint16_t track,
                     const std::function<Result<Void>(storage::ChainId, storage::ChunkId, uint32_t, uint32_t, uint32_t)> &consume);

/** Split [off, off+len) into (chunkOff-in-file, len) pairs per chunk — the
 *  metadata-free portion of chunkIo, exposed for tests. */
struct ChunkSpan {
  storage::ChunkId chunkId;
  uint32_t chunkOff;  // offset within the chunk
  uint32_t len;       // bytes to read/write in this chunk
};
Result<std::vector<ChunkSpan>> chunkSpans(const meta::Inode &inode, uint64_t off, uint64_t len);

}  // namespace hf3fs::native
