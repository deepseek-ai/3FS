#include <algorithm>
#include <array>
#include <fmt/format.h>
#include <folly/ScopeGuard.h>
#include <folly/experimental/TestUtil.h>
#include <folly/json.h>
#include <folly/logging/LogConfigParser.h>
#include <folly/logging/LogMessage.h>
#include <folly/logging/Logger.h>
#include <folly/logging/LoggerDB.h>
#include <fstream>
#include <gtest/gtest.h>
#include <stdexcept>
#include <string>
#include <vector>

#include "common/logging/LogInit.h"
#include "common/monitor/Monitor.h"
#include "storage/event/Event.h"
#include "storage/service/StorageServer.h"

namespace hf3fs::storage {
namespace {

TEST(TestImportantEvent, WritesStructuredEventAndReportsMetric) {
  logging::initLogHandlers();
  auto previousConfig = folly::LoggerDB::get().getConfig();
  SCOPE_EXIT { folly::LoggerDB::get().resetConfig(previousConfig); };

  folly::test::TemporaryDirectory tmpDir;
  auto path = tmpDir.path() / "important-event.log";
  auto logConfig = fmt::format(
      R"JSON({{
        "categories": {{
          ".": {{ "level": "ERR", "handlers": ["stderr"] }},
          "eventlog": {{ "level": "INFO", "inherit": false, "propagate": "ERR", "handlers": ["event"] }}
        }},
        "handlers": {{
          "stderr": {{
            "type": "stream",
            "options": {{ "stream": "stderr", "async": "false" }}
          }},
          "event": {{
            "type": "event",
            "options": {{ "path": "{}", "async": "true", "rotate": "false" }}
          }}
        }}
      }})JSON",
      path.native());
  folly::LoggerDB::get().resetConfig(folly::parseLogConfig(logConfig));

  auto &collector = monitor::Monitor::getDefaultInstance().getCollector();
  std::vector<monitor::Sample> samples;
  collector.collectAll(0, samples, false);
  samples.clear();

  ImportantEvent(ImportantEvent::Type::DiskReadFailure, "aio_read")
      .addField("operation", "read")
      .addField("target_path", "/data/0")
      .addField("invalid_utf8", std::string(1, static_cast<char>(0xff)))
      .addField("status_code", 42)
      .addMetricTag(monitor::TagKey::kTag, "read")
      .report();
  folly::LoggerDB::get().flushAllHandlers();

  std::ifstream file(path);
  ASSERT_TRUE(file.is_open());
  std::string line;
  ASSERT_TRUE(std::getline(file, line));
  auto json = folly::parseJson(line);
  ASSERT_FALSE(std::getline(file, line));
  EXPECT_EQ(json["event"], "DiskReadFailure");
  EXPECT_EQ(json["component"], "storage");
  EXPECT_EQ(json["schema_version"], 1);
  EXPECT_EQ(json["source"], "aio_read");
  EXPECT_EQ(json["operation"], "read");
  EXPECT_EQ(json["target_path"], "/data/0");
  EXPECT_TRUE(json["invalid_utf8"].isString());
  EXPECT_EQ(json["status_code"], 42);
  EXPECT_TRUE(json["ts"].isInt());

  collector.collectAll(0, samples, false);
  auto found = false;
  for (const auto &sample : samples) {
    if (sample.name != "storage.important_event" || !sample.isNumber()) {
      continue;
    }
    auto tags = sample.tags.asMap();
    if (tags["instance"] == "DiskReadFailure" && tags["tag"] == "read") {
      EXPECT_EQ(sample.number(), 1);
      EXPECT_FALSE(tags.contains("operation"));
      EXPECT_FALSE(tags.contains("reason"));
      // High-cardinality JSON fields must not leak into metric dimensions.
      EXPECT_FALSE(tags.contains("target_path"));
      EXPECT_FALSE(tags.contains("status_code"));
      found = true;
    }
  }
  EXPECT_TRUE(found);
}

TEST(TestImportantEvent, HasStableTypeNames) {
  using Type = ImportantEvent::Type;
  constexpr std::array expected{
      std::pair{Type::DiskReadFailure, std::string_view("DiskReadFailure")},
      std::pair{Type::DiskWriteFailure, std::string_view("DiskWriteFailure")},
      std::pair{Type::RocksDBFailure, std::string_view("RocksDBFailure")},
      std::pair{Type::TargetOffline, std::string_view("TargetOffline")},
      std::pair{Type::ReadChecksumMismatch, std::string_view("ReadChecksumMismatch")},
      std::pair{Type::WriteChecksumMismatch, std::string_view("WriteChecksumMismatch")},
      std::pair{Type::HeartbeatFailure, std::string_view("HeartbeatFailure")},
      std::pair{Type::Fatal, std::string_view("Fatal")},
  };
  for (const auto &[type, name] : expected) {
    EXPECT_EQ(ImportantEvent::typeName(type), name);
  }
}

TEST(TestImportantEvent, BuilderFailureIsContained) {
  EXPECT_NO_THROW(ImportantEvent::reportNoexcept(ImportantEvent::Type::DiskWriteFailure,
                                                 "throwing_builder",
                                                 [](ImportantEvent &) { throw std::runtime_error("expected"); }));
}

