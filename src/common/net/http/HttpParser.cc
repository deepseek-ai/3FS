#include "common/net/http/HttpParser.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstring>
#include <fmt/format.h>

#include "common/net/MessageHeader.h"

namespace hf3fs::net::http {
namespace {

bool isToken(std::string_view value) {
  return !value.empty() && std::all_of(value.begin(), value.end(), [](unsigned char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
           std::string_view("!#$%&'*+-.^_`|~").find(c) != std::string_view::npos;
  });
}

bool equalsIgnoreCase(std::string_view value, std::string_view expected) {
  return value.size() == expected.size() &&
         std::equal(value.begin(), value.end(), expected.begin(), [](unsigned char a, unsigned char b) {
           return std::tolower(a) == std::tolower(b);
         });
}

}  // namespace

ParseResult HttpParser::feed(const uint8_t *data, size_t len) {
  if (state_ == State::kError) {
    return ParseResult::kError;
  }
  while (state_ != State::kBody) {
    if (state_ == State::kRequestLine) {
      parseRequestLine();
    }
    if (state_ == State::kHeaders) {
      parseHeaders();
    }
    if (state_ == State::kError) {
      return ParseResult::kError;
    }
    if (state_ == State::kBody) {
      break;
    }
    if (len == 0) {
      return ParseResult::kNeedMore;
    }

    // Validate the headers before buffering a potentially large body. The
    // parsers reject an unterminated header at the limit before this subtraction.
    size_t appendSize = std::min(len, kMaxHeaderSize - buffer_.size());
    buffer_.append(reinterpret_cast<const char *>(data), appendSize);
    data += appendSize;
    len -= appendSize;
  }

  size_t availableBody = buffer_.size() - headerEndPos_;
  size_t bodyBytesNeeded = request_.contentLength > availableBody ? request_.contentLength - availableBody : 0;
  size_t appendSize = std::min(len, bodyBytesNeeded);
  if (appendSize > 0) {
    buffer_.append(reinterpret_cast<const char *>(data), appendSize);
    data += appendSize;
    len -= appendSize;
  }
  if (appendSize < bodyBytesNeeded) {
    return ParseResult::kNeedMore;
  }

  consumed_ = headerEndPos_ + request_.contentLength;
  request_.body = buffer_.substr(headerEndPos_, request_.contentLength);
  // Preserve pipelined bytes from the same receive. They belong to subsequent
  // requests, so their size must not count against this request's limits.
  if (len > 0) {
    buffer_.append(reinterpret_cast<const char *>(data), len);
  }
  return ParseResult::kComplete;
}

bool HttpParser::parseRequestLine() {
  auto pos = buffer_.find("\r\n");
  if (pos == std::string::npos) {
    if (buffer_.size() >= kMaxHeaderSize) {
      return fail("HTTP headers too large");
    }
    return false;
  }
  if (pos > kMaxHeaderSize - 2) {
    return fail("HTTP headers too large");
  }

  std::string_view line(buffer_.data(), pos);

  // Expect: "METHOD /path HTTP/x.x". Unsupported methods still reach the
  // processor, which returns HTTP 405 after checking authentication.
  auto methodEnd = line.find(' ');
  if (methodEnd == std::string_view::npos || methodEnd == 0) {
    return fail("malformed request line");
  }
  auto pathEnd = line.find(' ', methodEnd + 1);
  if (pathEnd == std::string_view::npos || pathEnd == methodEnd + 1) {
    return fail("malformed request line");
  }
  auto version = line.substr(pathEnd + 1);
  if (version.size() != 8 || version.substr(0, 5) != "HTTP/" || version[5] < '0' || version[5] > '9' ||
      version[6] != '.' || version[7] < '0' || version[7] > '9') {
    return fail("malformed request line");
  }
  auto method = line.substr(0, methodEnd);
  if (!isToken(method)) {
    return fail("malformed request line");
  }
  auto path = line.substr(methodEnd + 1, pathEnd - methodEnd - 1);
  if (std::any_of(path.begin(), path.end(), [](unsigned char c) { return c <= ' ' || c == 0x7f; })) {
    return fail("malformed request line");
  }
  request_.method = std::string(method);
  request_.path = std::string(path);
  state_ = State::kHeaders;
  return true;
}

bool HttpParser::parseHeaders() {
  // Look for the end of headers: "\r\n\r\n"
  auto pos = buffer_.find("\r\n\r\n");
  if (pos == std::string::npos) {
    if (buffer_.size() >= kMaxHeaderSize) {
      return fail("HTTP headers too large");
    }
    return false;
  }
  if (pos > kMaxHeaderSize - 4) {
    return fail("HTTP headers too large");
  }
  headerEndPos_ = pos + 4;  // Points to start of body.

  // Parse headers between end of request line and the empty line.
  auto firstLineEnd = buffer_.find("\r\n");
  if (firstLineEnd == std::string::npos || firstLineEnd >= pos) {
    state_ = State::kBody;
    return true;
  }

  size_t offset = firstLineEnd + 2;
  request_.contentLength = 0;
  request_.keepAlive = true;  // HTTP/1.1 default.
  bool hasContentLength = false;

  while (offset < pos) {
    auto lineEnd = buffer_.find("\r\n", offset);
    if (lineEnd == std::string::npos || lineEnd > pos) {
      break;
    }

    std::string_view headerLine(buffer_.data() + offset, lineEnd - offset);
    auto colonPos = headerLine.find(':');
    if (colonPos == std::string_view::npos || !isToken(headerLine.substr(0, colonPos))) {
      return fail("malformed HTTP header");
    }
    auto name = headerLine.substr(0, colonPos);
    auto value = headerLine.substr(colonPos + 1);
    if (std::any_of(value.begin(), value.end(), [](unsigned char c) { return (c < ' ' && c != '\t') || c == 0x7f; })) {
      return fail("malformed HTTP header");
    }
    // HTTP field values permit optional spaces and tabs around the value.
    while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) {
      value.remove_prefix(1);
    }
    while (!value.empty() && (value.back() == ' ' || value.back() == '\t')) {
      value.remove_suffix(1);
    }

    if (equalsIgnoreCase(name, "content-length")) {
      if (hasContentLength) {
        return fail("duplicate Content-Length");
      }
      hasContentLength = true;
      auto result = std::from_chars(value.data(), value.data() + value.size(), request_.contentLength);
      if (result.ec != std::errc{} || result.ptr != value.data() + value.size()) {
        return fail("invalid Content-Length");
      }
      // Match the binary protocol's request bound without overflowing addition.
      if (request_.contentLength >= kMessageMaxSize - headerEndPos_) {
        return fail("HTTP request too large");
      }
    } else if (equalsIgnoreCase(name, "transfer-encoding")) {
      return fail("unsupported Transfer-Encoding");
    } else if (equalsIgnoreCase(name, "connection")) {
      if (equalsIgnoreCase(value, "close")) {
        request_.keepAlive = false;
      }
    } else if (equalsIgnoreCase(name, "authorization")) {
      request_.authorization = std::string(value);
    }

    offset = lineEnd + 2;
  }

  state_ = State::kBody;
  return true;
}

bool HttpParser::fail(std::string_view reason) {
  state_ = State::kError;
  errorReason_ = reason;
  std::string{}.swap(buffer_);
  request_ = HttpRequest{};
  return false;
}

void HttpParser::reset() {
  // Keep any data beyond what was consumed.
  std::string remaining;
  if (state_ != State::kError && consumed_ < buffer_.size()) {
    remaining = buffer_.substr(consumed_);
  }
  // Release large request buffers even when no pipelined bytes remain.
  buffer_.swap(remaining);
  state_ = State::kRequestLine;
  request_ = HttpRequest{};
  consumed_ = 0;
  headerEndPos_ = 0;
  errorReason_ = {};
}

std::string HttpResponse::make(int statusCode, std::string_view statusText, std::string_view body, bool keepAlive) {
  return fmt::format(
      "HTTP/1.1 {} {}\r\n"
      "Content-Type: application/json\r\n"
      "Content-Length: {}\r\n"
      "Connection: {}\r\n"
      "\r\n"
      "{}",
      statusCode,
      statusText,
      body.size(),
      keepAlive ? "keep-alive" : "close",
      body);
}

}  // namespace hf3fs::net::http
