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
  currentEntries_ = dfs(baseInodeId_, relativeToBasePath);
  if (!statusCode_) co_return makeError(statusCode_);
  co_return Void{};
}

folly::coro::AsyncGenerator<DirEntryInode> RecursiveDirectoryIterator::dfs(InodeId nodeId, Path pattern, Path prefix) {
  std::string lastEntryName = pattern.string();
  XLOGF(DBG3, "DFS: inode {} pattern '{}' prefix '{}'", nodeId, pattern, prefix);

  for (int loop = 1;; loop++) {
    auto listRes = co_await metaClient_.list(userInfo_, nodeId, std::nullopt, lastEntryName, bufferSize_, true);
    if (!listRes) {
      statusCode_ = std::move(listRes.error());
      XLOGF(ERR, "Failed to list entries in {} #{}, error: {}", basePath_ / prefix, nodeId, statusCode_);
      co_return;
    }

    XLOGF(DBG3,
          "Loop #{}: inode {} pattern '{}' prefix '{}' last entry '{}'",
          loop,
          nodeId,
          pattern,
          prefix,
          lastEntryName);

    for (size_t entryIdx = 0; entryIdx < listRes->entries.size(); entryIdx++) {
      const auto &entry = listRes->entries[entryIdx];
      const auto &inode = listRes->inodes[entryIdx];
      auto fullPath = prefix / entry.name;
      bool match = pattern.empty() || entry.name >= pattern.string();

      XLOGF(DBG1,
            "Entry #{}/{} {} '{}' {} {}",
            entryIdx + 1,
            listRes->entries.size(),
            entry.type,
            entry.name,
            inode.id,
            match ? "matched" : "skipped");

      if (match) {
        co_yield DirEntryInode{.path = fullPath, .entry = entry, .inode = inode};
      } else if (entry.name != pattern.begin()->string()) {
        continue;
      }

      if (!entry.isDirectory()) continue;

      Path tailPath;
      for (auto iter = ++pattern.begin(); iter != pattern.end(); iter++) {
        tailPath /= *iter;
      }

      auto dirEntries = dfs(entry.id, tailPath, fullPath);
      if (!statusCode_) co_return;

      while (auto item = co_await dirEntries.next()) {
        co_yield item.value();
      }

      lastEntryName = entry.name;
    }

    if (!listRes->more) break;
  }
}

}  // namespace hf3fs::meta::client
