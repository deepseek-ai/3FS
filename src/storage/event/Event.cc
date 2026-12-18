#include "storage/event/Event.h"

#include <cstdio>
#include <folly/json.h>
#include <folly/logging/Logger.h>
#include <folly/logging/xlog.h>

#include "common/monitor/Recorder.h"
#include "common/utils/UtcTime.h"

namespace hf3fs::storage {
namespace {

constexpr uint32_t kSchemaVersion = 1;

folly::Logger diskReadFailureLogger("eventlog.Storage.DiskReadFailure");
folly::Logger diskWriteFailureLogger("eventlog.Storage.DiskWriteFailure");
folly::Logger rocksDBFailureLogger("eventlog.Storage.RocksDBFailure");
folly::Logger targetOfflineLogger("eventlog.Storage.TargetOffline");
folly::Logger readChecksumMismatchLogger("eventlog.Storage.ReadChecksumMismatch");
folly::Logger writeChecksumMismatchLogger("eventlog.Storage.WriteChecksumMismatch");
folly::Logger heartbeatFailureLogger("eventlog.Storage.HeartbeatFailure");
folly::Logger fatalLogger("eventlog.Storage.Fatal");
folly::Logger unknownLogger("eventlog.Storage.Unknown");

monitor::CountRecorder fatalEventRecorder("storage.fatal");
monitor::CountRecorder importantEventRecorder("storage.important_event");

folly::Logger &getLogger(ImportantEvent::Type type) {
  switch (type) {
    case ImportantEvent::Type::DiskReadFailure:
      return diskReadFailureLogger;
    case ImportantEvent::Type::DiskWriteFailure:
      return diskWriteFailureLogger;
    case ImportantEvent::Type::RocksDBFailure:
      return rocksDBFailureLogger;
    case ImportantEvent::Type::TargetOffline:
      return targetOfflineLogger;
    case ImportantEvent::Type::ReadChecksumMismatch:
      return readChecksumMismatchLogger;
    case ImportantEvent::Type::WriteChecksumMismatch:
      return writeChecksumMismatchLogger;
    case ImportantEvent::Type::HeartbeatFailure:
      return heartbeatFailureLogger;
    case ImportantEvent::Type::Fatal:
      return fatalLogger;
  }
  return unknownLogger;
}

}  // namespace

ImportantEvent::ImportantEvent(Type type, std::string_view source)
    : type_(type),
      data_(folly::dynamic::object()),
      metricTags_(monitor::instanceTagSet(std::string(typeName(type)))) {
  addField("event", std::string(typeName(type)));
  addField("ts", UtcClock::now().toMicroseconds());
  addField("schema_version", kSchemaVersion);
  addField("component", "storage");
  addField("source", std::string(source));
}

ImportantEvent &ImportantEvent::addMetricTag(monitor::TagKey key, std::string_view value) {
  metricTags_.addTag(key, value);
  return *this;
}

void ImportantEvent::report() const noexcept {
  // Queue the JSON event on the asynchronous local diagnostic channel before
  // the periodically collected (and therefore best-effort) monitor sample.
  log();
  try {
    importantEventRecorder.addSample(1, metricTags_);
    if (type_ == Type::Fatal) {
      // Keep the existing alert series alive while dashboards migrate to the
      // richer storage.important_event metric.
      fatalEventRecorder.addSample(1);
    }
  } catch (...) {
    std::fputs("important event metric reporting failed\n", stderr);
  }
}

void ImportantEvent::reportBeforeFatal() const noexcept {
  report();
  if (type_ != Type::Fatal) {
    try {
      fatalEventRecorder.addSample(1);
    } catch (...) {
      std::fputs("legacy fatal event metric reporting failed\n", stderr);
    }
  }
}

logging::ScopedFatalEventSuppression ImportantEvent::reportAndSuppressFatal() const noexcept {
  reportBeforeFatal();
  return logging::ScopedFatalEventSuppression{};
}

void ImportantEvent::reportConstructionFailure() noexcept {
  std::fputs("important event construction failed\n", stderr);
}

std::string_view ImportantEvent::typeName(Type type) {
  switch (type) {
    case Type::DiskReadFailure:
      return "DiskReadFailure";
    case Type::DiskWriteFailure:
      return "DiskWriteFailure";
    case Type::RocksDBFailure:
      return "RocksDBFailure";
    case Type::TargetOffline:
      return "TargetOffline";
    case Type::ReadChecksumMismatch:
      return "ReadChecksumMismatch";
    case Type::WriteChecksumMismatch:
      return "WriteChecksumMismatch";
    case Type::HeartbeatFailure:
      return "HeartbeatFailure";
    case Type::Fatal:
      return "Fatal";
  }
  return "Unknown";
}

void ImportantEvent::log() const noexcept {
  try {
    folly::json::serialization_opts opts;
    opts.pretty_formatting = false;
    opts.sort_keys = false;
    opts.skip_invalid_utf8 = true;
    FB_LOG(getLogger(type_), INFO, folly::json::serialize(data_, opts));
  } catch (...) {
    std::fputs("important event JSON logging failed\n", stderr);
  }
}

}  // namespace hf3fs::storage
