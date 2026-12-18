/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 *
 * Portions adapted from Meta Folly. Modified by DeepSeek for 3FS.
 */

#include <fmt/chrono.h>
#include <folly/Benchmark.h>
#include <folly/Conv.h>
#include <folly/Format.h>
#include <folly/Range.h>
#include <folly/init/Init.h>
#include <folly/logging/AsyncLogWriter.h>
#include <folly/logging/CustomLogFormatter.h>
#include <folly/logging/FileHandlerFactory.h>
#include <folly/logging/FileWriterFactory.h>
#include <folly/logging/Init.h>
#include <folly/logging/LogFormatter.h>
#include <folly/logging/LogLevel.h>
#include <folly/logging/LogMessage.h>
#include <folly/logging/LogWriter.h>
#include <folly/logging/Logger.h>
#include <folly/logging/LoggerDB.h>
#include <folly/logging/StandardLogHandler.h>
#include <folly/logging/StandardLogHandlerFactory.h>
#include <folly/portability/Time.h>
#include <iostream>
#include <thread>
#include <vector>

#include "common/logging/LogFormatter.h"
#include "common/utils/String.h"

namespace {
using namespace hf3fs;
using folly::AsyncLogWriter;
using folly::LogCategory;
using folly::LogFormatter;
using folly::LogLevel;
using folly::LogMessage;
using folly::LogWriter;
using folly::StringPiece;

std::string_view getLevelName(LogLevel level) {
  if (level < LogLevel::INFO) {
    return "DEBUG";
  } else if (level < LogLevel::WARN) {
    return "INFO";
  } else if (level < LogLevel::ERR) {
    return "WARNING";
  } else if (level < LogLevel::CRITICAL) {
    return "ERROR";
  } else if (level < LogLevel::DFATAL) {
    return "CRITICAL";
  }
  return "FATAL";
}
}  // namespace

class MyFormatter : public folly::LogFormatter {
 public:
  std::string formatMessage(const LogMessage &message, const LogCategory * /*handlerCategory*/) override {
    // Get the local time info
    auto timeSinceEpoch = message.getTimestamp().time_since_epoch();
    auto epochSeconds = std::chrono::duration_cast<std::chrono::seconds>(timeSinceEpoch);
    std::chrono::microseconds usecs =
        std::chrono::duration_cast<std::chrono::microseconds>(timeSinceEpoch) - epochSeconds;

    auto basename = message.getFileBaseName();
    auto header = fmt::format("[{}.{:06d} {} {}:{} {}] ",
                              message.getTimestamp(),
                              usecs.count(),
                              message.getThreadID(),
                              basename,
                              message.getLineNumber(),
                              getLevelName(message.getLevel()));

    // TODO: Support including thread names and thread context info.

    // The fixed portion of the header takes up 31 bytes.
    //
    // The variable portions that we can't account for here include the line
    // number and the thread ID (just in case it is larger than 6 digits long).
    // Here we guess that 40 bytes will be long enough to include room for this.
    //
    // If this still isn't long enough the string will grow as necessary, so the
    // code will still be correct, but just slightly less efficient than if we
    // had allocated a large enough buffer the first time around.
    size_t headerLengthGuess = 40 + basename.size();

    // Format the data into a buffer.
    std::string buffer;
    StringPiece msgData{message.getMessage()};
    if (message.containsNewlines()) {
      // If there are multiple lines in the log message, add a header
      // before each one.

      buffer.reserve(((header.size() + 1) * message.getNumNewlines()) + msgData.size());

      size_t idx = 0;
      while (true) {
        auto end = msgData.find('\n', idx);
        if (end == StringPiece::npos) {
          end = msgData.size();
        }

        buffer.append(header);
        auto line = msgData.subpiece(idx, end - idx);
        buffer.append(line.data(), line.size());
        buffer.push_back('\n');

        if (end == msgData.size()) {
          break;
        }
        idx = end + 1;
      }
    } else {
      buffer.reserve(headerLengthGuess + msgData.size());
      buffer.append(header);
      buffer.append(msgData.data(), msgData.size());
      buffer.push_back('\n');
    }

    return buffer;
  }
};

class MyFormatterFactory : public folly::StandardLogHandlerFactory::FormatterFactory {
 public:
  bool processOption(StringPiece /* name */, StringPiece /* value */) override { return false; }
  std::shared_ptr<LogFormatter> createFormatter(const std::shared_ptr<LogWriter> & /* logWriter */) override {
    return std::make_shared<MyFormatter>();
  }
};

class MyDummyLogWriter : public LogWriter {
 public:
  void writeMessage(StringPiece, uint32_t) override {}
  void flush() override {}
  bool ttyOutput() const override { return false; }
};

class MyDummyAsyncLogWriter : public AsyncLogWriter {
 public:
  bool ttyOutput() const override { return false; }
  void performIO(const std::vector<std::string> &, size_t) override {}
  ~MyDummyAsyncLogWriter() { cleanup(); }
};

class MyFileWriterFactory : public folly::StandardLogHandlerFactory::WriterFactory {
 public:
  bool processOption(StringPiece name, StringPiece value) override {
    if (name == "path") {
      path_ = value.str();
      return true;
    }
    if (name == "dummy") {
      dummyType_ = value;
      return true;
    }
    if (name == "max_buffer_size") {
      maxBufferSize = folly::to<size_t>(value);
      // do not eat this option
    }

    return fileWriterFactory_.processOption(name, value);
  }

