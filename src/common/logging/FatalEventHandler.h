#pragma once

#include <folly/Range.h>
#include <folly/logging/LogHandlerFactory.h>
#include <functional>
#include <memory>

namespace folly {
class LogMessage;
}

namespace hf3fs::logging {

using FatalEventCallback = std::function<void(const folly::LogMessage &)>;

// Installs the process-wide callback used by fatal_event handlers. The callback
// can be invoked concurrently by logging threads.
void setFatalEventCallback(FatalEventCallback callback);
void clearFatalEventCallback();

// Suppresses fatal_event callbacks on the current thread for the lifetime of
// the guard. This is used when a more specific structured event was already
// reported immediately before the original fatal log.
class ScopedFatalEventSuppression {
 public:
  explicit ScopedFatalEventSuppression(bool enabled = true);
  ~ScopedFatalEventSuppression();

  ScopedFatalEventSuppression(const ScopedFatalEventSuppression &) = delete;
  ScopedFatalEventSuppression &operator=(const ScopedFatalEventSuppression &) = delete;

 private:
  bool enabled_;
};

class FatalEventHandlerFactory : public folly::LogHandlerFactory {
 public:
  folly::StringPiece getType() const override { return "fatal_event"; }

  std::shared_ptr<folly::LogHandler> createHandler(const Options &options) override;
};

}  // namespace hf3fs::logging
