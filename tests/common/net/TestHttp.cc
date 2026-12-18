#include <arpa/inet.h>
#include <cerrno>
#include <chrono>
#include <folly/IPAddressV4.h>
#include <folly/Random.h>
#include <folly/ScopeGuard.h>
#include <folly/Synchronized.h>
#include <folly/experimental/TestUtil.h>
#include <folly/experimental/coro/Baton.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/Invoke.h>
#include <folly/json.h>
#include <folly/logging/LogCategory.h>
#include <folly/logging/LoggerDB.h>
#include <folly/logging/test/TestLogHandler.h>
#include <folly/logging/xlog.h>
#include <folly/synchronization/Baton.h>
#include <fstream>
#include <gtest/gtest.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

#include "common/net/Server.h"
#include "common/net/http/HttpParser.h"
#include "common/serde/Serde.h"
#include "common/serde/Service.h"
#include "common/utils/StatusCode.h"
#include "tests/GtestHelpers.h"
#include "tests/common/net/Echo.h"

namespace hf3fs::net::test {
namespace {

constexpr size_t kLargeHttpResponseSize = 8 * 1024 * 1024;

class ScopedHttpLogCapture {
  // Requests run on the server's workers, while assertions run on the test thread.
  class Handler : public folly::LogHandler {
   public:
    void handleMessage(const folly::LogMessage &message, const folly::LogCategory *category) override {
      handler_.wlock()->handleMessage(message, category);
      if (message.getMessage().find("detected HTTP protocol") != std::string::npos) {
        httpDetected_.post();
      }
    }
    void flush() override { handler_.wlock()->flush(); }
    folly::LogHandlerConfig getConfig() const override { return handler_.rlock()->getConfig(); }
    auto messages() { return handler_.wlock()->getMessages(); }
    bool waitForHttpDetection() { return httpDetected_.try_wait_for(std::chrono::seconds(2)); }

   private:
    folly::Synchronized<folly::TestLogHandler> handler_;
    folly::Baton<> httpDetected_;
  };

 public:
  explicit ScopedHttpLogCapture(std::string_view category, folly::LogLevel level = folly::LogLevel::WARN)
      : category_(folly::LoggerDB::get().getCategory(category)),
        originalHandlers_(category_->getHandlers()),
        originalLevel_(category_->getLevelInfo()),
        originalPropagationLevel_(category_->getPropagateLevelMessagesToParentRelaxed()),
        handler_(std::make_shared<Handler>()) {
    // XLOGF_EVERY_MS state survives --gtest_repeat and test reordering. Let the
    // previous request's 1 s window expire before asserting a rate-limited log.
    if (level == folly::LogLevel::WARN) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1100));
    }
    category_->replaceHandlers({handler_});
    category_->setPropagateLevelMessagesToParent(folly::LogLevel::MAX_LEVEL);
    folly::LoggerDB::get().setLevel(category_, level, false);
  }

  ~ScopedHttpLogCapture() {
    category_->replaceHandlers(std::move(originalHandlers_));
    category_->setPropagateLevelMessagesToParent(originalPropagationLevel_);
    folly::LoggerDB::get().setLevel(category_, originalLevel_.first, originalLevel_.second);
  }

  bool waitForHttpDetection() { return handler_->waitForHttpDetection(); }

  std::vector<folly::LogMessage> matching(std::string_view text) {
    std::vector<folly::LogMessage> matches;
    for (const auto &[message, category] : handler_->messages()) {
      if (message.getMessage().find(text) != std::string::npos) {
        matches.push_back(message);
      }
    }
    return matches;
  }

  void expectJsonFailure(std::string_view peer, std::string_view path, std::string_view body, status_code_t code) {
    auto failures = matching("HTTP JSON deserialization failed");
    ASSERT_EQ(failures.size(), 1);
    EXPECT_EQ(failures.front().getLevel(), folly::LogLevel::WARN);
    const auto &message = failures.front().getMessage();
    EXPECT_NE(message.find(peer), std::string::npos);
    EXPECT_NE(message.find(fmt::format("path {}", path)), std::string::npos);
    EXPECT_NE(message.find(fmt::format("body_size {}", body.size())), std::string::npos);
    EXPECT_NE(message.find(fmt::format("error {}({})", StatusCode::toString(code), code)), std::string::npos);
    EXPECT_EQ(message.find(body), std::string::npos);
    EXPECT_EQ(message.find("sensitive-body-marker"), std::string::npos);
  }

 private:
  folly::LogCategory *category_;
  std::vector<std::shared_ptr<folly::LogHandler>> originalHandlers_;
  std::pair<folly::LogLevel, bool> originalLevel_;
  folly::LogLevel originalPropagationLevel_;
  std::shared_ptr<Handler> handler_;
};

// ── EchoServiceImpl (reused from TestEcho) ────────────────────────────

struct SlowHttpRequest {
  folly::Baton<> started;
  folly::coro::Baton release;
};

class HttpEchoServiceImpl : public serde::ServiceWrapper<HttpEchoServiceImpl, Echo> {
 public:
  explicit HttpEchoServiceImpl(std::shared_ptr<SlowHttpRequest> slowRequest = {})
      : slowRequest_(std::move(slowRequest)) {}

  CoTryTask<EchoRsp> echo(serde::CallContext &ctx, const EchoReq &req) {
    if (slowRequest_ && req.val == "slow-first") {
      slowRequest_->started.post();
      co_await slowRequest_->release;
    }
    EchoRsp rsp;
    if (req.val == "large-response") {
      // Keep the send buffer much smaller than the response to exercise partial
      // writes and the close-after-flush path even on a fast loopback socket.
      const int sendBufferSize = 64 * 1024;
      EXPECT_EQ(::setsockopt(ctx.transport()->fd(), SOL_SOCKET, SO_SNDBUF, &sendBufferSize, sizeof(sendBufferSize)), 0);
      rsp.val.assign(kLargeHttpResponseSize, 'x');
    } else {
      rsp.val = req.val;
    }
    co_return rsp;
  }

  CoTryTask<HelloRsp> hello(serde::CallContext &ctx, const HelloReq &req) {
    HelloRsp rsp;
    rsp.val = "Hello, " + req.val;
    rsp.idx = ++idx_;
    co_return rsp;
  }