  std::shared_ptr<LogWriter> createWriter() override {
    // Get the output file to use
    if (path_.empty()) {
      throw std::invalid_argument("no path specified for file handler");
    }
    if (dummyType_ == "sync") {
      return std::make_shared<MyDummyLogWriter>();
    } else if (dummyType_ == "async") {
      auto writer = std::make_shared<MyDummyAsyncLogWriter>();
      if (maxBufferSize != 0) {
        writer->setMaxBufferSize(maxBufferSize);
      }
      return writer;
    } else {
      return fileWriterFactory_.createWriter(folly::File{path_, O_WRONLY | O_APPEND | O_CREAT});
    }
  }

  std::string dummyType_;
  std::string path_;
  size_t maxBufferSize = 0;
  folly::FileWriterFactory fileWriterFactory_;
};

class MyFileHandlerFactory : public folly::LogHandlerFactory {
 public:
  folly::StringPiece getType() const override { return "myfile"; }

  std::shared_ptr<folly::LogHandler> createHandler(const Options &options) override {
    MyFileWriterFactory writerFactory;
    std::unique_ptr<folly::StandardLogHandlerFactory::FormatterFactory> formatterFactory;
    auto *formatterType = folly::get_ptr(options, "formatter");
    if (!formatterType || *formatterType == "default") {
      formatterFactory = std::make_unique<MyFormatterFactory>();
    } else if (*formatterType == "optimized") {
      formatterFactory = std::make_unique<logging::LogFormatterFactory>();
    } else {
      throw std::invalid_argument(fmt::format("unknown log formatter type \"{}\"", *formatterType));
    }

    return folly::StandardLogHandlerFactory::createHandler(getType(), &writerFactory, formatterFactory.get(), options);
  }
};

void RunLogging(unsigned iters, unsigned threadCount, String formatterType, String writerType [[maybe_unused]]) {
  static constexpr auto base = "DBG:x; x=myfile:path=logging.info.log,{}formatter={},async={}";
  String dummyType;
  String async;
  if (writerType == "dummy") {
    dummyType = "dummy=sync,";
    async = "false";
  } else if (writerType == "dummyAsync") {
    dummyType = "dummy=async,";
    async = "true";
  } else if (writerType == "sync") {
    async = "false";
  } else {
    async = "true";
  }
  auto config = fmt::format(base, dummyType, formatterType, async);
  folly::initLoggingOrDie(config);
  folly::Logger fooLogger("foo");

  auto key = "key";
  auto value = "value";

  iters /= threadCount;

#define DO_LOG(LEVEL) FB_LOGF(fooLogger, LEVEL, "{}:{}", key, value)

  std::vector<std::thread> threads;
  for (unsigned i = 0; i < threadCount; ++i) {
    threads.emplace_back([&fooLogger, &key, &value, iters] {
      for (unsigned j = 0; j < iters; ++j) {
        DO_LOG(DBG);
        DO_LOG(INFO);
        DO_LOG(WARN);
        DO_LOG(ERR);
        DO_LOG(CRITICAL);
      }
    });
  }

#undef DO_LOG

  for (auto &t : threads) {
    t.join();
  }
}

BENCHMARK_NAMED_PARAM(RunLogging, DefaultSync, 1, "default", "sync")
BENCHMARK_RELATIVE_NAMED_PARAM(RunLogging, OptimizedSync, 1, "optimized", "sync")
BENCHMARK_NAMED_PARAM(RunLogging, DefaultSync_8, 8, "default", "sync")
BENCHMARK_RELATIVE_NAMED_PARAM(RunLogging, OptimizedSync_8, 8, "optimized", "sync")
BENCHMARK_NAMED_PARAM(RunLogging, DefaultDummySync, 1, "default", "dummy")
BENCHMARK_RELATIVE_NAMED_PARAM(RunLogging, OptimizedDummySync, 1, "optimized", "dummy")
BENCHMARK_NAMED_PARAM(RunLogging, DefaultDummySync_8, 8, "default", "dummy")
BENCHMARK_RELATIVE_NAMED_PARAM(RunLogging, OptimizedDummySync_8, 8, "optimized", "dummy")

BENCHMARK_NAMED_PARAM(RunLogging, DefaultAsync, 1, "default", "async")
BENCHMARK_RELATIVE_NAMED_PARAM(RunLogging, OptimizedAsync, 1, "optimized", "async")
BENCHMARK_NAMED_PARAM(RunLogging, DefaultAsync_8, 8, "default", "async")
BENCHMARK_RELATIVE_NAMED_PARAM(RunLogging, OptimizedAsync_8, 8, "optimized", "async")
BENCHMARK_NAMED_PARAM(RunLogging, DefaultDummyAsync, 1, "default", "dummyAsync")
BENCHMARK_RELATIVE_NAMED_PARAM(RunLogging, OptimizedDummyAsync, 1, "optimized", "dummyAsync")
BENCHMARK_NAMED_PARAM(RunLogging, DefaultDummyAsync_8, 8, "default", "dummyAsync")
BENCHMARK_RELATIVE_NAMED_PARAM(RunLogging, OptimizedDummyAsync_8, 8, "optimized", "dummyAsync")

int main(int argc [[maybe_unused]], char **argv [[maybe_unused]]) {
  folly::init(&argc, &argv, true);
  folly::LoggerDB::get().registerHandlerFactory(std::make_unique<MyFileHandlerFactory>());
  folly::runBenchmarks();
  return 0;
}
