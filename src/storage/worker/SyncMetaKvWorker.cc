#include "storage/worker/SyncMetaKvWorker.h"

#include <memory>

#include "common/monitor/Recorder.h"
#include "common/utils/Duration.h"
#include "common/utils/Result.h"
#include "common/utils/UtcTime.h"
#include "storage/event/Event.h"
#include "storage/service/Components.h"
#include "storage/store/ChunkEngine.h"

namespace hf3fs::storage {
namespace {

monitor::OperationRecorder flushChunkEngineRecorder{"storage.engine_flush"};
monitor::DistributionRecorder flushChunkEngineSize{"storage.engine_flush.size"};

}  // namespace

SyncMetaKvWorker::SyncMetaKvWorker(const Config &config, Components &components)
    : config_(config),
      components_(components),
      executors_(std::make_pair(8u, 8u), std::make_shared<folly::NamedThreadFactory>("SyncMetaKv")) {}

Result<Void> SyncMetaKvWorker::start() {
  executors_.add([this] { loop(); });
  started_ = true;
  return Void{};
}

Result<Void> SyncMetaKvWorker::stopAndJoin() {
  stopping_ = true;
  cond_.notify_one();
  for (int i = 0; started_ && !stopped_; ++i) {
    XLOGF_IF(INFO, i % 5 == 0, "Waiting for SyncMetaKvWorker@{}::loop stop...", fmt::ptr(this));
    std::this_thread::sleep_for(100_ms);
  }
  executors_.join();
  return Void{};
}

void SyncMetaKvWorker::loop() {
  RelativeTime lastFlushChunkEngineTime = RelativeTime::now();
  while (!stopping_) {
    auto lock = std::unique_lock(mutex_);
    if (cond_.wait_for(lock, 100_ms, [&] { return stopping_.load(); })) {
      break;
    }

    const auto now = RelativeTime::now();
    if (now - lastFlushChunkEngineTime >= config_.flush_chunk_engine_interval()) {
      lastFlushChunkEngineTime = now;
      flushChunkEngines();
    }
  }

  flushChunkEngines();
  XLOGF(INFO, "SyncMetaKvWorker@{}::loop stopped", fmt::ptr(this));
  stopped_ = true;
}

void SyncMetaKvWorker::flushChunkEngines() {
  std::vector<folly::coro::TaskWithExecutor<Void>> tasks;
  if (chunkEngineFlushFailed_.size() != components_.storageTargets.engines().size()) {
    chunkEngineFlushFailed_.assign(components_.storageTargets.engines().size(), false);
  }
  auto idx = 0;
  for (auto &engine : components_.storageTargets.engines()) {
    tasks.push_back(folly::coro::co_invoke([this, &engine, idx]() -> CoTask<Void> {
                      auto tag = monitor::instanceTagSet(std::to_string(idx));
                      auto guard = flushChunkEngineRecorder.record(tag);

                      std::string error;
                      uint8_t rawErrorKind = 0;
                      auto cnt = engine->raw_sync_and_clear_dirty_chunks(rawErrorKind, error);
                      if (error.empty()) {
                        chunkEngineFlushFailed_[idx] = false;
                        guard.succ();
                        flushChunkEngineSize.addSample(cnt, tag);
                      } else {
                        const auto errorKind = static_cast<ChunkEngineErrorKind>(rawErrorKind);
                        const bool reportable =
                            errorKind == ChunkEngineErrorKind::RocksDB || errorKind == ChunkEngineErrorKind::Io;
                        if (!chunkEngineFlushFailed_[idx] && reportable) {
                          const auto eventType = errorKind == ChunkEngineErrorKind::RocksDB
                                                     ? ImportantEvent::Type::RocksDBFailure
                                                     : ImportantEvent::Type::DiskWriteFailure;
                          ImportantEvent::reportNoexcept(eventType, "chunk_engine_flush", [&](ImportantEvent &event) {
                            event.addField("operation", "flush")
                                .addField("disk_index", idx)
                                .addField("disk_path", components_.storageTargets.targetPaths()[idx].string())
                                .addField("error", error)
                                .addMetricTag(monitor::TagKey::kTag, "flush");
                          });
                          chunkEngineFlushFailed_[idx] = true;
                        }
                        XLOGF(ERR, "flush chunk engine {} failed: {}", idx, error);
                      }

                      co_return Void{};
                    }).scheduleOn(&executors_));
    idx += 1;
  }

  folly::coro::blockingWait(folly::coro::collectAllRange(std::move(tasks)));
}

}  // namespace hf3fs::storage