  CoTryTask<HelloRsp> fail(serde::CallContext &ctx, const HelloReq &) {
    co_return makeError(RPCCode::kInvalidMessageType, "failed");
  }

  CoTryTask<HelloRsp> adminOp(serde::CallContext &ctx, const HelloReq &req) { co_return HelloRsp{req.val, 0}; }

 private:
  std::shared_ptr<SlowHttpRequest> slowRequest_;
  uint32_t idx_ = 0;
};

// A service with a Dynamic method for the access-control tests: the required access
// level is decided from the request content (like meta open/close): "write" requires
// Write, "admin" requires Admin, and anything else requires Read.
SERDE_SERVICE(DynEcho, 89) {
  static constexpr auto kDynamicMethodIds = std::array<uint16_t, 1>{1};
  static serde::MethodAccess dynamicAccess(uint16_t methodId, const void *req) {
    switch (methodId) {
      case 1:
        if (static_cast<const HelloReq *>(req)->val == "admin") return serde::MethodAccess::Admin;
        return static_cast<const HelloReq *>(req)->val == "write" ? serde::MethodAccess::Write
                                                                  : serde::MethodAccess::Read;
      default:
        return serde::MethodAccess::Admin;  // fail closed
    }
  }
  SERDE_SERVICE_METHOD(dyn, 1, HelloReq, HelloRsp);
};

class DynEchoServiceImpl : public serde::ServiceWrapper<DynEchoServiceImpl, DynEcho> {
 public:
  CoTryTask<HelloRsp> dyn(serde::CallContext &ctx, const HelloReq &req) { co_return HelloRsp{req.val, 0}; }
};

SERDE_SERVICE(UnclassifiedEcho, 90) {
  static constexpr bool kAccessControl = false;
  SERDE_SERVICE_METHOD(echo, 1, EchoReq, EchoRsp);
};

class UnclassifiedEchoServiceImpl : public serde::ServiceWrapper<UnclassifiedEchoServiceImpl, UnclassifiedEcho> {
 public:
  CoTryTask<EchoRsp> echo(serde::CallContext &, const EchoReq &req) { co_return EchoRsp{req.val}; }
};

// ── Helper: synchronous TCP send/recv ─────────────────────────────────

class TcpClient {
 public:
  TcpClient() = default;
  ~TcpClient() { close(); }

  bool connect(const std::string &ip, uint16_t port) {
    fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd_ < 0) return false;

    struct sockaddr_in addr {};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    inet_pton(AF_INET, ip.c_str(), &addr.sin_addr);
    return ::connect(fd_, (struct sockaddr *)&addr, sizeof(addr)) == 0;
  }

  bool sendAll(const std::string &data) {
    size_t sent = 0;
    while (sent < data.size()) {
      auto n = ::send(fd_, data.data() + sent, data.size() - sent, 0);
      if (n <= 0) return false;
      sent += n;
    }
    return true;
  }

  bool setReceiveBufferSize(int size) { return ::setsockopt(fd_, SOL_SOCKET, SO_RCVBUF, &size, sizeof(size)) == 0; }

  std::string localAddress() const {
    struct sockaddr_in addr {};
    socklen_t length = sizeof(addr);
    if (::getsockname(fd_, reinterpret_cast<sockaddr *>(&addr), &length) != 0) return {};
    return fmt::format("{}:{}", folly::IPAddressV4(addr.sin_addr).str(), ntohs(addr.sin_port));
  }

  std::string recvAll(size_t maxLen = 64 * 1024, int timeoutMs = 2000, bool *closed = nullptr) {
    // Set receive timeout.
    struct timeval tv;
    tv.tv_sec = timeoutMs / 1000;
    tv.tv_usec = (timeoutMs % 1000) * 1000;
    setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    std::string result;
    result.resize(maxLen);
    auto n = ::recv(fd_, result.data(), maxLen, 0);
    if (closed) *closed = n == 0 || (n < 0 && errno == ECONNRESET);
    if (n <= 0) return {};
    result.resize(n);
    return result;
  }

  void close() {
    if (fd_ >= 0) {
      ::close(fd_);
      fd_ = -1;
    }
  }

 private:
  int fd_ = -1;
};

// Helper to build an HTTP POST request string.
std::string makeHttpPost(const std::string &path,
                         const std::string &body,
                         bool keepAlive = true,
                         const std::string &authHeader = {}) {
  std::string authLine;
  if (!authHeader.empty()) {
    authLine = fmt::format("Authorization: {}\r\n", authHeader);
  }
  return fmt::format(
      "POST {} HTTP/1.1\r\n"
      "Content-Type: application/json\r\n"
      "Content-Length: {}\r\n"
      "Connection: {}\r\n"
      "{}"
      "\r\n"
      "{}",
      path,
      body.size(),
      keepAlive ? "keep-alive" : "close",
      authLine,
      body);
}

// Parse the body from an HTTP response string.
std::string extractHttpBody(const std::string &response) {
  auto pos = response.find("\r\n\r\n");
  if (pos == std::string::npos) return {};
  return response.substr(pos + 4);
}

int extractHttpStatus(const std::string &response) {
  // "HTTP/1.1 200 OK\r\n..."
  if (response.size() < 12) return -1;
  auto space1 = response.find(' ');
  if (space1 == std::string::npos) return -1;
  auto space2 = response.find(' ', space1 + 1);
  if (space2 == std::string::npos) return -1;
  return std::stoi(response.substr(space1 + 1, space2 - space1 - 1));
}

// ── HttpParser unit tests ─────────────────────────────────────────────

TEST(TestHttpParser, BasicPOST) {
  http::HttpParser parser;
  std::string raw =
      "POST /Echo/echo HTTP/1.1\r\n"
      "Content-Length: 13\r\n"
      "\r\n"
      "{\"str\":\"foo\"}";
  auto result = parser.feed(reinterpret_cast<const uint8_t *>(raw.data()), raw.size());
  ASSERT_EQ(result, http::ParseResult::kComplete);
  ASSERT_EQ(parser.request().path, "/Echo/echo");
  ASSERT_EQ(parser.request().contentLength, 13u);
  ASSERT_EQ(parser.request().body, "{\"str\":\"foo\"}");
  ASSERT_TRUE(parser.request().keepAlive);
}

