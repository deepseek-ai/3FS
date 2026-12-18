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

#pragma once

#include <folly/logging/StandardLogHandlerFactory.h>
#include <optional>

namespace hf3fs::logging {
class FileWriterFactory : public folly::StandardLogHandlerFactory::WriterFactory {
 public:
  bool processOption(folly::StringPiece name, folly::StringPiece value) override;

  std::shared_ptr<folly::LogWriter> createWriter() override;

 private:
  std::string path_;
  bool async_{true};
  bool rotate_{false};
  size_t maxBufferSize_{0};
  size_t maxFileSize_{0};
  size_t maxFiles_{0};
  std::optional<bool> rotateOnOpen_;
};

}  // namespace hf3fs::logging
