#pragma once

#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>

#include "monitor_collector/service/MonitorCollectorBatch.h"
#include "monitor_collector/service/MonitorCollectorService.h"

namespace hf3fs::monitor {

class MonitorCollectorOperator {
 public:
  using ReporterFactory = std::function<std::unique_ptr<Reporter>()>;

  MonitorCollectorOperator(const MonitorCollectorService::Config &cfg, ReporterFactory reporterFactory = {});
  ~MonitorCollectorOperator();

  CoTryTask<void> write(std::vector<Sample> &&samples);
  // Stop accepting input. Writers keep draining accepted data until destruction.
  void close();

 private:
  using Clock = MonitorCollectorBatch::Clock;
  struct InputBatch {
    std::vector<Sample> samples;
    Clock::time_point receivedAt;
  };
  struct CommitBatch {
    std::vector<Sample> samples;
    Clock::time_point receivedAt;
    size_t bytes;
  };

  void batchThreadFunc();
  void enqueueBatch(MonitorCollectorBatch &batch);
  void connThreadFunc();
  void monitorThreadFunc(std::stop_token stoken);

  const MonitorCollectorService::Config &cfg_;
  ReporterFactory reporterFactory_;
  std::mutex m_;
  std::condition_variable inputCv_;
  std::condition_variable inputSpaceCv_;
  std::condition_variable readyCv_;
  std::condition_variable readySpaceCv_;
  std::condition_variable_any monitorCv_;
  std::deque<InputBatch> inputQueue_;
  std::deque<CommitBatch> readyQueue_;
  bool closed_ = false;
  bool batcherDone_ = false;
  std::vector<std::jthread> writers_;
  std::jthread batchThread_;
  std::jthread monitorThread_;
};

}  // namespace hf3fs::monitor
