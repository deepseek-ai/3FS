#pragma once

#include <atomic>
#include <condition_variable>
#include <deque>
#include <folly/Random.h>
#include <folly/ScopeGuard.h>
#include <future>
#include <mutex>

#include "SerdeObjectWriter.h"
#include "common/monitor/Recorder.h"
#include "common/monitor/ScopedMetricsWriter.h"
#include "common/utils/ConfigBase.h"
#include "common/utils/Path.h"
#include "common/utils/SysResource.h"
#include "common/utils/UtcTime.h"

namespace hf3fs::analytics {

// A payload type may declare string columns that hold arbitrary bytes (file names, paths, ...):
//
//   static std::vector<std::string> traceBinaryColumns();
//
// returns flattened payload column names (the "_" wrapper adds no prefix). Those columns are
// written as parquet BINARY instead of STRING, so non-UTF-8 values are stored verbatim and the
// files stay valid for strict UTF-8 consumers.
template <typename T>
concept WithTraceBinaryColumns = requires {
  { T::traceBinaryColumns() } -> std::convertible_to<std::vector<std::string>>;
};

template <serde::SerdeType SerdeType>
class StructuredTraceLog : public folly::MoveOnly {
  struct TraceMeta {
    SERDE_STRUCT_FIELD(timestamp, std::time_t{});
    SERDE_STRUCT_FIELD(hostname, String{});
  };

  struct StructuredTrace {
    SERDE_STRUCT_FIELD(trace_meta, TraceMeta{});
    SERDE_STRUCT_FIELD(_, SerdeType{});
  };

  using WriterType = SerdeObjectWriter<StructuredTrace>;
  using WriterPtr = std::shared_ptr<WriterType>;

  struct WriterWaiter {
    bool allowDisabled;
    bool forFlush;
    bool ready = false;
    bool create = false;
    WriterPtr writer{};
    std::condition_variable available{};
  };

