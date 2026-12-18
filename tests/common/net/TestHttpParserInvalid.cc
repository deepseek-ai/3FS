#include <gtest/gtest.h>
#include <limits>
#include <string>
#include <string_view>

#include "common/net/MessageHeader.h"
#include "common/net/http/HttpParser.h"

namespace hf3fs::net::test {
namespace {

http::ParseResult feed(http::HttpParser &parser, std::string_view data) {
  return parser.feed(reinterpret_cast<const uint8_t *>(data.data()), data.size());
}

TEST(TestHttpParserInvalid, MalformedCompletedRequestLine) {
  for (const auto line : {"",
                          "POST",
                          "POST /path",
                          "POST  HTTP/1.1",
                          " /path HTTP/1.1",
                          "POST /path NOT-HTTP",
                          "POST /path HTTP/1.x",
                          "POST /path HTTP/1.1 extra",
                          "PO\tST /path HTTP/1.1",
                          "POST /pa\tth HTTP/1.1"}) {
    SCOPED_TRACE(line);
    http::HttpParser parser;
    EXPECT_EQ(feed(parser, std::string(line) + "\r\n"), http::ParseResult::kError);
    EXPECT_EQ(parser.errorReason(), "malformed request line");
  }
}

TEST(TestHttpParserInvalid, InvalidContentLength) {
  for (const auto value : {"", " ", "-1", "+1", "abc", "2abc", "2 3", "1.5", "18446744073709551616"}) {
    SCOPED_TRACE(value);
    http::HttpParser parser;
    auto raw = std::string("POST /path HTTP/1.1\r\nContent-Length: ") + value + "\r\n\r\n{}";
    EXPECT_EQ(feed(parser, raw), http::ParseResult::kError);
    EXPECT_EQ(parser.errorReason(), "invalid Content-Length");
  }
}

TEST(TestHttpParserInvalid, ContentLengthAllowsOptionalWhitespace) {
  http::HttpParser parser;
  EXPECT_EQ(feed(parser, "POST /path HTTP/1.1\r\ncontent-length:\t 2 \t\r\n\r\n{}"), http::ParseResult::kComplete);
  EXPECT_EQ(parser.request().contentLength, 2u);
  EXPECT_EQ(parser.request().body, "{}");
  EXPECT_TRUE(parser.errorReason().empty());
}

TEST(TestHttpParserInvalid, IncompleteRequestWaitsForMoreData) {
  http::HttpParser parser;
  EXPECT_EQ(feed(parser, "POST /path HTTP/1."), http::ParseResult::kNeedMore);
  EXPECT_EQ(feed(parser, "1\r\nContent-Length:"), http::ParseResult::kNeedMore);
  EXPECT_EQ(feed(parser, " 2\r\n\r\n{"), http::ParseResult::kNeedMore);
  EXPECT_TRUE(parser.errorReason().empty());
  EXPECT_EQ(feed(parser, "}"), http::ParseResult::kComplete);
  EXPECT_EQ(parser.request().body, "{}");
}

TEST(TestHttpParserInvalid, InvalidContentLengthInSeparateFeeds) {
  http::HttpParser parser;
  EXPECT_EQ(feed(parser, "POST /path HTTP/1.1\r\nContent-Length: 2"), http::ParseResult::kNeedMore);
  EXPECT_EQ(feed(parser, "x\r\n\r\n{}"), http::ParseResult::kError);
  EXPECT_EQ(parser.errorReason(), "invalid Content-Length");
}

TEST(TestHttpParserInvalid, ErrorPersistsUntilReset) {
  http::HttpParser parser;
  EXPECT_EQ(feed(parser, "POST\r\n"), http::ParseResult::kError);
  EXPECT_EQ(feed(parser, "POST /path HTTP/1.1\r\n\r\n"), http::ParseResult::kError);
  EXPECT_EQ(parser.errorReason(), "malformed request line");

  parser.reset();
  EXPECT_TRUE(parser.errorReason().empty());
  EXPECT_EQ(feed(parser, "POST /path HTTP/1.1\r\nContent-Length: 2\r\n\r\n{}"), http::ParseResult::kComplete);
  EXPECT_EQ(parser.request().path, "/path");
  EXPECT_EQ(parser.request().body, "{}");
}

TEST(TestHttpParserInvalid, UnsupportedMethodReachesProcessor) {
  for (const auto method : {"GET", "HEAD", "DELETE", "OPTIONS", "CUSTOM-METHOD"}) {
    SCOPED_TRACE(method);
    http::HttpParser parser;
    auto raw = std::string(method) + " / HTTP/1.1\r\n\r\n";
    EXPECT_EQ(feed(parser, raw), http::ParseResult::kComplete);
    EXPECT_EQ(parser.request().method, method);
    EXPECT_EQ(parser.request().path, "/");
    EXPECT_TRUE(parser.errorReason().empty());
  }
}

TEST(TestHttpParserInvalid, DuplicateContentLength) {
  for (const auto secondValue : {"2", "3", "0"}) {
    for (const auto fragmented : {false, true}) {
      SCOPED_TRACE(secondValue);
      SCOPED_TRACE(fragmented);
      http::HttpParser parser;
      const std::string first = "POST /path HTTP/1.1\r\nContent-Length: 2\r\n";
      const std::string second = std::string("cOnTeNt-LeNgTh: ") + secondValue + "\r\n\r\n{}";
      if (fragmented) {
        ASSERT_EQ(feed(parser, first), http::ParseResult::kNeedMore);
      }
      EXPECT_EQ(feed(parser, fragmented ? second : first + second), http::ParseResult::kError);
      EXPECT_EQ(parser.errorReason(), "duplicate Content-Length");
    }
  }
}

TEST(TestHttpParserInvalid, TransferEncodingIsUnsupported) {
  for (const auto value : {"chunked", "identity", "gzip, chunked", ""}) {
    for (const auto hasContentLength : {false, true}) {
      SCOPED_TRACE(value);
      SCOPED_TRACE(hasContentLength);
      http::HttpParser parser;
      std::string raw = "POST /path HTTP/1.1\r\n";
      if (hasContentLength) {
        raw += "Content-Length: 2\r\n";
      }
      raw += std::string("tRaNsFeR-EnCoDiNg: ") + value + "\r\n";
      ASSERT_EQ(feed(parser, raw), http::ParseResult::kNeedMore);
      EXPECT_EQ(feed(parser, "\r\n0\r\n\r\n"), http::ParseResult::kError);
      EXPECT_EQ(parser.errorReason(), "unsupported Transfer-Encoding");
    }
  }
}

TEST(TestHttpParserInvalid, MalformedHeaders) {
  for (const auto header : {"Content-Length : 2",
                            "Transfer-Encoding\t: chunked",
                            " Content-Length: 2",
                            "Content-Length",
                            ": value",
                            "X-Test: invalid\rvalue",
                            "X-Test: invalid\nvalue"}) {
    SCOPED_TRACE(header);
    http::HttpParser parser;
    EXPECT_EQ(feed(parser, std::string("POST /path HTTP/1.1\r\n") + header + "\r\n\r\n"), http::ParseResult::kError);
    EXPECT_EQ(parser.errorReason(), "malformed HTTP header");
  }
}

TEST(TestHttpParserInvalid, ValidHeaderWhitespaceAndObsText) {
  http::HttpParser parser;
  EXPECT_EQ(feed(parser, "POST /path HTTP/1.1\r\nX-Test: \t\xff\t value \t\r\nConnection: \tClOsE \t\r\n\r\n"),
            http::ParseResult::kComplete);
  EXPECT_FALSE(parser.request().keepAlive);
}

TEST(TestHttpParserInvalid, UnterminatedRequestLineLimit) {
  http::HttpParser parser;
  EXPECT_EQ(feed(parser, std::string(http::HttpParser::kMaxHeaderSize - 1, 'P')), http::ParseResult::kNeedMore);
  EXPECT_EQ(feed(parser, "P"), http::ParseResult::kError);
  EXPECT_EQ(parser.errorReason(), "HTTP headers too large");
}

TEST(TestHttpParserInvalid, HeaderSizeBoundary) {
  const std::string prefix = "POST /path HTTP/1.1\r\nContent-Length: 2\r\nX-Padding: ";
  const std::string suffix = "\r\n\r\n";
  for (const auto extra : {size_t{0}, size_t{1}}) {
    const std::string raw =
        prefix + std::string(http::HttpParser::kMaxHeaderSize + extra - prefix.size() - suffix.size(), 'a') + suffix;
    for (const auto fragmented : {false, true}) {
      SCOPED_TRACE(extra);
      SCOPED_TRACE(fragmented);
      http::HttpParser parser;
      if (fragmented) {
        ASSERT_EQ(feed(parser, std::string_view(raw).substr(0, raw.size() - 2)), http::ParseResult::kNeedMore);
      }
      auto result = feed(parser, (fragmented ? raw.substr(raw.size() - 2) : raw) + "{}");
      if (extra == 0) {
        ASSERT_EQ(result, http::ParseResult::kComplete);
        EXPECT_EQ(parser.request().body, "{}");
      } else {
        EXPECT_EQ(result, http::ParseResult::kError);
        EXPECT_EQ(parser.errorReason(), "HTTP headers too large");
      }
    }
  }
}

TEST(TestHttpParserInvalid, ContentLengthRequestSizeBoundary) {
  const auto makeHeaders = [](size_t contentLength) {
    return "POST /path HTTP/1.1\r\nContent-Length: " + std::to_string(contentLength) + "\r\n\r\n";
  };
  const size_t maxBodyLength = kMessageMaxSize - makeHeaders(kMessageMaxSize).size() - 1;
  const std::string accepted = makeHeaders(maxBodyLength);
  ASSERT_EQ(accepted.size() + maxBodyLength, kMessageMaxSize - 1);
  http::HttpParser parser;
  EXPECT_EQ(feed(parser, accepted), http::ParseResult::kNeedMore);
  EXPECT_TRUE(parser.errorReason().empty());

  for (const auto contentLength : {maxBodyLength + 1, kMessageMaxSize, std::numeric_limits<size_t>::max()}) {
    for (const auto fragmented : {false, true}) {
      SCOPED_TRACE(contentLength);
      SCOPED_TRACE(fragmented);
      http::HttpParser rejected;
      const std::string headers = makeHeaders(contentLength);
      if (fragmented) {
        ASSERT_EQ(feed(rejected, std::string_view(headers).substr(0, headers.size() - 1)),
                  http::ParseResult::kNeedMore);
      }
      EXPECT_EQ(feed(rejected, fragmented ? "\n" : headers), http::ParseResult::kError);
      EXPECT_EQ(rejected.errorReason(), "HTTP request too large");
    }
  }
}

TEST(TestHttpParser, HeaderLimitExcludesPipelinedRequests) {
  const std::string prefix = "POST /first HTTP/1.1\r\nContent-Length: 2\r\nX-Padding: ";
  const std::string first =
      prefix + std::string(http::HttpParser::kMaxHeaderSize - prefix.size() - 4, 'a') + "\r\n\r\n{}";
  const std::string second = "POST /second HTTP/1.1\r\nContent-Length: 2\r\n\r\n[]";
  for (const auto fragmented : {false, true}) {
    SCOPED_TRACE(fragmented);
    http::HttpParser parser;
    if (fragmented) {
      ASSERT_EQ(feed(parser, std::string_view(first).substr(0, first.size() - 1)), http::ParseResult::kNeedMore);
    }
    ASSERT_EQ(feed(parser, (fragmented ? "}" : first) + second), http::ParseResult::kComplete);
    EXPECT_EQ(parser.request().path, "/first");
    EXPECT_EQ(parser.request().body, "{}");
    EXPECT_EQ(parser.consumed(), first.size());
    parser.reset();
    ASSERT_EQ(feed(parser, ""), http::ParseResult::kComplete);
    EXPECT_EQ(parser.request().path, "/second");
    EXPECT_EQ(parser.request().body, "[]");
  }
}

TEST(TestHttpParser, BufferedRequestsAfterReset) {
  const std::string first = "POST /first HTTP/1.1\r\nContent-Length: 2\r\n\r\n{}";
  const std::string second = "POST /second HTTP/1.1\r\nContent-Length: 7\r\n\r\n{\"a\":1}";
  for (const auto initialSize : {second.size(), second.size() - 1, size_t{9}}) {
    SCOPED_TRACE(initialSize);
    http::HttpParser parser;
    ASSERT_EQ(feed(parser, first + second.substr(0, initialSize)), http::ParseResult::kComplete);
    EXPECT_EQ(parser.request().path, "/first");
    EXPECT_EQ(parser.request().body, "{}");
    EXPECT_EQ(parser.consumed(), first.size());

    parser.reset();
    EXPECT_EQ(parser.consumed(), 0u);
    auto result = feed(parser, "");
    if (initialSize < second.size()) {
      ASSERT_EQ(result, http::ParseResult::kNeedMore);
      EXPECT_EQ(parser.consumed(), 0u);
      result = feed(parser, std::string_view(second).substr(initialSize));
    }
    ASSERT_EQ(result, http::ParseResult::kComplete);
    EXPECT_EQ(parser.request().path, "/second");
    EXPECT_EQ(parser.request().body, R"({"a":1})");
    EXPECT_EQ(parser.consumed(), second.size());

    parser.reset();
    EXPECT_EQ(feed(parser, ""), http::ParseResult::kNeedMore);
    EXPECT_EQ(parser.consumed(), 0u);
  }
}

}  // namespace
}  // namespace hf3fs::net::test
