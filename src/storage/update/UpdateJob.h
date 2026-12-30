#pragma once

#include <cstdint>
#include <folly/experimental/coro/Baton.h>

#include "chunk_engine/src/cxx.rs.h"
#include "fbs/storage/Common.h"
#include "storage/service/BufferPool.h"
#include "storage/store/ChunkHolder.h"

namespace hf3fs::storage {

enum class UpdateChecksumMismatchSource : uint8_t {
  Unknown = 0,
  IncomingWrite = 1,
  StoredDataRead = 2,
};

enum class UpdateIoErrorSource : uint8_t {
  Unknown = 0,
  Write = 1,
  StoredDataRead = 2,
};

class StorageTarget;

struct CommitContext {
  CommitIO commitIO{};
  ChunkHolder chunk{};
  net::RDMARemoteBuf remoteBuf{};
  // Read locks retain their result position without owning a chunk to persist or commit.
  bool isReadLock = false;
  // Forward the whole prepared chunk instead of the payload of the original request.
  bool fullImage = false;
  // Set on the head of the list once a replica down the chain may have committed the update, whatever the final
  // error is. The prepared versions must then not be discarded.
  bool mayBeCommitted = false;
  std::shared_ptr<CommitContext> next;
};

class UpdateJob {
 public:
  enum class MetadataOp : uint8_t { None, Persist, Commit, Discard };

  UpdateJob(ServiceRequestContext &requestCtx,
            const UpdateIO &updateIO,
            CommitContext &commitCtx,
            const UpdateOptions &options,
            std::shared_ptr<StorageTarget> target)
      : requestCtx_(requestCtx),
        type_(updateIO.updateType),
        target_(std::move(target)),
        commitctx_(commitCtx),
        options_(options) {
    copyExceptNext(updateIO_, updateIO);
  }

  UpdateJob(ServiceRequestContext &requestCtx,
            CommitContext &commitCtx,
            const UpdateOptions &options,
            std::shared_ptr<StorageTarget> target,
            MetadataOp op = MetadataOp::Commit)
      : requestCtx_(requestCtx),
        type_(UpdateType::COMMIT),
        metadataOp_(op),
        target_(std::move(target)),
        commitctx_(commitCtx),
        options_(options) {}

  auto &requestCtx() { return requestCtx_; }
  auto type() const { return type_; }
  auto metadataOp() const { return metadataOp_; }
  auto &target() const { return target_; }
  auto &updateIO() { return updateIO_; }
  auto &commitCtx() const { return commitctx_; }
  auto &commitIO() const { return commitctx_.commitIO; }
  auto &chunkHolder() { return commitctx_.chunk; }
  auto &options() { return options_; }
  auto &result() { return result_; }
  auto &state() { return state_; }
  ChainVer commitChainVer() const {
    if (options_.isSyncing) {
      return options_.commitChainVer;
    } else if (type() == UpdateType::COMMIT) {
      return commitIO().commitChainVer;
    } else {
      return updateIO_.key.vChainId.chainVer;
    }
  }

  CoTask<void> complete() const { co_await baton_; }
  void setResult(Result<uint32_t> result) {
    result_.lengthInfo = std::move(result);
    baton_.post();
  }

  void wakeUp() { baton_.post(); }

 protected:
  ServiceRequestContext &requestCtx_;
  UpdateType type_;
  MetadataOp metadataOp_ = MetadataOp::None;
  std::shared_ptr<StorageTarget> target_;
  UpdateIO updateIO_;
  CommitContext &commitctx_;
  UpdateOptions options_;
  IOResult result_;
  folly::coro::Baton baton_;
  struct State {
    const uint8_t *data = nullptr;
    UpdateChecksumMismatchSource checksumMismatchSource = UpdateChecksumMismatchSource::Unknown;
    ChecksumInfo checksumMismatchExpected{};
    ChecksumInfo checksumMismatchActual{};
    UpdateIoErrorSource ioErrorSource = UpdateIoErrorSource::Unknown;
  } state_;
};

}  // namespace hf3fs::storage
