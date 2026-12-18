#pragma once

#include <chrono>
#include <folly/dynamic.h>
#include <string_view>
#include <utility>

#include "common/logging/FatalEventHandler.h"
#include "common/monitor/Sample.h"

namespace hf3fs::storage {

// A low-frequency, operationally important storage event.  The JSON event log
// contains the high-cardinality diagnostic details, while metricTags_ is kept
// deliberately separate for low-cardinality alerting dimensions.
class ImportantEvent {
 public:
  enum class Type {
    DiskReadFailure,
    DiskWriteFailure,
    RocksDBFailure,
    TargetOffline,
    ReadChecksumMismatch,
    WriteChecksumMismatch,
    HeartbeatFailure,
    Fatal,
  };

  ImportantEvent(Type type, std::string_view source);

  ImportantEvent &addField(folly::dynamic key, folly::dynamic value) {
    data_.insert(std::move(key), std::move(value));
    return *this;
  }

  template <typename Rep, typename Period>
  ImportantEvent &addField(folly::dynamic key, std::chrono::duration<Rep, Period> value) {
    return addField(std::move(key), value.count());
  }

  // Only stable, low-cardinality dimensions with supported monitor keys belong
  // here. Use "tag" for the operation or reason; "instance" holds the event type.
  // Paths, target IDs, chunk IDs, checksums, and errors belong in addField().
  ImportantEvent &addMetricTag(monitor::TagKey key, std::string_view value);

  void report() const noexcept;

  // Reports a typed event immediately before a fatal log while preserving the
  // legacy storage.fatal counter during migration.
  void reportBeforeFatal() const noexcept;

  // Use when a typed event is immediately followed by a DFATAL/FATAL log. The
  // returned guard must remain alive across that log statement.
  [[nodiscard]] logging::ScopedFatalEventSuppression reportAndSuppressFatal() const noexcept;

  // Build and report an event inside a single exception boundary.  Event
  // reporting is best effort and must never replace the storage failure that
  // the caller is handling (including allocation/formatting failures while
  // constructing diagnostic fields).
  template <typename AddDetails>
  static void reportNoexcept(Type type, std::string_view source, AddDetails &&addDetails) noexcept {
    try {
      ImportantEvent event(type, source);
      std::forward<AddDetails>(addDetails)(event);
      event.report();
    } catch (...) {
      reportConstructionFailure();
    }
  }

  // Fatal-path variant.  Suppression is enabled only when the typed event was
  // built and reported; otherwise the generic fatal_event handler remains as
  // the fallback for the following DFATAL/FATAL log.
  template <typename AddDetails>
  [[nodiscard]] static logging::ScopedFatalEventSuppression
  reportAndSuppressFatalNoexcept(Type type, std::string_view source, AddDetails &&addDetails) noexcept {
    try {
      ImportantEvent event(type, source);
      std::forward<AddDetails>(addDetails)(event);
      event.reportBeforeFatal();
      return logging::ScopedFatalEventSuppression{true};
    } catch (...) {
      reportConstructionFailure();
      return logging::ScopedFatalEventSuppression{false};
    }
  }

  static std::string_view typeName(Type type);

 private:
  static void reportConstructionFailure() noexcept;
  void log() const noexcept;

  Type type_;
  folly::dynamic data_;
  monitor::TagSet metricTags_;
};

}  // namespace hf3fs::storage
