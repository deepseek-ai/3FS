#pragma once

#include <set>

#include "client/blobdir/Internal.h"
#include "client/blobdir/PutSession.h"

namespace hf3fs::tests {

// Test convenience: exercise the same streaming API used by FUSE.
inline CoTryTask<void> putBlob(blobdir::BlobDirectory &dir,
                               const flat::UserInfo &user,
                               meta::InodeId dirId,
                               const meta::Layout &layout,
                               std::string_view name,
                               blobdir::BlobDirectory::PutMode mode,
                               uint8_t *data,
                               uint64_t length,
                               storage::client::IOBuffer *buffer,
                               bool enableCommitMarker = false) {
  auto session = co_await dir.beginPut(user, dirId, layout, name, mode, std::nullopt, enableCommitMarker);
  CO_RETURN_ON_ERROR(session);
  CO_RETURN_ON_ERROR(co_await session->write(0, data, length, buffer));
  CO_RETURN_ON_ERROR(co_await session->commit());
  co_return Void{};
}

// Reclaim/check leftovers in tests, including generations whose length is unknown.
inline CoTryTask<uint64_t> sweepGeneration(storage::client::StorageClient &storage,
                                           const flat::UserInfo &user,
                                           meta::InodeId dirId,
                                           const meta::Layout &layout,
                                           const Uuid &uuid) {
  auto stripes = blobdir::detail::layoutChains(layout);
  CO_RETURN_ON_ERROR(stripes);
  auto routing = storage.getMgmtdClient().getRoutingInfo();
  if (!routing || !routing->raw()) co_return makeError(StorageClientCode::kRoutingVersionMismatch);
  std::set<flat::ChainId> chains;
  for (auto index : *stripes) {
    auto chain = routing->raw()->getChainId(flat::ChainRef(layout.tableId, layout.tableVersion, index));
    if (!chain) co_return makeError(StorageClientCode::kRoutingVersionMismatch);
    chains.insert(*chain);
  }
  auto [begin, end] = blobdir::BlobDirectory::generationRange(dirId, uuid);
  uint64_t count = 0;
  for (auto chain : chains) {
    while (true) {
      auto op = storage.createRemoveOp(chain, begin, end, 512);
      CO_RETURN_ON_ERROR(co_await storage.removeChunks(std::span(&op, 1), user));
      CO_RETURN_ON_ERROR(op.result.statusCode);
      count += op.result.numChunksRemoved;
      if (!op.result.moreChunksInRange) break;
      if (op.result.numChunksRemoved == 0) co_return makeError(StorageClientCode::kFoundBug);
    }
  }
  co_return count;
}

}  // namespace hf3fs::tests