TEST(TestImportantEvent, FatalHandlerWritesStructuredFallbackWithoutRecursion) {
  logging::initLogHandlers();
  auto previousConfig = folly::LoggerDB::get().getConfig();
  SCOPE_EXIT {
    logging::clearFatalEventCallback();
    folly::LoggerDB::get().resetConfig(previousConfig);
  };

  folly::test::TemporaryDirectory tmpDir;
  auto path = tmpDir.path() / "fatal-event.log";
  auto logConfig = fmt::format(
      R"JSON({{
        "categories": {{
          ".": {{ "level": "INFO", "handlers": ["fatal_event"] }},
          "eventlog": {{ "level": "INFO", "inherit": false, "propagate": "ERR", "handlers": ["event"] }}
        }},
        "handlers": {{
          "fatal_event": {{
            "type": "fatal_event",
            "options": {{ "level": "CRITICAL" }}
          }},
          "event": {{
            "type": "event",
            "options": {{ "path": "{}", "async": "true", "rotate": "false" }}
          }}
        }}
      }})JSON",
      path.native());
  folly::LoggerDB::get().resetConfig(folly::parseLogConfig(logConfig));

  logging::setFatalEventCallback([](const folly::LogMessage &message) {
    ImportantEvent::reportNoexcept(ImportantEvent::Type::Fatal, "fatal_log", [&](ImportantEvent &event) {
      event.addField("category", message.getCategory()->getName()).addField("message", message.getMessage());
    });
  });

  folly::Logger sourceLogger("storage.test_fatal_fallback");
  FB_LOG(sourceLogger, CRITICAL, "fatal fallback integration test");
  folly::LoggerDB::get().flushAllHandlers();

  std::ifstream file(path);
  ASSERT_TRUE(file.is_open());
  std::string line;
  ASSERT_TRUE(std::getline(file, line));
  auto json = folly::parseJson(line);
  ASSERT_FALSE(std::getline(file, line));
  EXPECT_EQ(json["event"], "Fatal");
  EXPECT_EQ(json["source"], "fatal_log");
  EXPECT_EQ(json["category"], "storage.test_fatal_fallback");
  EXPECT_EQ(json["message"], "fatal fallback integration test");
}

TEST(TestImportantEvent, StorageConfigEnablesAsynchronousEventLog) {
  StorageServer::CommonConfig config;

  EXPECT_TRUE(config.log().enable_important_events());

  auto foundCategory = false;
  for (const auto &category : config.log().categories()) {
    if (category.categories() == std::vector<String>{"eventlog"}) {
      EXPECT_FALSE(category.inherit());
      EXPECT_EQ(category.handlers(), std::vector<String>{"event"});
      foundCategory = true;
    }
  }
  EXPECT_TRUE(foundCategory);

  auto foundHandler = false;
  for (const auto &handler : config.log().handlers()) {
    if (handler.name() == "event") {
      EXPECT_EQ(handler.writer_type(), logging::LogHandlerConfig::WriterType::EVENT);
      EXPECT_TRUE(handler.async());
      foundHandler = true;
    }
  }
  EXPECT_TRUE(foundHandler);

  auto foundFatalHandler = false;
  for (const auto &handler : config.log().handlers()) {
    if (handler.name() == "fatal_event") {
      EXPECT_EQ(handler.writer_type(), logging::LogHandlerConfig::WriterType::FATAL_EVENT);
      EXPECT_TRUE(handler.async());
      foundFatalHandler = true;
    }
  }
  EXPECT_TRUE(foundFatalHandler);
}

TEST(TestImportantEvent, StorageConfigRepairsLegacyLogOverrides) {
  StorageServer::CommonConfig config;
  config.log().set_categories({logging::LogConfig::makeRootCategoryConfig()});
  auto legacyEventHandler = logging::LogConfig::makeNormalHandlerConfig();
  legacyEventHandler.set_name("event");
  legacyEventHandler.set_async(false);
  legacyEventHandler.set_file_path("custom-important-events.log");
  legacyEventHandler.set_rotate(false);
  auto overriddenEventHandler = legacyEventHandler;
  overriddenEventHandler.set_file_path("overridden-important-events.log");
  config.log().set_handlers({logging::LogConfig::makeNormalHandlerConfig(),
                             logging::LogConfig::makeErrHandlerConfig(),
                             logging::LogConfig::makeFatalHandlerConfig(),
                             overriddenEventHandler,
                             legacyEventHandler});

  auto generated = folly::parseJson(logging::generateLogConfig(config.log(), "Storage"));
  const auto &rootHandlers = generated["categories"]["."]["handlers"];
  EXPECT_NE(std::find(rootHandlers.begin(), rootHandlers.end(), "fatal_event"), rootHandlers.end());
  EXPECT_EQ(generated["categories"]["eventlog"]["handlers"], folly::dynamic::array("event"));
  EXPECT_EQ(generated["categories"]["eventlog"]["level"], "INFO");
  EXPECT_FALSE(generated["categories"]["eventlog"]["inherit"].asBool());
  EXPECT_EQ(generated["handlers"]["fatal_event"]["type"], "fatal_event");
  EXPECT_EQ(generated["handlers"]["event"]["type"], "event");
  EXPECT_EQ(generated["handlers"]["event"]["options"]["async"], "true");
  EXPECT_EQ(generated["handlers"]["event"]["options"]["path"], "custom-important-events.log");
  EXPECT_EQ(generated["handlers"]["event"]["options"]["rotate"], "false");
}

TEST(TestImportantEvent, StorageConfigPlacesImplicitEventLogNextToNormalLog) {
  StorageServer::CommonConfig config;
  auto normalHandler = logging::LogConfig::makeNormalHandlerConfig();
  normalHandler.set_file_path("/var/log/hf3fs/storage_main_42.log");
  config.log().set_handlers({normalHandler,
                             logging::LogConfig::makeErrHandlerConfig(),
                             logging::LogConfig::makeFatalHandlerConfig(),
                             logging::LogConfig::makeEventHandlerConfig()});

  auto generated = folly::parseJson(logging::generateLogConfig(config.log(), "Storage"));
  EXPECT_EQ(generated["handlers"]["event"]["options"]["path"], "/var/log/hf3fs/storage_main_42.event.log");
}

}  // namespace
}  // namespace hf3fs::storage
