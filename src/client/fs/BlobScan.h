#pragma once

#include <atomic>
#include <deque>
#include <functional>
#include <memory>

#include "client/blobdir/BlobDirectory.h"

namespace hf3fs::client::fs {

// Incremental, unordered index enumeration with memory bounded by chain count
// and batch size. Stable entries are returned once; concurrent changes are not a
// snapshot. The shared storage owner stays alive for the scan. Client::scan_blobs
// also installs a directory permission/liveness check before every next(), even EOF.
// Keep the scan alive and do not move it until next() completes. Releasing the
// last runtime owner may block; do so outside client executors.
class BlobScan {
 public:
  using Check = std::function<CoTryTask<void>()>;

  BlobScan(const BlobScan &) = delete;
  BlobScan(BlobScan &&other) noexcept;

  // Selects the raw CR index client, unwrapping a Blob backend; other backends
  // return kNotSupported. Resolves the layout's physical chains once, without IO:
  // a layout pins an immutable chain table version (or names chain ids directly),
  // so routing updates cannot remap them.
  static Result<BlobScan> create(std::shared_ptr<storage::client::StorageClient> storage,
                                 flat::UserInfo user,
                                 meta::InodeId directory,
                                 const meta::Layout &layout,
                                 Check check = {});

  // Up to limit entries (internally capped at 1024); an empty batch is EOF.
  // Concurrent calls and calls on a moved-from scan fail with kInvalidArg.
  // Errors/cancellation preserve undelivered entries. Retry transient failures;
  // corrupt indexes, including missing inline data, require repair before retry.
  // Unlike BlobDirectory::listBlobs(), missing inline data fails rather than
  // logging DFATAL and skipping that entry. Replies must have strictly descending
  // chunk ids per chain; invalid order fails without advancing any cursor.
  CoTryTask<std::vector<blobdir::BlobDirectory::BlobEntry>> next(size_t limit = 1024);

 private:
  friend struct BlobScanTestAccess;

  // For an already resolved layout; storage must be the raw CR index client.
  BlobScan(std::shared_ptr<storage::client::StorageClient> storage,
           flat::UserInfo user,
           meta::InodeId directory,
           std::vector<flat::ChainId> chains,
           Check check = {});

  CoTryTask<std::vector<blobdir::BlobDirectory::BlobEntry>> nextImpl(size_t limit);

  struct Cursor {
    flat::ChainId chain;
    storage::ChunkId end;
  };

  std::atomic_flag busy_ = ATOMIC_FLAG_INIT;
  std::shared_ptr<storage::client::StorageClient> storage_;
  flat::UserInfo user_;
  Check check_;
  storage::ChunkId begin_;
  std::deque<Cursor> pending_;
};

}  // namespace hf3fs::client::fs
