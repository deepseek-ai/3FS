#include "common/logging/LogInit.h"

#include <folly/logging/Init.h>
#include <folly/logging/LoggerDB.h>
#include <memory>

#include "common/logging/FatalEventHandler.h"
#include "common/logging/FileHandlerFactory.h"

namespace hf3fs::logging {
namespace {
bool tryInitLogHandlers() {
  static auto inited = [] {
    folly::LoggerDB::get().registerHandlerFactory(std::make_unique<FileHandlerFactory>());
    folly::LoggerDB::get().registerHandlerFactory(std::make_unique<EventLogHandlerFactory>());
    folly::LoggerDB::get().registerHandlerFactory(std::make_unique<FatalEventHandlerFactory>());
    return true;
  }();
  return inited;
}

[[nodiscard]] auto getInitLogMutexGuard() {
  static std::mutex mu;
  return std::unique_lock{mu};
}

bool &getLogInited() {
  static bool logInited = false;
  return logInited;
}

void initLog(const String &config, bool force, auto initialize) {
  auto lockGuard = getInitLogMutexGuard();
  if (force || !getLogInited()) {
    initialize(config);
    getLogInited() = true;
  }
}
}  // namespace
void initLogHandlers() { tryInitLogHandlers(); }

bool init(const String &config) {
  tryInitLogHandlers();

  try {
    initLog(config, /*force=*/true, folly::initLogging);
  } catch (const std::exception &ex) {
    fprintf(stderr, "error parsing logging configuration: %s\n", ex.what());
    return false;
  }

  return true;
}

void initOrDie(const String &config) {
  tryInitLogHandlers();
  initLog(config, /*force=*/true, folly::initLoggingOrDie);
}

void tryInitOrDie(const String &config) {
  tryInitLogHandlers();
  initLog(config, /*force=*/false, folly::initLoggingOrDie);
}
}  // namespace hf3fs::logging