 public:
  class Config : public hf3fs::ConfigBase<Config> {
   public:
    CONFIG_ITEM(trace_file_dir, Path{"."});
#ifndef NDEBUG
    CONFIG_HOT_UPDATED_ITEM(enabled, false);
    CONFIG_HOT_UPDATED_ITEM(dump_interval, 60_min);
#else
    CONFIG_HOT_UPDATED_ITEM(enabled, true);
    CONFIG_HOT_UPDATED_ITEM(dump_interval, 30_s);
#endif
    CONFIG_HOT_UPDATED_ITEM(max_num_writers, size_t{1}, ConfigCheckers::checkPositive);
    CONFIG_HOT_UPDATED_ITEM(max_row_group_length, size_t{100'000});
  };

 public:
  StructuredTraceLog(const Config &config)
      : config_(config),
        enabled_(config.enabled()),
        typename_(nameof::nameof_short_type<SerdeType>()),
        hostname_(SysResource::hostname().value_or("unknown_host")),
        latencyTagSet_(
            {{monitor::TagKey::kTag, typename_}, {monitor::TagKey::kInstance, fmt::to_string(fmt::ptr(this))}}),
        createLatency_("trace_log.create_latency", latencyTagSet_),
        appendLatency_("trace_log.append_latency", latencyTagSet_),
        flushLatency_("trace_log.flush_latency", latencyTagSet_),
        maxNumWriters_(config.max_num_writers()) {
    onConfigUpdated_ = config_.addCallbackGuard([this]() {
      bool enabled = config_.enabled();
      if (enabled_ != enabled) {
        enableTraceLog(enabled);
        if (!enabled) flush(false /*async*/);
      }

      if (maxNumWriters_ != config_.max_num_writers()) {
        updateMaxNumWriters(config_.max_num_writers());
      }
    });

    uint64_t secsUntilFirstDump =
        folly::Random::rand64(config_.dump_interval().asSec().count() / 2, config_.dump_interval().asSec().count());
    nextDumpTime_ = microsecondsSinceEpoch(UtcClock::now() + std::chrono::seconds{secsUntilFirstDump});
  }

  ~StructuredTraceLog() {
    onConfigUpdated_.reset();
    close();
  }

  bool open() {
    auto writer = getOrCreateWriter(true /*allowDisabled*/);
    if (!writer) return false;
    returnWriter(std::move(writer));
    return true;
  }

  std::shared_ptr<SerdeType> newEntry(const SerdeType &init = SerdeType{}) {
    auto ptr = new SerdeType(init);
    return std::shared_ptr<SerdeType>(ptr, [this](SerdeType *ptr) {
      this->append(*ptr);
      delete ptr;
    });
  }

  void append(const SerdeType &msg) {
    if (!enabled_) return;

    {
      monitor::ScopedLatencyWriter appendLatency(appendLatency_);
      StructuredTrace trace{
          .trace_meta = TraceMeta{.timestamp = UtcClock::secondsSinceEpoch(), .hostname = hostname_},
          ._ = msg,
      };

      WriterPtr writer = getOrCreateWriter();

      if (!writer) return;

      auto returnGuard = folly::makeGuard([&] { returnWriter(std::move(writer)); });
      *writer << trace;
    }

    auto currentTime = microsecondsSinceEpoch(UtcClock::now());

    if (UNLIKELY(currentTime >= nextDumpTime_)) {
      nextDumpTime_ = currentTime + config_.dump_interval().asUs().count();
      flush(true /*async*/);
    }
  }

  void flush(bool async, bool shutdown = false) {
    // Serialize access to the future. A synchronous flush (especially close) must
    // wait for an earlier rotation, rather than returning while it still uses us.
    std::unique_lock flushLock(flushMutex_, std::defer_lock);
    if (async) {
      if (!flushLock.try_lock()) return;
      if (asyncFlush_.valid() && asyncFlush_.wait_for(std::chrono::seconds{0}) != std::future_status::ready) return;
    } else {
      flushLock.lock();
    }

    monitor::ScopedLatencyWriter flushLatency(flushLatency_);
    if (asyncFlush_.valid()) asyncFlush_.wait();
    {
      std::lock_guard lock(writerMutex_);
      if (stopping_ && !shutdown) return;
    }

    auto rotate = [this, shutdown]() {
      size_t numWritersToClose;
      {
        std::lock_guard lock(writerMutex_);
        numWritersToClose = numWriters_;
      }
      auto now = UtcClock::now();

      XLOGF(INFO, "Flushing {} {} log writers in directory {}", numWritersToClose, typename_, config_.trace_file_dir());

      for (size_t i = 0; numWritersToClose > 0; i++) {
        // give up flushing old writers after trying for too many loops
        if (!shutdown && i >= 10 * maxNumWriters_) {
          break;
        }

        auto writer = getOrCreateWriter(true /*allowDisabled*/, true /*forFlush*/);
        // A concurrent creation may have failed since the snapshot above.
        if (!writer) {
          numWritersToClose = 0;
          break;
        }

        if (!shutdown && writer->createTime() > now) {
          returnWriter(std::move(writer));
          continue;
        }

        if (writer->ok()) {
          // add an empty trace at the end of log
          *writer << StructuredTrace{.trace_meta = {.timestamp = UtcClock::secondsSinceEpoch(), .hostname = hostname_}};
        }

        try {
          writer.reset();
        } catch (const std::exception &ex) {
          XLOGF(ERR,
                "Failed to close {} log writer in directory {}, error: {}",
                typename_,
                config_.trace_file_dir(),
                ex.what());
        }

        bool retire;
        {
          std::lock_guard lock(writerMutex_);
          retire = shutdown || numWriters_ > maxNumWriters_;
          if (retire) {
            --numWriters_;
            wakeWaiters();
          }
        }
        if (!retire) {
          // Keep the old writer's reservation until replacement succeeds or
          // fails. Never put a null writer into the available queue.
          if (auto replacement = createReservedWriter()) returnWriter(std::move(replacement));
        }

        numWritersToClose--;
      }

      if (numWritersToClose > 0) {
        XLOGF(WARN,
              "Still have {} {} log writers not closed in directory {}",
              numWritersToClose,
              typename_,
              config_.trace_file_dir());
      } else {
        XLOGF(INFO, "Flushed {} trace log in directory {}", typename_, config_.trace_file_dir());
      }
    };
    // std::async throws std::system_error when no thread can be started. Callers append from
    // request and GC coroutines, which must not see that exception: skip a periodic rotation (the
    // next dump interval retries), and rotate inline for a synchronous flush.
    try {
      asyncFlush_ = std::async(std::launch::async, rotate);
    } catch (const std::system_error &ex) {
      XLOGF(ERR,
            "Failed to start {} trace log flush in directory {}: {}",
            typename_,
            config_.trace_file_dir(),
            ex.what());
      if (!async) rotate();
      return;
    }

    if (!async) asyncFlush_.wait();
  }

  void close() {
    {
      std::lock_guard lock(writerMutex_);
      stopping_ = true;
      enabled_ = false;
      wakeWaiters(true /*cancelDisabled*/);
    }
    logEnabled(false);
    flush(false /*async*/, true /*shutdown*/);
    XLOGF(INFO, "Closed {} trace log in directory {}", typename_, config_.trace_file_dir());
  }

 private:
  uint64_t microsecondsSinceEpoch(const UtcTime &time) const {
    return std::chrono::duration_cast<std::chrono::microseconds>((time).time_since_epoch()).count();
  }

  WriterPtr getOrCreateWriter(bool allowDisabled = false, bool forFlush = false) {
    std::unique_lock lock(writerMutex_);
    if (!forFlush && (stopping_ || (!allowDisabled && !enabled_))) return nullptr;
    // Do not let a new caller take a writer already owed to an older waiter.
    if (writerWaiters_.empty()) {
      if (!writerPool_.empty()) {
        auto writer = std::move(writerPool_.front());
        writerPool_.pop_front();
        return writer;
      }
      if (forFlush && numWriters_ == 0) return nullptr;
      if (!forFlush && numWriters_ < maxNumWriters_) {
        ++numWriters_;
        lock.unlock();
        return createReservedWriter();
      }
    }

    WriterWaiter waiter{.allowDisabled = allowDisabled, .forFlush = forFlush};
    writerWaiters_.push_back(&waiter);
    waiter.available.wait(lock, [&] { return waiter.ready; });
    lock.unlock();
    return waiter.create ? createReservedWriter() : std::move(waiter.writer);
  }

  // Called with writerMutex_ held. Hand off resources before notifying, so a
  // fast appender cannot repeatedly reacquire a writer ahead of older waiters.
  void wakeWaiters(bool cancelDisabled = false) {
    if (cancelDisabled) {
      // A flusher waiting for a borrowed writer must not prevent disabled
      // appenders behind it from exiting immediately.
      for (auto it = writerWaiters_.begin(); it != writerWaiters_.end();) {
        auto &waiter = **it;
        if (!waiter.forFlush && (stopping_ || (!waiter.allowDisabled && !enabled_))) {
          it = writerWaiters_.erase(it);
          waiter.ready = true;
          waiter.available.notify_one();
        } else {
          ++it;
        }
      }
    }
    while (!writerWaiters_.empty()) {
      auto &waiter = *writerWaiters_.front();
      if (!writerPool_.empty()) {
        waiter.writer = std::move(writerPool_.front());
        writerPool_.pop_front();
      } else if (!waiter.forFlush && numWriters_ < maxNumWriters_) {
        ++numWriters_;
        waiter.create = true;
      } else if (!waiter.forFlush || numWriters_ != 0) {
        break;
      }
      writerWaiters_.pop_front();
      waiter.ready = true;
      // Notify under the mutex: the waiter cannot destroy its condition
      // variable until notification has finished and it reacquires the mutex.
      waiter.available.notify_one();
    }
  }

  void returnWriter(WriterPtr writer) {
    if (!writer->ok()) {
      enableTraceLog(false);
      // Retain the reservation until closing finishes, so close() also waits
      // for this writer. A failed writer must not be reused after re-enabling.
      writer.reset();
      {
        std::lock_guard lock(writerMutex_);
        --numWriters_;
        wakeWaiters();
      }
      return;
    }
    {
      std::lock_guard lock(writerMutex_);
      writerPool_.push_back(std::move(writer));
      wakeWaiters();
    }
  }

  WriterPtr createReservedWriter() {
    WriterPtr writer;
    try {
      writer = createNewWriter();
    } catch (const std::exception &ex) {
      XLOGF(ERR, "Failed to create {} trace log writer: {}", typename_, ex.what());
    }
    if (!writer) {
      {
        std::lock_guard lock(writerMutex_);
        --numWriters_;
        enabled_ = false;
        wakeWaiters(true /*cancelDisabled*/);
      }
      // Wake both appenders and flushers: capacity has changed and appenders
      // already waiting for a writer must observe that tracing was disabled.
      XLOGF(CRITICAL, "Cannot get a writer of {} trace log in directory {}", typename_, config_.trace_file_dir());
      logEnabled(false);
    }
    return writer;
  }

  WriterPtr createNewWriter() {
    monitor::ScopedLatencyWriter createLatency(createLatency_);
    auto timestamp = fmt::localtime(UtcClock::to_time_t(UtcClock::now()));
    Path logfilePath =
        config_.trace_file_dir() / Path{fmt::format("{:%Y-%m-%d}", timestamp)} / Path{hostname_} /
        Path{
            fmt::format("{}.{}.{:%Y-%m-%d-%H-%M-%S}.{}.parquet", typename_, hostname_, timestamp, nextLogFileIndex_++)};

    if (!boost::filesystem::exists(logfilePath.parent_path())) {
      boost::system::error_code err{};
      boost::filesystem::create_directories(logfilePath.parent_path(), err);
      if (UNLIKELY(err.failed())) {
        XLOGF(CRITICAL, "Failed to create directory {}, error: {}", logfilePath.parent_path(), err.message());
        return nullptr;
      }
    }

    XLOGF(INFO, "Opening {} trace log: {}", typename_, logfilePath);
    return WriterType::open(logfilePath, writerOptions());
  }

  static SerdeWriterOptions writerOptions() {
    SerdeWriterOptions options;
    if constexpr (WithTraceBinaryColumns<SerdeType>) {
      options.stringAsBinary = includeColumns(SerdeType::traceBinaryColumns());
    }
    return options;
  }

  void enableTraceLog(bool enable) {
    {
      std::lock_guard lock(writerMutex_);
      enable = enable && !stopping_;
      enabled_ = enable;
      wakeWaiters(true /*cancelDisabled*/);
    }
    logEnabled(enable);
  }

  void logEnabled(bool enable) {
    XLOGF(INFO,
          "{} {} trace log in directory {}",
          enable ? "Enabled" : "Disabled",
          typename_,
          config_.trace_file_dir());
  }

  void updateMaxNumWriters(size_t newMaxNumWriters) {
    XLOGF(INFO,
          "Update max num of writers from {} to {} for {} trace log in directory {}",
          maxNumWriters_.load(),
          newMaxNumWriters,
          typename_,
          config_.trace_file_dir());
    bool doFlush;
    {
      std::lock_guard lock(writerMutex_);
      doFlush = maxNumWriters_ > newMaxNumWriters;
      maxNumWriters_ = newMaxNumWriters;
      wakeWaiters();
    }
    if (doFlush) flush(false /*async*/);
  }

 private:
  const Config &config_;
  std::atomic_bool enabled_ = false;
  const std::string typename_;
  const std::string hostname_;

  const monitor::TagSet latencyTagSet_;
  monitor::LatencyRecorder createLatency_;
  monitor::LatencyRecorder appendLatency_;
  monitor::LatencyRecorder flushLatency_;

  std::unique_ptr<ConfigCallbackGuard> onConfigUpdated_;
  std::atomic_size_t maxNumWriters_;
  std::atomic_size_t nextLogFileIndex_ = 1;
  std::mutex writerMutex_;
  // Includes writers being created, borrowed by append, or replaced by flush.
  // All pool state is protected by writerMutex_; file I/O runs outside it.
  size_t numWriters_ = 0;
  bool stopping_ = false;
  std::deque<WriterPtr> writerPool_;
  std::deque<WriterWaiter *> writerWaiters_;

  std::atomic_uint64_t nextDumpTime_;
  std::mutex flushMutex_;
  std::future<void> asyncFlush_;
};

}  // namespace hf3fs::analytics