TEST(TestHttpParser, ConnectionClose) {
  http::HttpParser parser;
  std::string raw =
      "POST /svc/method HTTP/1.1\r\n"
      "Content-Length: 2\r\n"
      "Connection: close\r\n"
      "\r\n"
      "{}";
  auto result = parser.feed(reinterpret_cast<const uint8_t *>(raw.data()), raw.size());
  ASSERT_EQ(result, http::ParseResult::kComplete);
  ASSERT_FALSE(parser.request().keepAlive);
}

TEST(TestHttpParser, IncrementalFeed) {
  http::HttpParser parser;
  std::string raw =
      "POST /path HTTP/1.1\r\n"
      "Content-Length: 11\r\n"
      "\r\n"
      "{\"a\":\"bcd\"}";

  // Feed byte-by-byte.
  for (size_t i = 0; i < raw.size() - 1; ++i) {
    auto result = parser.feed(reinterpret_cast<const uint8_t *>(raw.data() + i), 1);
    ASSERT_EQ(result, http::ParseResult::kNeedMore) << "Unexpected complete at byte " << i;
  }
  // Feed last byte.
  auto result = parser.feed(reinterpret_cast<const uint8_t *>(raw.data() + raw.size() - 1), 1);
  ASSERT_EQ(result, http::ParseResult::kComplete);
  ASSERT_EQ(parser.request().path, "/path");
  ASSERT_EQ(parser.request().body, R"({"a":"bcd"})");
}

TEST(TestHttpParser, ResetForKeepAlive) {
  http::HttpParser parser;
  std::string req1 = "POST /a HTTP/1.1\r\nContent-Length: 2\r\n\r\n{}";
  auto r1 = parser.feed(reinterpret_cast<const uint8_t *>(req1.data()), req1.size());
  ASSERT_EQ(r1, http::ParseResult::kComplete);
  ASSERT_EQ(parser.request().path, "/a");

  parser.reset();

  std::string req2 = "POST /b HTTP/1.1\r\nContent-Length: 2\r\n\r\n{}";
  auto r2 = parser.feed(reinterpret_cast<const uint8_t *>(req2.data()), req2.size());
  ASSERT_EQ(r2, http::ParseResult::kComplete);
  ASSERT_EQ(parser.request().path, "/b");
}

TEST(TestHttpParser, AuthorizationHeader) {
  http::HttpParser parser;
  std::string raw =
      "POST /Echo/echo HTTP/1.1\r\n"
      "Content-Length: 2\r\n"
      "Authorization: Bearer my-secret-token\r\n"
      "\r\n"
      "{}";
  auto result = parser.feed(reinterpret_cast<const uint8_t *>(raw.data()), raw.size());
  ASSERT_EQ(result, http::ParseResult::kComplete);
  ASSERT_EQ(parser.request().authorization, "Bearer my-secret-token");
}

TEST(TestHttpParser, NoAuthorizationHeader) {
  http::HttpParser parser;
  std::string raw =
      "POST /Echo/echo HTTP/1.1\r\n"
      "Content-Length: 2\r\n"
      "\r\n"
      "{}";
  auto result = parser.feed(reinterpret_cast<const uint8_t *>(raw.data()), raw.size());
  ASSERT_EQ(result, http::ParseResult::kComplete);
  ASSERT_TRUE(parser.request().authorization.empty());
}

TEST(TestHttpResponse, Basic) {
  auto resp = http::HttpResponse::make(200, "OK", R"({"val":"foo"})", true);
  ASSERT_TRUE(resp.find("HTTP/1.1 200 OK\r\n") != std::string::npos);
  ASSERT_TRUE(resp.find("Content-Type: application/json\r\n") != std::string::npos);
  ASSERT_TRUE(resp.find("Content-Length: 13\r\n") != std::string::npos);
  ASSERT_TRUE(resp.find("Connection: keep-alive\r\n") != std::string::npos);
  ASSERT_TRUE(resp.find(R"({"val":"foo"})") != std::string::npos);
}

TEST(TestJsonEnvelope, ResultValue) {
  // Verify that a successful Result<T> serializes to {"value": {...}}.
  Result<EchoRsp> result = EchoRsp{.val = "hello"};
  auto json = serde::toJsonString(result);
  auto parsed = folly::parseJson(json);
  ASSERT_TRUE(parsed.count("value"));
  ASSERT_FALSE(parsed.count("error"));
  ASSERT_EQ(parsed["value"]["val"].getString(), "hello");
}

TEST(TestJsonEnvelope, ResultError) {
  // Verify that an error Result<T> serializes to {"error": {"code": N, "msg": "...", "type": "..."}}.
  Result<EchoRsp> result = makeError(RPCCode::kInvalidMessageType, "say \"hello\" \n world");
  auto json = serde::toJsonString(result);
  auto parsed = folly::parseJson(json);
  ASSERT_FALSE(parsed.count("value"));
  ASSERT_TRUE(parsed.count("error"));
  ASSERT_EQ(parsed["error"]["code"].getInt(), RPCCode::kInvalidMessageType);
  ASSERT_EQ(parsed["error"]["msg"].getString(), "say \"hello\" \n world");
  ASSERT_EQ(parsed["error"]["type"].getString(), "RPC::InvalidMessageType");
}

TEST(TestJsonEnvelope, ErrorBody) {
  http::HttpErrorBody body{std::string("file \"test.txt\" not found\nretry later")};
  auto json = serde::toJsonString(body);
  auto parsed = folly::parseJson(json);
  ASSERT_EQ(parsed["error"].getString(), "file \"test.txt\" not found\nretry later");
}

// ── End-to-end HTTP over the RPC server ──────────────────────────────

