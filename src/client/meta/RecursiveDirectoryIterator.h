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

  // Resolve basePath_, require it to be a directory, and start an enumeration
  // from the beginning of the base directory. Errors are returned here.
  CoTryTask<Void> open();

  // Return the next entry, or MetaCode::kIterEnd once the traversal is
  // complete. Any other error terminates the traversal and is returned here.
  CoTryTask<DirEntryInode> next();

  // Reposition the traversal at an exclusive resume point `relativeToBasePath`
  // (relative to basePath_, e.g. "A/01" or "A/B/02"). Entries before the cursor
  // are skipped and the cursor entry itself is not yielded. If the cursor names
  // a directory, enumeration starts at the directory's contents (the directory
  // entry itself is skipped). If the cursor path does not exist, enumeration
  // resumes at its lexicographic successor in the deepest existing directory.
  // The generator is lazy: this call only creates it; errors from the new
  // traversal are reported by next().
  CoTryTask<Void> seek(Path relativeToBasePath);

  // Internal DFS helper used by open()/seek(). `pattern` is an exclusive resume
  // path relative to the directory `nodeId`; every directory list call receives
  // at most a single entry name as its cursor. Yielded paths are prefixed with
  // `prefix`. Exposed publicly for tests; other callers should use
  // open()/seek()/next().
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
