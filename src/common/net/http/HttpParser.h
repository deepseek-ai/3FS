#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>

#include "common/serde/Serde.h"

namespace hf3fs::net::http {

// JSON envelope for framework-level error responses (401, 404, 405, 500, 503).
// Business-level errors are returned as part of the Result<T> JSON envelope.
// Serialized via serde::toJsonString() so all strings are properly escaped.
struct HttpErrorBody {
  SERDE_STRUCT_FIELD(error, std::string{});
};

// A parsed HTTP request.
struct HttpRequest {
  std::string method;
  std::string path;  // e.g. "/ServiceName/MethodName"
  size_t contentLength = 0;
  std::string body;           // JSON body
  bool keepAlive = true;      // HTTP/1.1 defaults to keep-alive
  std::string authorization;  // Value of the Authorization header (e.g. "Bearer <token>")
};

// Parse result from HttpParser::feed().
enum class ParseResult {
  kNeedMore,  // Incomplete, need more data.
  kComplete,  // A full request has been parsed.
  kError,     // Parse error (malformed request).
};

// A minimal HTTP/1.1 request parser.
// Supports Content-Length framing; Transfer-Encoding is rejected. The processor
// checks authentication before rejecting methods other than POST.
// Usage:
//   HttpParser parser;
//   while (has_data) {
//     auto result = parser.feed(data, len);
//     if (result == ParseResult::kComplete) {
//       handle(parser.request());
//       parser.reset();
//     }
//   }
class HttpParser {
 public:
  // Includes the request line and the terminating empty header line.
  static constexpr size_t kMaxHeaderSize = 64 * 1024;

  // Append only newly received bytes and attempt to parse. A zero-length feed
  // attempts to parse any buffered bytes without appending data.
  ParseResult feed(const uint8_t *data, size_t len);

  // The parsed request (valid only after kComplete).
  const HttpRequest &request() const { return request_; }

  // Number of bytes consumed by the last completed parse.
  size_t consumed() const { return consumed_; }

  // Static description of the parse failure, without request data.
  std::string_view errorReason() const { return errorReason_; }

  // Reset for the next request, preserving bytes after the completed request.
  // After a parse error, discard all buffered input instead.
  void reset();

 private:
  enum class State { kRequestLine, kHeaders, kBody, kError };
  State state_ = State::kRequestLine;
  HttpRequest request_;
  std::string buffer_;       // Accumulated unparsed data.
  size_t consumed_ = 0;      // Total bytes consumed for the current request.
  size_t headerEndPos_ = 0;  // Position where headers end in buffer_.
  std::string_view errorReason_;

  bool parseRequestLine();
  bool parseHeaders();
  bool fail(std::string_view reason);
};

// Utility to build an HTTP/1.1 response.
struct HttpResponse {
  static std::string make(int statusCode, std::string_view statusText, std::string_view body, bool keepAlive = true);
};

}  // namespace hf3fs::net::http
