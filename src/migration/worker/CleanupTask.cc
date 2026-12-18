#include "CleanupTask.h"

#include <boost/core/ignore_unused.hpp>

namespace hf3fs::migration {

CoTryTask<Void> CleanupTask::clean(FileInSync &fileInSync) {
  // get latest inode with file secondary layout

  auto inodeRes = co_await metaClient_.stat(userInfo_, fileInSync.inodeId, std::nullopt, false);
  CO_RETURN_AND_LOG_ON_ERROR(inodeRes);

  const auto inode = *inodeRes;
  const auto &file = inode.asFile();

  if (file.secondaryLayoutStatus != meta::SecondaryLayoutStatus::STALE || !file.secondaryLayout) {
    XLOGF(ERR, "File {} has unexpected secondary layout status: {}", fileInSync, file.secondaryLayoutStatus);
    co_return makeError(MetaCode::kInvalidFileLayout);
  }

  // list source chunks on all chains

  auto listChunksRes = co_await listChunks(inode);
  CO_RETURN_AND_LOG_ON_ERROR(listChunksRes);
  auto &srcChunks = *listChunksRes;
  auto srcChunkChecksum = computeChecksum(srcChunks);

  // list destination chunks on all chains

  listChunksRes = co_await listChunks(inode, meta::LayoutType::SECONDARY);
  CO_RETURN_AND_LOG_ON_ERROR(listChunksRes);
  auto &dstChunks = *listChunksRes;
  auto dstChunkChecksum = computeChecksum(dstChunks);

  if (srcChunkChecksum != dstChunkChecksum) {
    XLOGF(ERR,
          "Checksums of src/dst chunks of file {} not equal: {} != {}",
          fileInSync,
          srcChunkChecksum,
          dstChunkChecksum);
    co_return makeError(StorageClientCode::kChecksumMismatch);
  }

  XLOGF(INFO, "Verified checksums of src/dst chunks of file {}: {}", fileInSync, dstChunkChecksum);

  auto removeLayoutRes = co_await metaClient_.removeSecondLayout(userInfo_, fileInSync.inodeId);
  CO_RETURN_AND_LOG_ON_ERROR(removeLayoutRes);

  XLOGF(INFO, "Remove second layout of file: {}", fileInSync);
  co_return Void{};
}

CoTryTask<Void> CleanupTask::clean(std::vector<FileInSync> &filesInSync) {
  std::vector<folly::SemiFuture<Result<Void>>> tasks;
  tasks.reserve(filesInSync.size());

  for (auto &fileInSync : filesInSync) {
    tasks.push_back(clean(fileInSync).semi());
  }

  auto cleanRes = co_await folly::collectAll(std::move(tasks));

  for (size_t fileIdx = 0; fileIdx < filesInSync.size(); fileIdx++) {
    auto &fileInSync = filesInSync.at(fileIdx);
    const auto &res = cleanRes.at(fileIdx);

    if (res.hasException()) {
      XLOGF(ERR, "Failed to clean source chunks of file {}, error: {}", fileInSync, res.exception().what());
      job_.state.numFailedCleanups++;
      fileInSync.state.status = FileStatus::CleanFailed;
    } else if (res->hasError()) {
      XLOGF(ERR, "Failed to clean source chunks of file {}, error: {}", fileInSync, res->error());
      job_.state.numFailedCleanups++;
      fileInSync.state.status = FileStatus::CleanFailed;
    } else {
      job_.state.numFilesCleaned++;
      job_.state.bytesOfFilesCleaned += fileInSync.length;
      fileInSync.state.status = FileStatus::Cleaned;
    }

    auto updateRes = fileStore_.updateState(fileInSync);
    CO_RETURN_AND_LOG_ON_ERROR(updateRes);

    if (fileInSync.state.status != FileStatus::Cleaned && !job_.req.continueOnErr) {
      co_return makeError(StatusCode::kIOError);
    }
  }

  co_return Void{};
}

CoTryTask<Void> CleanupTask::run() {
  XLOGF(CRITICAL, "Running cleanup task for job: {}, transition interval: {} secs", job_, job_.req.transitionSecs);

  for (int loop = 1;; loop++) {
    std::array status{FileStatus::Copied, FileStatus::CleanFailed};
    const auto maxUpdateTime = UtcClock::now() - std::chrono::seconds(job_.req.transitionSecs);

    auto filesInSync = fileStore_.find(job_.id, status, maxUpdateTime);
    CO_RETURN_AND_LOG_ON_ERROR(filesInSync);

    std::vector<FileInSync> filesToClean;

    for (size_t fileIdx = 0; fileIdx < filesInSync->size() && filesToClean.size() < job_.req.concurrency; fileIdx++) {
      const auto &fileInSync = filesInSync->at(fileIdx);
      if (fileInSync.state.status == FileStatus::Copied && fileInSync.state.updateTime < maxUpdateTime) {
        filesToClean.push_back(fileInSync);
      }
    }

    XLOGF(INFO, "Current state of job {}: {}", job_, job_.state);

    if (filesToClean.empty()) {
      if (job_.state.doneCopy() && job_.state.doneClean()) {
        XLOGF(CRITICAL, "Cleaned source chunks of files in '{}': {}", job_.req.path, job_.state);
        job_.state.finishTime = UtcClock::now();
        job_.state.status = JobStatus::Succeeded;
        auto updateRes = jobStore_.updateState(job_);
        CO_RETURN_AND_LOG_ON_ERROR(updateRes);
        co_return Void{};
      } else {
        co_await folly::futures::sleep(std::chrono::seconds{10});
        continue;
      }
    }

    XLOGF(INFO,
          "#{} Start to clean source chunks of {} files in '{}': '{}' ... '{}'",
          loop,
          filesToClean.size(),
          job_.req.path,
          filesToClean.front().relativePath,
          filesToClean.back().relativePath);

    auto cleanRes = co_await clean(filesToClean);
    CO_RETURN_AND_LOG_ON_ERROR(cleanRes);

    auto updateRes = jobStore_.updateState(job_);
    CO_RETURN_AND_LOG_ON_ERROR(updateRes);

    XLOGF(INFO, "#{} Finished cleaning source chunks of {} files in '{}'", loop, filesToClean.size(), job_.req.path);
  }

  co_return Void{};
}

}  // namespace hf3fs::migration
