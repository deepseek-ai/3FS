#pragma once

#include <folly/Utility.h>
#include <folly/experimental/coro/AsyncGenerator.h>

#include "MetaClient.h"
#include "common/utils/Path.h"

namespace hf3fs::meta::client {

struct DirEntryInode {
  SERDE_STRUCT_FIELD(path, Path{});  // relative to base path
  SERDE_STRUCT_FIELD(entry, DirEntry{});
  SERDE_STRUCT_FIELD(inode, Inode{});
};

class RecursiveDirectoryIterator : public folly::MoveOnly {
 public:
  RecursiveDirectoryIterator(MetaClient &metaClient,
                             const flat::UserInfo &userInfo,
                             const Path &basePath,
                             uint32_t bufferSize = 128)
      : metaClient_(metaClient),
        userInfo_(userInfo),
        basePath_(basePath),
        bufferSize_(bufferSize),
        statusCode_(StatusCode::kOK) {}

  CoTryTask<Void> open();

  CoTryTask<DirEntryInode> next();

  CoTryTask<Void> seek(Path relativeToBasePath);

  folly::coro::AsyncGenerator<DirEntryInode> dfs(InodeId nodeId, Path pattern, Path prefix = Path());

 private:
  MetaClient &metaClient_;
  const flat::UserInfo userInfo_;
  const Path basePath_;
  const uint32_t bufferSize_;
  Status statusCode_;
  InodeId baseInodeId_;
  folly::coro::AsyncGenerator<DirEntryInode> currentEntries_;
};

}  // namespace hf3fs::meta::client
