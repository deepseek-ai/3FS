#pragma once

#include <cstring>
#include <optional>
#include <vector>

#include "fbs/meta/Schema.h"

namespace hf3fs::lib::agent::detail {
// The caller must keep the read view stable while collecting and filling holes.
template <typename Io>
void concatIoRes(bool read,
                 std::vector<ssize_t> &res,
                 const Io &ios,
                 bool allowHoles,
                 std::vector<bool> *hasChunkNotFound) {
  ssize_t lastIovIdx = -1;
  bool inHole = false;
  std::optional<size_t> holeIo;
  size_t holeOff = 0;
  size_t holeSize = 0;
  ssize_t iovIdx = 0;
  for (size_t i = 0; i < ios.size(); ++i, lastIovIdx = iovIdx) {
    const auto &io = ios[i];
    iovIdx = reinterpret_cast<ssize_t>(io.userCtx);
    if (lastIovIdx != iovIdx) {
      inHole = false;
      holeIo.reset();
      holeOff = 0;
      holeSize = 0;
    }
    uint32_t iolen = 0;
    if (io.result.lengthInfo) {
      iolen = *io.result.lengthInfo;
      XLOGF(DBG,
            "res[{}] {} before io[{}] {} io requests len {} reports len {} last iov idx {} in hole {}",
            iovIdx,
            (void *)&res[iovIdx],
            i,
            res[iovIdx],
            io.length,
            iolen,
            lastIovIdx,
            inHole);
      if (res[iovIdx] >= 0 && iolen > 0 && inHole && lastIovIdx == iovIdx) {
        // the front part of the data read from a chunk can never be part of a hole when anything is read from the chunk
        // storage server promises that, or how can it tell us that it only reads into the buffer from the middle?
        // so the hole size always ends at the last chunk end, and we can add it to res to calc the correct read size
        // and if the hole is not a hole, but the eof, the prev res will be the no. of bytes read from the file

        const auto &lastIo = ios[i - 1];
        auto lastChunk = meta::ChunkId::unpack(lastIo.chunkId.data());
        auto chunk = meta::ChunkId::unpack(io.chunkId.data());
        XLOGF(ERR,
              "found hole when {}ing inode id {}, hole starts before chunk idx {} chain id {} got {}_B in chunk "
              "idx {} / {} chain id {} after hole iov idx {} last iov idx {} hole io idx {} off in first io {} size {}",
              read ? "read" : "writ",
              lastChunk->inode().u64(),
              lastChunk->chunk(),
              lastIo.routingTarget.chainId,
              iolen,
              chunk->inode().u64(),
              chunk->chunk(),
              io.routingTarget.chainId,
              iovIdx,
              lastIovIdx,
              *holeIo,
              holeOff,
              holeSize);

        if (read && allowHoles) {  // zerofill the hole we found
          auto &hio = ios[*holeIo];
          memset(hio.data + holeOff, 0, hio.length - holeOff);
          // holeSize -= hio.length - holeOff;
          for (size_t j = *holeIo + 1; j < i; ++j) {
            memset(ios[j].data, 0, ios[j].length);
          }

          res[iovIdx] += holeSize;

          inHole = false;  // out of hole now, but we may begin a new hole
          holeIo = std::nullopt;
        } else {
          res[iovIdx] = -static_cast<ssize_t>(ClientAgentCode::kHoleInIoOutcome);
        }
      }
    } else if (read && io.result.lengthInfo.error().code() == StorageClientCode::kChunkNotFound) {
      if (hasChunkNotFound) {
        (*hasChunkNotFound)[iovIdx] = true;
      }
      XLOGF(DBG, "chunk #{} not found", i);
    } else {
      XLOGF(DBG, "chunk #{} io failed {}", i, io.result.lengthInfo.error().describe());
      if (res[iovIdx] >= 0) {
        res[iovIdx] = -static_cast<ssize_t>(io.result.lengthInfo.error().code());
      }
    }

    if (res[iovIdx] < 0) {
      continue;
    }

    if (iolen < io.length) {  // shorter than expected
      inHole = true;
      if (!holeIo) {
        holeIo = i;
        holeOff = iolen;
        holeSize = 0;
      }
      holeSize += io.length - iolen;
      // if (read && allowHoles) {  // partial read should mean chunk's not filled, or it should be an error
      //   iolen = io.length;
      // }
    }
    res[iovIdx] += iolen;
  }
}

}  // namespace hf3fs::lib::agent::detail
