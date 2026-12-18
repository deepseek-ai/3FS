#include <algorithm>

#include "common/app/TwoPhaseApplication.h"
#include "common/logging/FatalEventHandler.h"
#include "folly/ScopeGuard.h"
#include "folly/logging/LogCategory.h"
#include "folly/logging/LogLevel.h"
#include "folly/logging/LogMessage.h"
#include "memory/common/OverrideCppNewDelete.h"
#include "storage/event/Event.h"
#include "storage/service/StorageServer.h"

int main(int argc, char *argv[]) {
  using namespace hf3fs;
  logging::setFatalEventCallback([](const folly::LogMessage &message) {
    constexpr size_t kMaxFatalMessageBytes = 64 * 1024;
    storage::ImportantEvent::reportNoexcept(
        storage::ImportantEvent::Type::Fatal,
        "fatal_log",
        [&](storage::ImportantEvent &event) {
          const auto &fullMessage = message.getMessage();
          auto messageSize = fullMessage.size();
          auto keptMessage = std::string_view(fullMessage).substr(0, std::min(messageSize, kMaxFatalMessageBytes));
          event.addField("level", folly::logLevelToString(message.getLevel()))
              .addField("category", message.getCategory() != nullptr ? message.getCategory()->getName() : std::string{})
              .addField("file", message.getFileName().str())
              .addField("line", message.getLineNumber())
              .addField("function", message.getFunctionName().str())
              .addField("thread_id", static_cast<int64_t>(message.getThreadID()))
              .addField("message", std::string(keptMessage))
              .addField("message_length", static_cast<int64_t>(messageSize))
              .addField("message_truncated", messageSize > keptMessage.size());
        });
  });
  SCOPE_EXIT { logging::clearFatalEventCallback(); };
  return TwoPhaseApplication<storage::StorageServer>().run(argc, argv);
}
