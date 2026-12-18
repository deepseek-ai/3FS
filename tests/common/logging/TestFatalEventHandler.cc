#include <atomic>
#include <folly/logging/LogCategory.h>
#include <folly/logging/LogHandler.h>
#include <folly/logging/LogHandlerConfig.h>
#include <folly/logging/LogLevel.h>
#include <folly/logging/LogMessage.h>
#include <folly/logging/LoggerDB.h>
#include <gtest/gtest.h>
#include <stdexcept>
#include <thread>
#include <vector>

#include "common/logging/FatalEventHandler.h"

namespace hf3fs::test {
namespace {

using namespace ::hf3fs::logging;

class CallbackReset {
 public:
  ~CallbackReset() { clearFatalEventCallback(); }
};

folly::LogMessage makeMessage(folly::LogLevel level, std::string text = "message") {
  auto *category = folly::LoggerDB::get().getCategory("test.fatal_event_handler");
  return folly::LogMessage(category, level, "TestFatalEventHandler.cc", 42, "test", std::move(text));
}

TEST(TestFatalEventHandler, DefaultLevelAndConfig) {
  FatalEventHandlerFactory factory;
  auto handler = factory.createHandler({});
  auto config = handler->getConfig();

  ASSERT_TRUE(config.type.has_value());
  EXPECT_EQ(*config.type, "fatal_event");
  EXPECT_TRUE(config.options.empty());

  CallbackReset reset;
  std::vector<std::string> messages;
  setFatalEventCallback([&](const folly::LogMessage &message) { messages.push_back(message.getMessage()); });

  auto critical = makeMessage(folly::LogLevel::CRITICAL, "critical");
  handler->handleMessage(critical, critical.getCategory());
  EXPECT_TRUE(messages.empty());

  auto dfatal = makeMessage(folly::LogLevel::DFATAL, "dfatal");
  handler->handleMessage(dfatal, dfatal.getCategory());
  ASSERT_EQ(messages.size(), 1);
  EXPECT_EQ(messages.front(), "dfatal");
}

TEST(TestFatalEventHandler, ConfiguredLevelAndInvalidOption) {
  FatalEventHandlerFactory factory;
  auto handler = factory.createHandler({{"level", "FATAL"}});

  CallbackReset reset;
  std::atomic<size_t> count{0};
  setFatalEventCallback([&](const folly::LogMessage &) { ++count; });

  auto dfatal = makeMessage(folly::LogLevel::DFATAL);
  handler->handleMessage(dfatal, dfatal.getCategory());
  EXPECT_EQ(count, 0);

  auto fatal = makeMessage(folly::LogLevel::FATAL);
  handler->handleMessage(fatal, fatal.getCategory());
  EXPECT_EQ(count, 1);

  EXPECT_THROW(factory.createHandler({{"unknown", "value"}}), std::invalid_argument);
  EXPECT_THROW(factory.createHandler({{"level", "not-a-level"}}), std::range_error);
}

TEST(TestFatalEventHandler, SuppressionIsScopedAndThreadLocal) {
  FatalEventHandlerFactory factory;
  auto handler = factory.createHandler({});

  CallbackReset reset;
  std::atomic<size_t> count{0};
  setFatalEventCallback([&](const folly::LogMessage &) { ++count; });

  {
    ScopedFatalEventSuppression suppression;
    auto critical = makeMessage(folly::LogLevel::CRITICAL);
    handler->handleMessage(critical, critical.getCategory());

    auto suppressed = makeMessage(folly::LogLevel::DFATAL);
    handler->handleMessage(suppressed, suppressed.getCategory());
    EXPECT_EQ(count, 0);

    std::thread otherThread([&] {
      auto message = makeMessage(folly::LogLevel::DFATAL);
      handler->handleMessage(message, message.getCategory());
    });
    otherThread.join();
    EXPECT_EQ(count, 1);
  }

  auto afterScope = makeMessage(folly::LogLevel::DFATAL);
  handler->handleMessage(afterScope, afterScope.getCategory());
  EXPECT_EQ(count, 2);

  // A scope with no fatal log must not suppress a later unrelated message.
  { ScopedFatalEventSuppression suppression; }
  handler->handleMessage(afterScope, afterScope.getCategory());
  EXPECT_EQ(count, 3);
}

TEST(TestFatalEventHandler, CallbackIsReentrantAndExceptionSafe) {
  FatalEventHandlerFactory factory;
  auto handler = factory.createHandler({});
  auto message = makeMessage(folly::LogLevel::DFATAL);

  CallbackReset reset;
  size_t count = 0;
  setFatalEventCallback([&](const folly::LogMessage &) {
    ++count;
    handler->handleMessage(message, message.getCategory());
  });
  handler->handleMessage(message, message.getCategory());
  EXPECT_EQ(count, 1);

  setFatalEventCallback([](const folly::LogMessage &) { throw std::runtime_error("failure"); });
  EXPECT_NO_THROW(handler->handleMessage(message, message.getCategory()));

  setFatalEventCallback([&](const folly::LogMessage &) { ++count; });
  handler->handleMessage(message, message.getCategory());
  EXPECT_EQ(count, 2);
}

}  // namespace
}  // namespace hf3fs::test
