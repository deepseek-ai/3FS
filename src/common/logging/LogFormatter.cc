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

#include "common/logging/LogFormatter.h"

#include <fmt/chrono.h>
#include <fmt/core.h>
#include <folly/Indestructible.h>
#include <folly/logging/LogMessage.h>
#include <folly/system/ThreadId.h>
#include <folly/system/ThreadName.h>
#include <optional>
#include <pthread.h>

namespace hf3fs::logging {
namespace {
struct FormatterThreadCache {
  std::chrono::seconds seconds{};
  std::string dateTime;
  uint64_t threadId = 0;
  std::string threadIdString;
  folly::Optional<std::string> threadName;
  uint64_t osThreadId = folly::getOSThreadID();
};

// Avoid folly::SingletonThreadLocal here: some older libstdc++ builds (e.g.
// those targeting old glibc) lack __cxa_thread_atexit_impl and emulate C++
// thread_local destruction via a lazily created pthread_key. On thread exit
// (e.g. when a client thread closes), folly::StaticMetaBase::onThreadExit can destroy its
// ThreadLocal array before SingletonThreadLocal::LocalLifetime::~LocalLifetime()
// runs getWrapper(), causing SIGSEGV (-11). Using trivial POD TLS pointers plus
// our own pthread_key avoids __cxa_thread_atexit completely while preserving
// safe logging during thread/process teardown.
thread_local FormatterThreadCache *gCachedFormatterTls = nullptr;
thread_local bool gFormatterTlsDestroyed = false;

void destroyFormatterThreadCache(void *ptr) {
  gCachedFormatterTls = nullptr;
  gFormatterTlsDestroyed = true;
  delete static_cast<FormatterThreadCache *>(ptr);
}

struct FormatterTlsKey {
  pthread_key_t key{};
  bool valid = false;
};

const FormatterTlsKey &formatterThreadCacheKey() {
  static const FormatterTlsKey tlsKey = [] {
    FormatterTlsKey result;
    result.valid = (::pthread_key_create(&result.key, &destroyFormatterThreadCache) == 0);
    return result;
  }();
  return tlsKey;
}

FormatterThreadCache &getOrCreateFormatterThreadCache(std::optional<FormatterThreadCache> *fallbackCache) {
  if (gCachedFormatterTls != nullptr) {
    return *gCachedFormatterTls;
  }
  if (gFormatterTlsDestroyed) {
    return fallbackCache->emplace();
  }
  const FormatterTlsKey &tlsKey = formatterThreadCacheKey();
  if (!tlsKey.valid) {
    return fallbackCache->emplace();
  }
  auto *cache = new FormatterThreadCache();
  if (::pthread_setspecific(tlsKey.key, cache) != 0) {
    delete cache;
    return fallbackCache->emplace();
  }
  gCachedFormatterTls = cache;
  return *cache;
}

std::string_view getLevelName(folly::LogLevel level) {
  if (level < folly::LogLevel::INFO) {
    return "DEBUG";
  } else if (level < folly::LogLevel::WARN) {
    return "INFO";
  } else if (level < folly::LogLevel::ERR) {
    return "WARNING";
  } else if (level < folly::LogLevel::CRITICAL) {
    return "ERROR";
  } else if (level < folly::LogLevel::DFATAL) {
    return "CRITICAL";
  }
  return "FATAL";
}
}  // namespace

std::string LogFormatter::formatMessage(const folly::LogMessage &message,
                                        const folly::LogCategory * /*handlerCategory*/) {
  // Static destructors may log after pthread_key TLS destructors have run;
  // lazily construct a stack cache only on that cold teardown path.
  std::optional<FormatterThreadCache> fallbackCache;
  auto &[cachedSeconds, cachedDateTimeStr, cachedThreadId, cachedThreadIdStr, currentThreadName, currentOsThreadId] =
      getOrCreateFormatterThreadCache(&fallbackCache);

  // localtime takes glibc's process-wide timezone lock, so call it only when the
  // second changes rather than on every message.
  auto toLocalTime = [&] { return fmt::localtime(std::chrono::system_clock::to_time_t(message.getTimestamp())); };

  // NOTE: assume nobody will change the time zone in runtime
  static const folly::Indestructible<std::string> timeZoneStr(fmt::format("{:%Ez}", toLocalTime()));

  // Get the local time info
  auto timeSinceEpoch = message.getTimestamp().time_since_epoch();
  auto epochSeconds = std::chrono::duration_cast<std::chrono::seconds>(timeSinceEpoch);
  auto nsecs = std::chrono::duration_cast<std::chrono::nanoseconds>(timeSinceEpoch) - epochSeconds;

  if (cachedSeconds != epochSeconds) {
    cachedSeconds = epochSeconds;
    cachedDateTimeStr = fmt::format("{:%FT%H:%M:%S}", toLocalTime());
  }

  std::string_view threadName;
  {
    if (!currentThreadName) {
      currentThreadName = folly::getCurrentThreadName();
    }

    auto tid = message.getThreadID();
    if (tid == currentOsThreadId && currentThreadName) {
      threadName = *currentThreadName;
    }

    if (tid != cachedThreadId) {
      cachedThreadId = tid;
      cachedThreadIdStr = fmt::format("{:5d}", tid);
    }
  }

  auto basename = message.getFileBaseName();
  auto header = fmt::format("[{}.{:09d}{} {}:{} {}:{} {}] ",
                            cachedDateTimeStr,
                            nsecs.count(),
                            *timeZoneStr,
                            threadName,
                            cachedThreadIdStr,
                            basename,
                            message.getLineNumber(),
                            getLevelName(message.getLevel()));

  // Format the data into a buffer.
  std::string buffer;
  folly::StringPiece msgData{message.getMessage()};
  if (message.containsNewlines()) {
    // If there are multiple lines in the log message, add a header
    // before each one.

    buffer.reserve(((header.size() + 1) * message.getNumNewlines()) + msgData.size());

    size_t idx = 0;
    while (true) {
      auto end = msgData.find('\n', idx);
      if (end == folly::StringPiece::npos) {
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
    buffer.reserve(header.size() + msgData.size());
    buffer.append(header);
    buffer.append(msgData.data(), msgData.size());
    buffer.push_back('\n');
  }

  return buffer;
}

std::string EventLogFormatter::formatMessage(const folly::LogMessage &message, const folly::LogCategory *) {
  return fmt::format("{}\n", message.getMessage());
}

}  // namespace hf3fs::logging