class TestHttpServer : public testing::Test {
 public:
  void SetUp() override {
    serverConfig_.groups(0).set_network_type(Address::TCP);
    serverConfig_.groups(0).listener().set_listen_port(0);  // auto pick port
    // Disable auth for the basic functional tests.
    serverConfig_.groups(0).processor().set_http_auth_token("");
    server_ = std::make_unique<Server>(serverConfig_);
    server_->addSerdeService(std::make_unique<HttpEchoServiceImpl>(slowRequest_));
    server_->addSerdeService(std::make_unique<DynEchoServiceImpl>());
    server_->addSerdeService(std::make_unique<UnclassifiedEchoServiceImpl>());
    ASSERT_OK(server_->setup());
    ASSERT_OK(server_->start());

    // Get the actual listen address.
    auto addr = server_->groups().front()->addressList().front();
    serverPort_ = addr.port;
    serverIp_ = addr.ipStr();
  }

  void TearDown() override {
    slowRequest_->release.post();
    if (server_) {
      server_->stopAndJoin();
    }
  }

 protected:
  void expectPipelinedResponses(bool closeLast, bool separateWrites = false, size_t maxProcessingRequests = 4096) {
    ASSERT_TRUE(serverConfig_.groups(0).processor().set_max_processing_requests_num(maxProcessingRequests));
    TcpClient client;
    ASSERT_TRUE(client.connect(serverIp_, serverPort_));
    auto release = folly::makeGuard([&] { slowRequest_->release.post(); });

    const auto first = makeHttpPost("/Echo/echo", R"({"val":"slow-first"})");
    const auto second = makeHttpPost("/Echo/echo", R"({"val":"fast-second"})", !closeLast);
    ASSERT_TRUE(client.sendAll(separateWrites ? first : first + second));
    ASSERT_TRUE(slowRequest_->started.try_wait_for(std::chrono::seconds(2)));
    if (separateWrites) {
      // Exercise incoming data while the first request has suspended, as well as
      // the requests already buffered by the initial receive.
      ASSERT_TRUE(client.sendAll(second));
    }

    // The first handler cannot finish until explicitly released. A fast second
    // request must neither overtake its response nor close the connection.
    bool closed = false;
    ASSERT_TRUE(client.recvAll(64 * 1024, 200, &closed).empty());
    ASSERT_FALSE(closed);
    slowRequest_->release.post();

    const auto expectedResponse = [](const std::string &value, bool keepAlive) {
      return http::HttpResponse::make(200, "OK", serde::toJsonString(Result<EchoRsp>{EchoRsp{value}}), keepAlive);
    };
    const auto expected = expectedResponse("slow-first", true) + expectedResponse("fast-second", !closeLast);
    std::string response;
    while (response.size() < expected.size()) {
      const auto chunk = client.recvAll(64 * 1024, 2000, &closed);
      if (chunk.empty()) break;
      response += chunk;
    }
    ASSERT_EQ(response, expected);
    EXPECT_TRUE(client.recvAll(64 * 1024, closeLast ? 2000 : 100, &closed).empty());
    EXPECT_EQ(closed, closeLast);
  }

  std::shared_ptr<SlowHttpRequest> slowRequest_ = std::make_shared<SlowHttpRequest>();
  Server::Config serverConfig_;
  std::unique_ptr<Server> server_;
  std::string serverIp_;
  uint16_t serverPort_ = 0;
};

TEST_F(TestHttpServer, EchoRequest) {
  TcpClient client;
  ASSERT_TRUE(client.connect(serverIp_, serverPort_));

  // Send an HTTP POST request for the Echo.echo method.
  std::string jsonReq = R"({"val":"hello"})";
  auto httpReq = makeHttpPost("/Echo/echo", jsonReq, false);
  ASSERT_TRUE(client.sendAll(httpReq));

  auto response = client.recvAll();
  ASSERT_FALSE(response.empty()) << "No response received";

  ASSERT_EQ(extractHttpStatus(response), 200);
  auto body = extractHttpBody(response);
  ASSERT_FALSE(body.empty());

  // Parse the Result<T> envelope: {"value": {...}}.
  auto envelope = folly::parseJson(body);
  ASSERT_TRUE(envelope.count("value"));
  ASSERT_FALSE(envelope.count("error"));

  // Parse the value field.
  auto dataStr = folly::toJson(envelope["value"]);
  EchoRsp rsp;
  ASSERT_OK(serde::fromJsonString(rsp, dataStr));
  ASSERT_EQ(rsp.val, "hello");
}

TEST_F(TestHttpServer, HelloRequest) {
  TcpClient client;
  ASSERT_TRUE(client.connect(serverIp_, serverPort_));

  std::string jsonReq = R"({"val":"world"})";
  auto httpReq = makeHttpPost("/Echo/hello", jsonReq, false);
  ASSERT_TRUE(client.sendAll(httpReq));

  auto response = client.recvAll();
  ASSERT_FALSE(response.empty());
  ASSERT_EQ(extractHttpStatus(response), 200);

  auto body = extractHttpBody(response);
  auto envelope = folly::parseJson(body);
  ASSERT_TRUE(envelope.count("value"));
  ASSERT_FALSE(envelope.count("error"));

  auto dataStr = folly::toJson(envelope["value"]);
  HelloRsp rsp;
  ASSERT_OK(serde::fromJsonString(rsp, dataStr));
  ASSERT_EQ(rsp.val, "Hello, world");
  ASSERT_EQ(rsp.idx, 1u);
}

TEST_F(TestHttpServer, NotFound) {
  TcpClient client;
  ASSERT_TRUE(client.connect(serverIp_, serverPort_));

  auto httpReq = makeHttpPost("/NoSuch/method", "{}", false);
  ASSERT_TRUE(client.sendAll(httpReq));

  auto response = client.recvAll();
  ASSERT_FALSE(response.empty());
  ASSERT_EQ(extractHttpStatus(response), 404);
}

