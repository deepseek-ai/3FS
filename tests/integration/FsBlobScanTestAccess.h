#pragma once

#include <utility>

#include "client/fs/BlobScan.h"

namespace hf3fs::client::fs {

struct BlobScanTestAccess {
  static BlobScan create(std::shared_ptr<storage::client::StorageClient> storage,
                         flat::UserInfo user,
                         meta::InodeId directory,
                         std::vector<flat::ChainId> chains,
                         BlobScan::Check check = {}) {
    return BlobScan(std::move(storage), std::move(user), directory, std::move(chains), std::move(check));
  }
};

}  // namespace hf3fs::client::fs
