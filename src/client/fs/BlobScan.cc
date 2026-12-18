#include "BlobScan.h"

#include <algorithm>
#include <folly/ScopeGuard.h>

#include "client/blobdir/Internal.h"
#include "client/storage/StorageClientImpl.h"
#include "client/storage/blob/StorageClientBlobImpl.h"
#include "fbs/mgmtd/RoutingInfo.h"

namespace hf3fs::client::fs {

using BlobDirectory = blobdir::BlobDirectory;

namespace {
monitor::DistributionRecorder scanEntries{"blob_dir.scan.entries"};
}  // namespace

Result<BlobScan> BlobScan::create(std::shared_ptr<storage::client::StorageClient> storage,
                                  flat::UserInfo user,
                                  meta::InodeId directory,
                                  const meta::Layout &layout,
                                  Check check) {
  if (!storage) return makeError(StatusCode::kInvalidArg, "blob scan requires storage");
  // Like BlobDirectory, list the index namespace through the raw CR client: a Blob
  // backend cannot address it, and other backends are rejected rather than listed.
  auto index = storage;
  if (auto *blob = dynamic_cast<storage::client::blob::StorageClientBlobImpl *>(storage.get())) {
    index = std::shared_ptr<storage::client::StorageClient>(storage, &blob->getRawClient());
  }
  if (!dynamic_cast<storage::client::StorageClientImpl *>(index.get())) {
    return makeError(StatusCode::kNotSupported, "blob scan requires a CR or blob storage client");
  }
  // Keep layout/chain resolution in sync with BlobDirectory::allChains(). Target
  // changes need no re-resolution: storage routes every request to current targets.
  auto stripes = blobdir::detail::layoutChains(layout);
  RETURN_ON_ERROR(stripes);
  auto routing = storage->getMgmtdClient().getRoutingInfo();
  if (!routing || !routing->raw()) {
    return makeError(StorageClientCode::kRoutingVersionMismatch, "no routing info");
  }
  std::vector<flat::ChainId> chains;
  chains.reserve(stripes->size());
  for (auto stripe : *stripes) {
    const flat::ChainRef ref(layout.tableId, layout.tableVersion, stripe);
    auto chain = routing->raw()->getChainId(ref);
    if (!chain) {
      return makeError(StorageClientCode::kRoutingVersionMismatch,
                       fmt::format("chain ref {} not found in routing info", ref));
    }
    chains.push_back(*chain);
  }
  return BlobScan(std::move(index), std::move(user), directory, std::move(chains), std::move(check));
}

BlobScan::BlobScan(std::shared_ptr<storage::client::StorageClient> storage,
                   flat::UserInfo user,
                   meta::InodeId directory,
                   std::vector<flat::ChainId> chains,
                   Check check)
    : storage_(std::move(storage)),
      user_(std::move(user)),
      check_(std::move(check)) {
  auto [begin, end] = BlobDirectory::indexNameRange(directory);
  begin_ = std::move(begin);
  std::sort(chains.begin(), chains.end());
  chains.erase(std::unique(chains.begin(), chains.end()), chains.end());
  for (auto chain : chains) pending_.push_back(Cursor{chain, end});
}

BlobScan::BlobScan(BlobScan &&other) noexcept
    : storage_(std::move(other.storage_)),
      user_(std::move(other.user_)),
      check_(std::move(other.check_)),
      begin_(std::move(other.begin_)),
      pending_(std::move(other.pending_)) {}

CoTryTask<std::vector<BlobDirectory::BlobEntry>> BlobScan::next(size_t limit) {
  if (!storage_) co_return makeError(StatusCode::kInvalidArg, "moved-from blob scan");
  if (busy_.test_and_set(std::memory_order_acquire)) {
    co_return makeError(StatusCode::kInvalidArg, "blob scan next already in progress");
  }
  SCOPE_EXIT { busy_.clear(std::memory_order_release); };
  if (!limit) co_return makeError(StatusCode::kInvalidArg, "blob scan limit must be positive");
  if (check_) CO_RETURN_ON_ERROR(co_await check_());
  auto guard = blobdir::detail::recordOp("scan");
  auto result = co_await nextImpl(limit);
  guard.reportWithCode(getStatusCode(result));
  if (!result.hasError()) scanEntries.addSample(result->size());
  co_return result;
}

CoTryTask<std::vector<BlobDirectory::BlobEntry>> BlobScan::nextImpl(size_t limit) {
  constexpr size_t kMaxBatchSize = 1024;
  const size_t budget = std::min(limit, kMaxBatchSize);
  while (!pending_.empty()) {
    // Share a single batch budget across chains rather than fetching limit items
    // from every chain. Rotate unfinished chains so small limits remain fair.
    const size_t count = std::min(budget, pending_.size());
    std::vector<storage::client::ListChunksOp> ops;
    ops.reserve(count);
    for (size_t i = 0; i < count; ++i) {
      const auto &cursor = pending_[i];
      const auto size = budget / count + (i < budget % count);
      ops.push_back(storage_->createListChunksOp(cursor.chain, begin_, cursor.end, size));
    }
    CO_RETURN_ON_ERROR(co_await storage_->listChunks(ops, user_));

    std::vector<BlobDirectory::BlobEntry> entries;
    entries.reserve(budget);
    std::vector<Cursor> next;
    next.reserve(count);
    for (size_t i = 0; i < count; ++i) {
      const auto &listed = ops[i].result;
      CO_RETURN_ON_ERROR(listed.statusCode);
      const auto &metas = listed.chunkMetaVec;
      if (metas.size() > budget / count + (i < budget % count)) {
        co_return makeError(StorageClientCode::kFoundBug, "blob scan exceeded its batch limit");
      }
      if (listed.moreChunksInRange && metas.empty()) {
        co_return makeError(StorageClientCode::kFoundBug, "blob scan made no progress");
      }
      auto end = pending_[i].end;
      for (const auto &meta : metas) {
        // Storage promises descending ids. Checking every entry also rejects
        // duplicates, repeated pages and ids belonging to another directory.
        if (meta.chunkId < begin_ || !(meta.chunkId < end)) {
          co_return makeError(StorageClientCode::kFoundBug, "blob scan returned an invalid chunk range or order");
        }
        end = meta.chunkId;
        const std::string_view id = meta.chunkId.data();
        if (id.size() <= BlobDirectory::kIndexIdOverhead ||
            uint8_t(id[BlobDirectory::kIndexIdOverhead - 1]) != id.size() - BlobDirectory::kIndexIdOverhead) {
          co_return makeError(StatusCode::kDataCorruption, "invalid blob index name length");
        }
        auto attr = blobdir::detail::decodeBlobAttr(meta.inlineData, meta.etag, meta.chunkId, meta.timestamp);
        CO_RETURN_ON_ERROR(attr);
        entries.push_back(BlobDirectory::BlobEntry::fromAttr(std::string(id.substr(BlobDirectory::kIndexIdOverhead)),
                                                             std::move(*attr)));
      }
      if (listed.moreChunksInRange) next.push_back(Cursor{pending_[i].chain, std::move(end)});
    }

    // Commit only after every result has succeeded and decoded. A failed or
    // canceled batch can be retried without losing successful sibling results.
    for (size_t i = 0; i < count; ++i) pending_.pop_front();
    for (auto &cursor : next) pending_.push_back(std::move(cursor));
    if (!entries.empty()) co_return entries;
  }
  co_return std::vector<BlobDirectory::BlobEntry>{};
}

}  // namespace hf3fs::client::fs