TEST_F(TestHttpServer, BadJson) {
  ScopedHttpLogCapture logs("src.common.serde.Services.h");
  TcpClient client;
  ASSERT_TRUE(client.connect(serverIp_, serverPort_));

  const std::string jsonReq = R"({"val":"sensitive-body-marker",)";
  auto httpReq = makeHttpPost("/Echo/echo", jsonReq, false);
  ASSERT_TRUE(client.sendAll(httpReq));

  auto response = client.recvAll();
  ASSERT_FALSE(response.empty());
  ASSERT_EQ(extractHttpStatus(response), 200);

  // Business error: bad JSON deserialization is returned as {"error": {...}}.
  auto body = extractHttpBody(response);
  auto envelope = folly::parseJson(body);
  ASSERT_FALSE(envelope.count("value"));
  ASSERT_TRUE(envelope.count("error"));
  ASSERT_EQ(envelope["error"]["code"].getInt(), StatusCode::kInvalidArg);
  ASSERT_FALSE(envelope["error"]["msg"].getString().empty());
  ASSERT_FALSE(envelope["error"]["type"].getString().empty());

  ASSERT_FALSE(client.localAddress().empty());
  logs.expectJsonFailure(client.localAddress(), "/Echo/echo", jsonReq, StatusCode::kSerdeInvalidJson);
}

TEST_F(TestHttpServer, BadJsonFieldType) {
  ScopedHttpLogCapture logs("src.common.serde.Services.h");
  TcpClient client;
  ASSERT_TRUE(client.connect(serverIp_, serverPort_));

  const std::string jsonReq = R"({"val":{"secret":"sensitive-body-marker"}})";
  ASSERT_TRUE(client.sendAll(makeHttpPost("/Echo/hello", jsonReq, false)));

  auto response = client.recvAll();
  ASSERT_FALSE(response.empty());
  ASSERT_EQ(extractHttpStatus(response), 200);
  auto envelope = folly::parseJson(extractHttpBody(response));
  ASSERT_FALSE(envelope.count("value"));
  ASSERT_TRUE(envelope.count("error"));
  ASSERT_EQ(envelope["error"]["code"].getInt(), StatusCode::kInvalidArg);

  ASSERT_FALSE(client.localAddress().empty());
  logs.expectJsonFailure(client.localAddress(), "/Echo/hello", jsonReq, StatusCode::kSerdeNotString);
}

TEST_F(TestHttpServer, MalformedHttpLogsAndClosesConnection) {
  ScopedHttpLogCapture logs("src.common.net.Transport.cc");
  TcpClient client;
  ASSERT_TRUE(client.connect(serverIp_, serverPort_));
  const auto peer = client.localAddress();
  ASSERT_FALSE(peer.empty());

  ASSERT_TRUE(
      client.sendAll("POST /Echo/echo HTTP/1.1\r\n"
                     "Authorization: Bearer sensitive-token-marker\r\n"
                     "Content-Length: sensitive-length-marker\r\n\r\n"
                     "sensitive-body-marker"));
  // Parsing errors close the transport without producing an HTTP response.
  bool closed = false;
  EXPECT_TRUE(client.recvAll(64 * 1024, 2000, &closed).empty());
  EXPECT_TRUE(closed);

  auto failures = logs.matching("HTTP parse error:");
  ASSERT_EQ(failures.size(), 1);
  EXPECT_EQ(failures.front().getLevel(), folly::LogLevel::WARNING);
  const auto &message = failures.front().getMessage();
  EXPECT_NE(message.find(peer), std::string::npos);
  EXPECT_NE(message.find("HTTP parse error: invalid Content-Length"), std::string::npos);
  EXPECT_EQ(message.find("sensitive-token-marker"), std::string::npos);
  EXPECT_EQ(message.find("sensitive-length-marker"), std::string::npos);
  EXPECT_EQ(message.find("sensitive-body-marker"), std::string::npos);
}

TEST_F(TestHttpServer, RequestLineSplitAcrossReads) {
  ScopedHttpLogCapture logs("src.common.net.Transport.cc", folly::LogLevel::DBG);
  TcpClient client;
  ASSERT_TRUE(client.connect(serverIp_, serverPort_));

  const auto request = makeHttpPost("/Echo/echo", R"({"val":"split-request"})", false);
  constexpr std::string_view firstFragment = "POST /Echo/echo HTTP/1.";
  ASSERT_TRUE(client.sendAll(std::string(firstFragment)));
  // Protocol detection happens after recv: wait until the first fragment has
  // reached the transport before sending the rest, so TCP cannot coalesce them.
  ASSERT_TRUE(logs.waitForHttpDetection());
  ASSERT_TRUE(client.sendAll(request.substr(firstFragment.size())));

  std::string response;
  bool closed = false;
  do {
    auto chunk = client.recvAll(64 * 1024, 2000, &closed);
    if (chunk.empty()) break;
    response += chunk;
  } while (!closed);
  ASSERT_TRUE(closed);
  ASSERT_EQ(extractHttpStatus(response), 200);
  const auto envelope = folly::parseJson(extractHttpBody(response));
  ASSERT_TRUE(envelope.count("value"));
  EXPECT_FALSE(envelope.count("error"));
  EXPECT_EQ(envelope["value"]["val"].getString(), "split-request");
}

TEST_F(TestHttpServer, KeepAlive) {
  TcpClient client;
  ASSERT_TRUE(client.connect(serverIp_, serverPort_));

  // Send first request with keep-alive.
  std::string jsonReq1 = R"({"val":"first"})";
  auto httpReq1 = makeHttpPost("/Echo/echo", jsonReq1, true);
  ASSERT_TRUE(client.sendAll(httpReq1));

  auto response1 = client.recvAll();
  ASSERT_FALSE(response1.empty());
  ASSERT_EQ(extractHttpStatus(response1), 200);

  auto env1 = folly::parseJson(extractHttpBody(response1));
  ASSERT_TRUE(env1.count("value"));
  auto dataStr1 = folly::toJson(env1["value"]);
  EchoRsp rsp1;
  ASSERT_OK(serde::fromJsonString(rsp1, dataStr1));
  ASSERT_EQ(rsp1.val, "first");

  // Send second request on the same connection.
  std::string jsonReq2 = R"({"val":"second"})";
  auto httpReq2 = makeHttpPost("/Echo/echo", jsonReq2, false);
  ASSERT_TRUE(client.sendAll(httpReq2));

  auto response2 = client.recvAll();
  ASSERT_FALSE(response2.empty());
  ASSERT_EQ(extractHttpStatus(response2), 200);

  auto env2 = folly::parseJson(extractHttpBody(response2));
  ASSERT_TRUE(env2.count("value"));
  auto dataStr2 = folly::toJson(env2["value"]);
  EchoRsp rsp2;
  ASSERT_OK(serde::fromJsonString(rsp2, dataStr2));
  ASSERT_EQ(rsp2.val, "second");
}

