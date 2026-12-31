#include "CopyTask.h"

#include <boost/core/ignore_unused.hpp>

namespace hf3fs::migration {

CoTryTask<Void> CopyTask::copy(FileInSync fileInSync) {
  // add file secondary layout (could fail if already exists)

  XLOGF(INFO, "Start migration of file: {}", fileInSync);

  const auto dstLayout = meta::Layout::newEmpty(job_.req.dstTableId, job_.req.chunkSize, job_.req.stripeSize);
  auto startRes = co_await metaClient_.startMigration(userInfo_, fileInSync.inodeId, dstLayout);
  XLOGF_IF(WARN, !startRes, "Cannot start migration of file {}, error: {}", fileInSync, startRes.error());

  // get latest inode with file secondary layout

  auto inodeRes = co_await metaClient_.stat(userInfo_, fileInSync.inodeId, std::nullopt, false);
  CO_RETURN_AND_LOG_ON_ERROR(inodeRes);

  const auto inode = *inodeRes;
  const auto file = inode.asFile();

  if (file.secondaryLayoutStatus == meta::SecondaryLayoutStatus::STALE) {
    XLOGF(WARN, "File {} has already been copied to {}, skipping", fileInSync, file.secondaryLayout->tableId);
    co_return Void{};
  } else if (file.secondaryLayoutStatus != meta::SecondaryLayoutStatus::MIGRATING) {
    XLOGF(ERR, "File {} has unexpected secondary layout status: {}", fileInSync, file.secondaryLayoutStatus);
    co_return makeError(MetaCode::kInvalidFileLayout);
  } else if (!file.secondaryLayout) {
    XLOGF(ERR, "File {} has no secondary layout, status: {}", fileInSync, file.secondaryLayoutStatus);
    co_return makeError(MetaCode::kInvalidFileLayout);
  }

  if (file.layout.tableId == file.secondaryLayout->tableId) {
    XLOGF(WARN,
          "Primary and secondary layouts of file {} on the same chain table: {}",
          fileInSync,
          file.layout.tableId);
  }

  // list source chunks on all chains

  auto listChunksRes = co_await listChunks(inode);
  CO_RETURN_AND_LOG_ON_ERROR(listChunksRes);
  auto &srcChunks = *listChunksRes;
  auto srcChunkChecksum = computeChecksum(srcChunks);

  XLOGF(INFO, "Found {} src chunks of file {} with checksum: {}", srcChunks.size(), fileInSync, srcChunkChecksum);

  // generate source chain ids and chunk ids

  XLOGF(INFO,
        "Generating src/dst chunks of file {}: from {} to {}",
        fileInSync,
        file.layout.tableId,
        file.secondaryLayout->tableId);

  std::vector<flat::ChainId> srcChainIds;
  std::vector<storage::ChunkId> srcChunkIds;

  for (uint64_t offset = 0; offset < file.length; offset += file.layout.chunkSize) {
    auto chainId = file.getChainId(inode, offset, *routingInfo_, meta::LayoutType::PRIMARY);
    auto chunkId = file.getChunkId(inode.id, offset, meta::LayoutType::PRIMARY);
    CO_RETURN_AND_LOG_ON_ERROR(chainId);
    CO_RETURN_AND_LOG_ON_ERROR(chunkId);
    srcChainIds.push_back(*chainId);
    srcChunkIds.push_back(storage::ChunkId(chunkId->pack()));
  }

  // generate copy IOs

  const uint32_t srcChunkSize = file.layout.chunkSize;
  const uint32_t dstChunkSize = file.secondaryLayout->chunkSize;
  flat::ChainId srcChainId;
  storage::ChunkId srcChunkId;
  storage::ChunkMeta srcChunkMeta;
  uint32_t srcChunkIdx = 0;
  uint32_t srcChunkOff = 0;
  uint32_t dstChunkOff = 0;
  uint64_t fileOffset = 0;
  std::vector<storage::SourceChunk> sourceChunks;
  std::vector<storage::client::CopyIO> copyIOs;

  while (fileOffset < file.length) {
    srcChainId = srcChainIds[srcChunkIdx];
    srcChunkId = srcChunkIds[srcChunkIdx];
    srcChunkMeta = srcChunks.count(srcChunkId)
                       ? srcChunks[srcChunkId]
                       : storage::ChunkMeta{.updateVer = storage::ChunkVer{0}, .length = srcChunkSize};

    auto stepSize = std::min(srcChunkSize - srcChunkOff, dstChunkSize - dstChunkOff);
    auto copySize = srcChunkOff < srcChunkMeta.length ? std::min(stepSize, srcChunkMeta.length - srcChunkOff) : 0u;
    bool lastChunk = fileOffset + stepSize >= file.length;

    if (copySize > 0) {
      sourceChunks.push_back(
          storage::SourceChunk{srcChainId, srcChunkId, srcChunkMeta.updateVer, srcChunkOff, copySize});
    }

    if (srcChunkOff + stepSize == srcChunkSize || lastChunk) {
      srcChunkOff = 0;
      srcChunkIdx++;
    } else {
      srcChunkOff += stepSize;
    }

    if (dstChunkOff + stepSize == dstChunkSize || lastChunk) {
      auto dstChainId = file.getChainId(inode, fileOffset, *routingInfo_, meta::LayoutType::SECONDARY);
      auto dstChunkId = file.getChunkId(inode.id, fileOffset, meta::LayoutType::SECONDARY);
      CO_RETURN_AND_LOG_ON_ERROR(dstChainId);
      CO_RETURN_AND_LOG_ON_ERROR(dstChunkId);
      if (!sourceChunks.empty()) {
        copyIOs.push_back(
            storageClient_.createCopyIO(*dstChainId, storage::ChunkId(dstChunkId->pack()), dstChunkSize, sourceChunks));
        sourceChunks.clear();
      }
      dstChunkOff = 0;
    } else {
      dstChunkOff += stepSize;
    }

    fileOffset += stepSize;
  }

  XLOGF_IF(FATAL, srcChunkOff != 0, "src chunk offset: {}", srcChunkOff);
  XLOGF_IF(FATAL, dstChunkOff != 0, "dst chunk offset: {}", dstChunkOff);
  XLOGF_IF(FATAL, srcChunkIdx != srcChunkIds.size(), "src chunk idx: {} of {}", srcChunkIdx, srcChunkIds.size());

  XLOGF(INFO,
        "Copying chunks of file {}: {:L} bytes, {} src chunks (each {:L} bytes) -> {} dst chunks (each {:L} bytes)",
        fileInSync,
        file.length,
        srcChunks.size(),
        srcChunkSize,
        copyIOs.size(),
        dstChunkSize);

  auto copyRes = co_await storageClient_.batchCopy(copyIOs, userInfo_);
  CO_RETURN_AND_LOG_ON_ERROR(copyRes);

  // list destination chunks on all chains

  listChunksRes = co_await listChunks(inode, meta::LayoutType::SECONDARY);
  CO_RETURN_AND_LOG_ON_ERROR(listChunksRes);
  auto &dstChunks = *listChunksRes;
  auto dstChunkChecksum = computeChecksum(dstChunks);

  XLOGF(INFO, "Found {} dst chunks of file {} with checksum: {}", dstChunks.size(), fileInSync, dstChunkChecksum);

  if (copyIOs.size() != dstChunks.size()) {
    XLOGF(ERR,
          "Numbers of copy IOs and dst chunks of file {} not equal: {} != {}",
          fileInSync,
          copyIOs.size(),
          dstChunks.size());
    co_return makeError(StorageClientCode::kFoundBug);
  }

  if (srcChunkChecksum != dstChunkChecksum) {
    XLOGF(ERR,
          "Checksums of src/dst chunks of file {} not equal: {} != {}",
          fileInSync,
          srcChunkChecksum,
          dstChunkChecksum);
    co_return makeError(StorageClientCode::kChecksumMismatch);
  }

  XLOGF(INFO, "Verified checksums of src/dst chunks of file {}: {}", fileInSync, dstChunkChecksum);

  auto completeRes = co_await metaClient_.completeMigration(userInfo_, fileInSync.inodeId);
  CO_RETURN_AND_LOG_ON_ERROR(completeRes);

  XLOGF(INFO, "Completed migration of file: {}", fileInSync);
  co_return Void{};
}

CoTryTask<Void> CopyTask::copy(std::vector<FileInSync> &filesInSync) {
  std::vector<folly::SemiFuture<Result<Void>>> tasks;
  tasks.reserve(filesInSync.size());

  for (auto &fileInSync : filesInSync) {
    fileInSync.state.status = FileStatus::Copying;
    auto updateRes = fileStore_.updateState(fileInSync);
    CO_RETURN_AND_LOG_ON_ERROR(updateRes);
    tasks.push_back(copy(fileInSync).semi());
  }

  auto copyRes = co_await folly::collectAll(std::move(tasks));

  for (size_t fileIdx = 0; fileIdx < filesInSync.size(); fileIdx++) {
    auto &fileInSync = filesInSync.at(fileIdx);
    const auto &res = copyRes.at(fileIdx);

    if (res.hasException()) {
      XLOGF(ERR, "Failed to copy file {}, error: {}", fileInSync, res.exception().what());
      job_.state.numFailedCopies++;
      fileInSync.state.status = FileStatus::CopyFailed;
    } else if (res->hasError()) {
      XLOGF(ERR, "Failed to copy file {}, error: {}", fileInSync, res->error());
      job_.state.numFailedCopies++;
      fileInSync.state.status = FileStatus::CopyFailed;
    } else {
      job_.state.numFilesCopied++;
      job_.state.bytesOfFilesCopied += fileInSync.length;
      fileInSync.state.status = FileStatus::Copied;
    }

    auto updateRes = fileStore_.updateState(fileInSync);
    CO_RETURN_AND_LOG_ON_ERROR(updateRes);

    if (fileInSync.state.status == FileStatus::CopyFailed && !job_.req.continueOnErr) {
      co_return makeError(StatusCode::kIOError);
    }
  }

  co_return Void{};
}

CoTryTask<Void> CopyTask::run() {
  XLOGF(CRITICAL,
        "Running copy task for job: {}, cutoff time: {}, cutoff size: {:L} bytes, dst table: {}",
        job_,
        job_.req.cutoffTime,
        job_.req.cutoffSize,
        job_.req.dstTableId);

  std::array status{FileStatus::Pending, FileStatus::Copying, FileStatus::CopyFailed};
  auto findRes = fileStore_.find(job_.id, status);
  CO_RETURN_AND_LOG_ON_ERROR(findRes);

  std::vector<FileInSync> filesInSync(*findRes);
  filesInSync.reserve(job_.req.concurrency);

  XLOGF_IF(INFO,
           !filesInSync.empty(),
           "Continue to copy {} files in '{}': '{}' ... '{}'",
           filesInSync.size(),
           job_.req.path,
           filesInSync.front().relativePath,
           filesInSync.back().relativePath);

  meta::client::RecursiveDirectoryIterator dirIter(metaClient_, userInfo_, job_.req.path);

  auto openRes = co_await dirIter.open();
  CO_RETURN_AND_LOG_ON_ERROR(openRes);

  for (int loop = 1;; loop++) {
    auto seekRes = co_await dirIter.seek(job_.state.lastFilePath);
    CO_RETURN_AND_LOG_ON_ERROR(seekRes);

    Result<meta::client::DirEntryInode> dentry = makeError(MetaCode::kIterEnd);

    while (filesInSync.size() < job_.req.concurrency && (dentry = co_await dirIter.next())) {
      if (dentry->entry.isFile()) {
        const auto &file = dentry->inode.asFile();
        if (dentry->inode.mtime < job_.req.cutoffTime && file.length >= job_.req.cutoffSize) {
          job_.state.lastFilePath = dentry->path;
          job_.state.numFilesFound++;
          job_.state.bytesOfFilesFound += file.length;
          filesInSync.push_back(FileInSync{
              .jobId = job_.id,
              .inodeId = dentry->inode.id,
              .fullPath = job_.req.path / dentry->path,
              .relativePath = dentry->path,
              .length = file.length,
          });
        }
      }
    }

    if (dentry.hasError() && dentry.error().code() != MetaCode::kIterEnd) {
      XLOGF(ERR, "Failed to iterate files in '{}', error: {}", job_.req.path, dentry.error());
      co_return makeError(dentry.error());
    }

    XLOGF(INFO, "Current state of job {}: {}", job_, job_.state);

    if (filesInSync.empty()) {
      if (job_.state.doneCopy()) {
        XLOGF(CRITICAL, "Found and copied all files in '{}': {}", job_.req.path, job_.state);
        co_return Void{};
      } else {
        XLOGF(FATAL, "No more files can be found in '{}': {}", job_.req.path, job_.state);
        co_return makeError(StatusCode::kFoundBug);
      }
    }

    {
      // first save the filesInSync in database
      auto insertRes = fileStore_.batchInsert(filesInSync);
      CO_RETURN_AND_LOG_ON_ERROR(insertRes);

      // then save the job in database
      auto updateRes = jobStore_.updateState(job_);
      CO_RETURN_AND_LOG_ON_ERROR(updateRes);
    }

    XLOGF(INFO,
          "#{} Start to copy {} files in '{}': '{}' ... '{}'",
          loop,
          filesInSync.size(),
          job_.req.path,
          job_.state.lastFilePath,
          filesInSync.back().relativePath);

    auto copyRes = co_await copy(filesInSync);
    CO_RETURN_AND_LOG_ON_ERROR(copyRes);

    auto updateRes = jobStore_.updateState(job_);
    CO_RETURN_AND_LOG_ON_ERROR(updateRes);

    XLOGF(INFO, "#{} Finished copying {} files in '{}'", loop, filesInSync.size(), job_.req.path);
    filesInSync.clear();
  }

  co_return Void{};
}

}  // namespace hf3fs::migration
