#include "RecursiveDirectoryIterator.h"

namespace hf3fs::meta::client {

CoTryTask<Void> RecursiveDirectoryIterator::open() {
  auto statRes = co_await metaClient_.stat(userInfo_, InodeId::root(), basePath_, false);
  CO_RETURN_ON_ERROR(statRes);

  if (!statRes->isDirectory()) {
    XLOGF(ERR, "Base path '{}' is not a directory", basePath_);
    co_return makeError(MetaCode::kNotDirectory);
  }

  baseInodeId_ = statRes->id;
  XLOGF(DBG3, "Found inode id of base path '{}': {}", basePath_, baseInodeId_);

  auto seekRes = co_await seek(Path());
  CO_RETURN_ON_ERROR(seekRes);

  co_return Void{};
}

CoTryTask<DirEntryInode> RecursiveDirectoryIterator::next() {
  auto item = co_await currentEntries_.next();
  if (item) {
    co_return item.value();
  } else {
    if (!statusCode_) co_return makeError(statusCode_);
    co_return makeError(MetaCode::kIterEnd);
  }
}

CoTryTask<Void> RecursiveDirectoryIterator::seek(Path relativeToBasePath) {
  // A seek is an exclusive resume point. Errors from a previous generator must not
  // poison a new seek operation.
  statusCode_ = Status(StatusCode::kOK);
  currentEntries_ = dfs(baseInodeId_, std::move(relativeToBasePath));
  co_return Void{};
}

folly::coro::AsyncGenerator<DirEntryInode> RecursiveDirectoryIterator::dfs(InodeId nodeId, Path pattern, Path prefix) {
  XLOGF(DBG3, "DFS: inode {} pattern '{}' prefix '{}'", nodeId, pattern, prefix);

  // `pattern` is relative to this directory. Resolve its first component as a
  // single child name, recurse into it if it is a directory, then list this
  // directory strictly after that child. Never pass a multi-component path to
  // ListReq::prev: that field is a single entry name in the current directory.
  std::string lastEntryName;
  if (!pattern.empty()) {
    auto componentIter = pattern.begin();
    const std::string component = componentIter->string();
    ++componentIter;

    Path tailPath;
    for (; componentIter != pattern.end(); ++componentIter) {
      tailPath /= *componentIter;
    }

    auto targetRes = co_await metaClient_.stat(userInfo_, nodeId, Path(component), false);
    if (targetRes) {
      // The cursor itself is exclusive. If it is an ancestor directory, its
      // contents are after the cursor and must be visited before parent siblings.
      if (targetRes->isDirectory()) {
        auto dirEntries = dfs(targetRes->id, std::move(tailPath), prefix / component);
        while (auto item = co_await dirEntries.next()) {
          co_yield item.value();
        }
        if (!statusCode_) co_return;
      }
    } else if (targetRes.error().code() != MetaCode::kNotFound) {
      statusCode_ = std::move(targetRes.error());
      XLOGF(ERR,
            "Failed to resolve resume component '{}' under '{}', error: {}",
            component,
            basePath_ / prefix,
            statusCode_);
      co_return;
    }

    // Resume with the next sibling in this directory. This is also correct if
    // the cursor component no longer exists or is not a directory.
    lastEntryName = component;
  }

  for (int loop = 1;; loop++) {
    auto listRes = co_await metaClient_.list(userInfo_, nodeId, std::nullopt, lastEntryName, bufferSize_, true);
    if (!listRes) {
      statusCode_ = std::move(listRes.error());
      XLOGF(ERR, "Failed to list entries in {} #{}, error: {}", basePath_ / prefix, nodeId, statusCode_);
      co_return;
    }

    XLOGF(DBG3, "Loop #{}: inode {} prefix '{}' last entry '{}'", loop, nodeId, prefix, lastEntryName);

    for (size_t entryIdx = 0; entryIdx < listRes->entries.size(); entryIdx++) {
      const auto &entry = listRes->entries[entryIdx];
      const auto &inode = listRes->inodes[entryIdx];
      const auto fullPath = prefix / entry.name;

      // Save the parent directory's paging cursor before yielding or recursing.
      lastEntryName = entry.name;
      co_yield DirEntryInode{.path = fullPath, .entry = entry, .inode = inode};

      if (!entry.isDirectory()) continue;

      auto dirEntries = dfs(entry.id, Path(), fullPath);
      while (auto item = co_await dirEntries.next()) {
        co_yield item.value();
      }
      if (!statusCode_) co_return;
    }

    if (!listRes->more) break;
  }
}

}  // namespace hf3fs::meta::client