TEST_F(TestHttpServer, PipelinedResponsesPreserveRequestOrder) { expectPipelinedResponses(false); }

TEST_F(TestHttpServer, PipelinedClosePreservesEarlierResponse) { expectPipelinedResponses(true); }

TEST_F(TestHttpServer, PipelinedRequestArrivesWhileFirstIsRunning) { expectPipelinedResponses(true, true); }

TEST_F(TestHttpServer, PipelinedRequestsShareSingleProcessingSlot) {
  ASSERT_TRUE(serverConfig_.groups(0).io_worker().set_read_write_tcp_in_event_thread(true));
  expectPipelinedResponses(true, false, 1);
}

TEST_F(TestHttpServer, ConnectionCloseFlushesLargeResponse) {
  TcpClient client;
  ASSERT_TRUE(client.connect(serverIp_, serverPort_));
  ASSERT_TRUE(client.setReceiveBufferSize(64 * 1024));
  ASSERT_TRUE(client.sendAll(makeHttpPost("/Echo/echo", R"({"val":"large-response"})", false)));

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  std::string response;
  bool closed = false;
  while (!closed && std::chrono::steady_clock::now() < deadline) {
    auto chunk = client.recvAll(64 * 1024, 1000, &closed);
    if (chunk.empty()) break;
    response += chunk;
  }
  ASSERT_TRUE(closed) << "Connection did not close after the response";
  ASSERT_EQ(extractHttpStatus(response), 200);
  const auto envelope = folly::parseJson(extractHttpBody(response));
  ASSERT_TRUE(envelope.count("value"));
  const auto &value = envelope["value"]["val"].getString();
  ASSERT_EQ(value.size(), kLargeHttpResponseSize);
  EXPECT_TRUE(value == std::string(kLargeHttpResponseSize, 'x'));
}

TEST_F(TestHttpServer, ServiceMethodError) {
  serverConfig_.groups(0).processor().set_http_access_level("admin");
  TcpClient client;
  ASSERT_TRUE(client.connect(serverIp_, serverPort_));

  std::string jsonReq = R"({"val":"test"})";
  auto httpReq = makeHttpPost("/Echo/fail", jsonReq, false);
  ASSERT_TRUE(client.sendAll(httpReq));

  auto response = client.recvAll();
  ASSERT_FALSE(response.empty());
  // Business error: HTTP 200, result is {"error": {...}}.
  ASSERT_EQ(extractHttpStatus(response), 200);

  auto body = extractHttpBody(response);
  auto envelope = folly::parseJson(body);
  ASSERT_FALSE(envelope.count("value"));
  ASSERT_TRUE(envelope.count("error"));
  ASSERT_EQ(envelope["error"]["code"].getInt(), RPCCode::kInvalidMessageType);
  ASSERT_EQ(envelope["error"]["msg"].getString(), "failed");
  ASSERT_EQ(envelope["error"]["type"].getString(), "RPC::InvalidMessageType");
}

// The HTTP ceiling also applies with peer-IP ACLs disabled (normally admin access).
TEST_F(TestHttpServer, AccessLevelsAndHotUpdate) {
  auto request = [&](const std::string &path, const std::string &value) {
    TcpClient client;
    EXPECT_TRUE(client.connect(serverIp_, serverPort_));
    EXPECT_TRUE(client.sendAll(makeHttpPost(path, fmt::format(R"({{"val":"{}"}})", value), false)));
    return client.recvAll();
  };

  auto &config = serverConfig_.groups(0).processor();
  ASSERT_EQ(config.http_access_level(), "ro");
  EXPECT_EQ(extractHttpStatus(request("/Echo/fail", "write")), 403);
  for (const std::string level : {"ro", "rw", "admin", "rw", "ro"}) {
    SCOPED_TRACE(level);
    ASSERT_OK(config.atomicallyUpdate(std::string_view{fmt::format("http_access_level = '{}'", level)}, true));
    EXPECT_EQ(extractHttpStatus(request("/Echo/echo", "read")), 200);
    auto response = request("/Echo/fail", "write");
    EXPECT_EQ(extractHttpStatus(response), level == "ro" ? 403 : 200) << response;
    if (level == "ro") {
      EXPECT_NE(extractHttpBody(response).find("ReadOnlyMode"), std::string::npos);
    } else {
      // A business error proves the write handler ran.
      EXPECT_EQ(folly::parseJson(extractHttpBody(response))["error"]["code"].getInt(), RPCCode::kInvalidMessageType);
    }
    for (const auto &path : {"/Echo/adminOp", "/UnclassifiedEcho/echo"}) {
      response = request(path, "admin");
      EXPECT_EQ(extractHttpStatus(response), level == "admin" ? 200 : 403) << response;
      if (level != "admin") {
        EXPECT_NE(extractHttpBody(response).find("AccessDenied"), std::string::npos);
      }
    }
    for (const std::string value : {"read", "write", "admin"}) {
      const bool allowed = value == "read" || level == "admin" || (value == "write" && level == "rw");
      response = request("/DynEcho/dyn", value);
      EXPECT_EQ(extractHttpStatus(response), allowed ? 200 : 403) << response;
      auto envelope = folly::parseJson(extractHttpBody(response));
      if (allowed) {
        EXPECT_EQ(envelope["value"]["val"].getString(), value);
      } else {
        EXPECT_FALSE(envelope.count("value"));
        EXPECT_EQ(envelope["error"]["code"].getInt(),
                  value == "write" ? StatusCode::kReadOnlyMode : StatusCode::kAccessDenied);
      }
    }
  }
  // Reject invalid values without replacing the live policy.
  for (const auto &value : {"'root'", "''", "'RO'", "true"}) {
    EXPECT_FALSE(config.atomicallyUpdate(std::string_view{fmt::format("http_access_level = {}", value)}, true));
    EXPECT_EQ(config.http_access_level(), "ro");
  }
  EXPECT_EQ(extractHttpStatus(request("/DynEcho/dyn", "write")), 403);
}

