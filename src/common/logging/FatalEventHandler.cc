#include "common/logging/FatalEventHandler.h"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <folly/logging/LogHandler.h>
#include <folly/logging/LogHandlerConfig.h>
#include <folly/logging/LogLevel.h>
#include <folly/logging/LogMessage.h>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>

namespace hf3fs::logging {
namespace {

std::shared_ptr<const FatalEventCallback> &callbackStorage() {
  static std::shared_ptr<const FatalEventCallback> callback;
  return callback;
}

thread_local uint32_t fatalEventSuppressionDepth = 0;
thread_local bool invokingCallback = false;

class CallbackGuard {
 public:
  CallbackGuard() { invokingCallback = true; }
  ~CallbackGuard() { invokingCallback = false; }

  CallbackGuard(const CallbackGuard &) = delete;
  CallbackGuard &operator=(const CallbackGuard &) = delete;
};

class FatalEventHandler final : public folly::LogHandler {
 public:
  FatalEventHandler(folly::LogLevel level, folly::LogHandlerConfig config)
      : level_(level),
        config_(std::move(config)) {}

  void handleMessage(const folly::LogMessage &message, const folly::LogCategory *) override {
    if (message.getLevel() < level_) {
      return;
    }

    if (fatalEventSuppressionDepth != 0) {
      return;
    }

    if (invokingCallback) {
      return;
    }

    auto callback = std::atomic_load_explicit(&callbackStorage(), std::memory_order_acquire);
    if (!callback) {
      return;
    }

    CallbackGuard guard;
    try {
      (*callback)(message);
    } catch (...) {
      // Logging from here would recurse into this handler. Keep the original
      // fatal log path intact and report callback failure directly instead.
      std::fputs("fatal_event callback failed\n", stderr);
    }
  }

  void flush() override {}

  folly::LogHandlerConfig getConfig() const override { return config_; }

 private:
  folly::LogLevel level_;
  folly::LogHandlerConfig config_;
};

}  // namespace

void setFatalEventCallback(FatalEventCallback callback) {
  if (!callback) {
    clearFatalEventCallback();
    return;
  }

  std::shared_ptr<const FatalEventCallback> value = std::make_shared<FatalEventCallback>(std::move(callback));
  std::atomic_store_explicit(&callbackStorage(), std::move(value), std::memory_order_release);
}

void clearFatalEventCallback() {
  std::atomic_store_explicit(&callbackStorage(),
                             std::shared_ptr<const FatalEventCallback>{},
                             std::memory_order_release);
}

ScopedFatalEventSuppression::ScopedFatalEventSuppression(bool enabled)
    : enabled_(enabled) {
  if (enabled_) {
    ++fatalEventSuppressionDepth;
  }
}

ScopedFatalEventSuppression::~ScopedFatalEventSuppression() {
  if (enabled_) {
    --fatalEventSuppressionDepth;
  }
}

std::shared_ptr<folly::LogHandler> FatalEventHandlerFactory::createHandler(const Options &options) {
  auto level = folly::LogLevel::DFATAL;
  for (const auto &[name, value] : options) {
    if (name == "level") {
      level = folly::stringToLogLevel(value);
    } else {
      throw std::invalid_argument("unknown fatal_event handler option: " + name);
    }
  }

  return std::make_shared<FatalEventHandler>(level, folly::LogHandlerConfig(getType(), options));
}

}  // namespace hf3fs::logging