TEST_F(TestHttpServer, AccessLevelHotUpdateOnExistingConnection) {
  TcpClient client;
  ASSERT_TRUE(client.connect(serverIp_, serverPort_));
  auto &config = serverConfig_.groups(0).processor();
  for (const auto &level : {"rw", "admin", "ro"}) {
    ASSERT_OK(config.atomicallyUpdate(std::string_view{fmt::format("http_access_level = '{}'", level)}, true));
    ASSERT_TRUE(client.sendAll(makeHttpPost("/DynEcho/dyn", R"({"val":"write"})")));
    auto response = client.recvAll();
    ASSERT_EQ(extractHttpStatus(response), std::string_view(level) == "ro" ? 403 : 200) << response;
  }
}

// ── HTTP authentication tests ────────────────────────────────────────

class TestHttpAuth : public testing::Test {
 public:
  void SetUp() override {
    serverConfig_.groups(0).set_network_type(Address::TCP);
    serverConfig_.groups(0).listener().set_listen_port(0);
    serverConfig_.groups(0).processor().set_http_auth_token("test-secret-token");
    server_ = std::make_unique<Server>(serverConfig_);
    server_->addSerdeService(std::make_unique<HttpEchoServiceImpl>());
    ASSERT_OK(server_->setup());
    ASSERT_OK(server_->start());

    auto addr = server_->groups().front()->addressList().front();
    serverPort_ = addr.port;
    serverIp_ = addr.ipStr();
  }

  void TearDown() override {
    if (server_) {
      server_->stopAndJoin();
    }
  }

 protected:
  Server::Config serverConfig_;
  std::unique_ptr<Server> server_;
  std::string serverIp_;
  uint16_t serverPort_ = 0;
};

TEST_F(TestHttpAuth, NoTokenReturns401) {
  TcpClient client;
  ASSERT_TRUE(client.connect(serverIp_, serverPort_));

  // Send request without Authorization header.
  auto httpReq = makeHttpPost("/Echo/echo", R"({"val":"hi"})", false);
  ASSERT_TRUE(client.sendAll(httpReq));

  auto response = client.recvAll();
  ASSERT_FALSE(response.empty());
  ASSERT_EQ(extractHttpStatus(response), 401);
}

TEST_F(TestHttpAuth, WrongTokenReturns401) {
  TcpClient client;
  ASSERT_TRUE(client.connect(serverIp_, serverPort_));

  auto httpReq = makeHttpPost("/Echo/echo", R"({"val":"hi"})", false, "Bearer wrong-token");
  ASSERT_TRUE(client.sendAll(httpReq));

  auto response = client.recvAll();
  ASSERT_FALSE(response.empty());
  ASSERT_EQ(extractHttpStatus(response), 401);
}

TEST_F(TestHttpAuth, CorrectTokenSucceeds) {
  TcpClient client;
  ASSERT_TRUE(client.connect(serverIp_, serverPort_));

  auto httpReq = makeHttpPost("/Echo/echo", R"({"val":"hi"})", false, "Bearer test-secret-token");
  ASSERT_TRUE(client.sendAll(httpReq));

  auto response = client.recvAll();
  ASSERT_FALSE(response.empty());
  ASSERT_EQ(extractHttpStatus(response), 200);

  auto body = extractHttpBody(response);
  auto envelope = folly::parseJson(body);
  ASSERT_TRUE(envelope.count("value"));
  ASSERT_FALSE(envelope.count("error"));
}

TEST_F(TestHttpAuth, UnsupportedMethodPreservesAuthAndLogsTarget) {
  ScopedHttpLogCapture logs("src.common.net.Processor.h");
  for (const bool authorized : {false, true}) {
    SCOPED_TRACE(authorized);
    TcpClient client;
    ASSERT_TRUE(client.connect(serverIp_, serverPort_));
    const std::string auth = authorized ? "Authorization: Bearer test-secret-token\r\n" : "";
    ASSERT_TRUE(client.sendAll("GET /target HTTP/1.1\r\nConnection: close\r\n" + auth + "\r\n"));
    const auto response = client.recvAll();
    ASSERT_EQ(extractHttpStatus(response), authorized ? 405 : 401) << response;

    const auto failures = logs.matching("status 405");
    if (!authorized) {
      EXPECT_TRUE(failures.empty());
      continue;
    }
    ASSERT_EQ(failures.size(), 1);
    EXPECT_EQ(failures.front().getLevel(), folly::LogLevel::WARN);
    const auto &message = failures.front().getMessage();
    EXPECT_NE(message.find(client.localAddress()), std::string::npos);
    EXPECT_NE(message.find("method \"GET\""), std::string::npos);
    EXPECT_NE(message.find("path \"/target\""), std::string::npos);
    EXPECT_EQ(message.find("test-secret-token"), std::string::npos);
  }
}

TEST_F(TestHttpAuth, MalformedAuthHeaderReturns401) {
  TcpClient client;
  ASSERT_TRUE(client.connect(serverIp_, serverPort_));

  // Send "Basic" instead of "Bearer"
  auto httpReq = makeHttpPost("/Echo/echo", R"({"val":"hi"})", false, "Basic test-secret-token");
  ASSERT_TRUE(client.sendAll(httpReq));

  auto response = client.recvAll();
  ASSERT_FALSE(response.empty());
  ASSERT_EQ(extractHttpStatus(response), 401);
}

// ── HTTP access-control tests ────────────────────────────────────────
// The server listens on loopback (Address::LOCAL) and the whitelist grants
// 127.0.0.0/8 read-only access, so every request below runs as an ro peer.

class TestHttpAccessControl : public testing::Test {
 public:
  void SetUp() override {
    std::ofstream out(aclFile_.path().string(), std::ios::trunc);
    out << "ro = [\"127.0.0.0/8\"]\n";
    out.close();

    serverConfig_.groups(0).set_network_type(Address::LOCAL);
    serverConfig_.groups(0).listener().set_listen_port(0);
    serverConfig_.groups(0).processor().set_http_auth_token("");
    serverConfig_.groups(0).processor().set_http_access_level("admin");
    auto &acl = serverConfig_.groups(0).processor().access_control();
    acl.set_enable(true);
    acl.set_file(aclFile_.path().string());

    server_ = std::make_unique<Server>(serverConfig_);
    server_->addSerdeService(std::make_unique<HttpEchoServiceImpl>());
    server_->addSerdeService(std::make_unique<DynEchoServiceImpl>());
    ASSERT_OK(server_->setup());
    ASSERT_OK(server_->start());

    auto addr = server_->groups().front()->addressList().front();
    serverPort_ = addr.port;
    serverIp_ = addr.ipStr();
  }

  void TearDown() override {
    if (server_) {
      server_->stopAndJoin();
    }
  }

 protected:
  folly::test::TemporaryFile aclFile_;
  Server::Config serverConfig_;
  std::unique_ptr<Server> server_;
  std::string serverIp_;
  uint16_t serverPort_ = 0;
};

TEST_F(TestHttpAccessControl, ReadMethodAllowed) {
  TcpClient client;
  ASSERT_TRUE(client.connect(serverIp_, serverPort_));

  auto httpReq = makeHttpPost("/Echo/echo", R"({"val":"hi"})", false);
  ASSERT_TRUE(client.sendAll(httpReq));

  auto response = client.recvAll();
  ASSERT_FALSE(response.empty());
  ASSERT_EQ(extractHttpStatus(response), 200);
  auto envelope = folly::parseJson(extractHttpBody(response));
  ASSERT_TRUE(envelope.count("value"));
}

TEST_F(TestHttpAccessControl, StaticWriteDeniedReturns403) {
  TcpClient client;
  ASSERT_TRUE(client.connect(serverIp_, serverPort_));

  // fail(3) is not in any method list and defaults to Write: rejected for the ro peer
  // before the handler runs, with the status code name in the HttpErrorBody.
  auto httpReq = makeHttpPost("/Echo/fail", R"({"val":"hi"})", false);
  ASSERT_TRUE(client.sendAll(httpReq));

  auto response = client.recvAll();
  ASSERT_FALSE(response.empty());
  ASSERT_EQ(extractHttpStatus(response), 403);
  auto body = folly::parseJson(extractHttpBody(response));
  ASSERT_TRUE(body["error"].getString().find("ReadOnlyMode") != std::string::npos);
}

TEST_F(TestHttpAccessControl, DynamicReadAllowed) {
  TcpClient client;
  ASSERT_TRUE(client.connect(serverIp_, serverPort_));

  auto httpReq = makeHttpPost("/DynEcho/dyn", R"({"val":"read"})", false);
  ASSERT_TRUE(client.sendAll(httpReq));

  auto response = client.recvAll();
  ASSERT_FALSE(response.empty());
  ASSERT_EQ(extractHttpStatus(response), 200);
  auto envelope = folly::parseJson(extractHttpBody(response));
  ASSERT_TRUE(envelope.count("value"));
}

TEST_F(TestHttpAccessControl, DynamicWriteDeniedReturns403) {
  TcpClient client;
  ASSERT_TRUE(client.connect(serverIp_, serverPort_));

  // The denial is decided inside the HTTP handler (after deserialization) and must
  // still surface as HTTP 403, not a 200 whose body carries the error.
  auto httpReq = makeHttpPost("/DynEcho/dyn", R"({"val":"write"})", false);
  ASSERT_TRUE(client.sendAll(httpReq));

  auto response = client.recvAll();
  ASSERT_FALSE(response.empty());
  ASSERT_EQ(extractHttpStatus(response), 403);

  // The body is still the serialized error Result, so serde-JSON clients keep parsing
  // the same envelope as before.
  auto envelope = folly::parseJson(extractHttpBody(response));
  ASSERT_FALSE(envelope.count("value"));
  ASSERT_TRUE(envelope.count("error"));
  ASSERT_EQ(envelope["error"]["code"].getInt(), StatusCode::kReadOnlyMode);
}

TEST_F(TestHttpAccessControl, HttpAndPeerPermissionMatrix) {
  auto request = [&](const std::string &path, const std::string &value) {
    TcpClient client;
    EXPECT_TRUE(client.connect(serverIp_, serverPort_));
    EXPECT_TRUE(client.sendAll(makeHttpPost(path, fmt::format(R"({{"val":"{}"}})", value), false)));
    return client.recvAll();
  };
  auto &config = serverConfig_.groups(0).processor();
  // Distinct paths avoid depending on filesystem mtime granularity between cases.
  folly::test::TemporaryDirectory aclDir;
  for (const std::string peer : {"ro", "rw", "admin", "denied"}) {
    SCOPED_TRACE(peer);
    const auto path = (aclDir.path() / peer).string();
    {
      std::ofstream out(path, std::ios::trunc);
      out << (peer == "denied" ? "ro = []\n" : fmt::format("{} = [\"127.0.0.0/8\"]\n", peer));
    }
    ASSERT_TRUE(config.access_control().set_file(path));
    ASSERT_OK(server_->groups().front()->accessControl().reload());
    for (const std::string level : {"ro", "rw", "admin"}) {
      SCOPED_TRACE(level);
      ASSERT_OK(config.atomicallyUpdate(std::string_view{fmt::format("http_access_level = '{}'", level)}, true));
      const bool canRead = peer != "denied";
      const bool canWrite = canRead && peer != "ro" && level != "ro";
      const bool canAdmin = peer == "admin" && level == "admin";
      EXPECT_EQ(extractHttpStatus(request("/Echo/echo", "read")), canRead ? 200 : 403);
      EXPECT_EQ(extractHttpStatus(request("/Echo/fail", "write")), canWrite ? 200 : 403);
      EXPECT_EQ(extractHttpStatus(request("/Echo/adminOp", "admin")), canAdmin ? 200 : 403);
      EXPECT_EQ(extractHttpStatus(request("/DynEcho/dyn", "read")), canRead ? 200 : 403);
      EXPECT_EQ(extractHttpStatus(request("/DynEcho/dyn", "write")), canWrite ? 200 : 403);
      EXPECT_EQ(extractHttpStatus(request("/DynEcho/dyn", "admin")), canAdmin ? 200 : 403);
    }
  }
}

}  // namespace
}  // namespace hf3fs::net::test
