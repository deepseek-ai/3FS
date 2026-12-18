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

#include <fmt/format.h>
#include <folly/io/async/AsyncServerSocket.h>
#include <folly/io/async/AsyncSocket.h>
#include <iostream>
#include <sys/stat.h>

#include "common/utils/Path.h"
#include "common/utils/Result.h"
#include "common/utils/StringUtils.h"
#include "common/utils/Uuid.h"

namespace {
enum StateEnum { STATE_WAITING, STATE_SUCCEEDED, STATE_FAILED };

typedef std::function<void()> VoidCallback;

class WriteCallback : public folly::AsyncTransport::WriteCallback {
 public:
  WriteCallback()
      : exception(folly::AsyncSocketException::UNKNOWN, "none") {}

  void writeSuccess() noexcept override {
    if (successCallback) {
      successCallback();
    }
  }

  void writeErr(size_t nBytesWritten, const folly::AsyncSocketException &ex) noexcept override {
    (void)nBytesWritten;
    exception = ex;
    if (errorCallback) {
      errorCallback();
    }
  }

  folly::AsyncSocketException exception;
  VoidCallback successCallback;
  VoidCallback errorCallback;
};

class AcceptCallback : public folly::AsyncServerSocket::AcceptCallback {
 public:
  using Base = folly::AsyncServerSocket::AcceptCallback;

  explicit AcceptCallback(folly::EventBase *evb)
      : eventBase_(evb) {}

  void connectionAccepted(folly::NetworkSocket fd,
                          const folly::SocketAddress &clientAddr,
                          AcceptInfo /*info*/) noexcept final {
    // Get peer credentials
    struct ucred cred;
    socklen_t len = sizeof(struct ucred);
    int result = getsockopt(fd.toFd(), SOL_SOCKET, SO_PEERCRED, &cred, &len);
    if (result == -1) {
      perror("getsockopt");
      return;
    }

    auto uuid = hf3fs::Uuid::random();

    std::cout << "Client connected. UID: " << cred.uid << " GID: " << cred.gid
              << " Generated Uuid: " << uuid.toHexString() << std::endl;

    auto socket = folly::AsyncSocket::newSocket(eventBase_, fd, &clientAddr);
    WriteCallback wcb;
    socket->write(&wcb, uuid.data, sizeof(uuid.data));
    socket->close();
  }

  void acceptError(folly::exception_wrapper /*ew*/) noexcept final {}

 private:
  folly::EventBase *eventBase_;
};

class ConnCallback : public folly::AsyncSocket::ConnectCallback {
 public:
  ConnCallback()
      : state(STATE_WAITING),
        exception(folly::AsyncSocketException::UNKNOWN, "none") {}

  void connectSuccess() noexcept override {
    state = STATE_SUCCEEDED;
    if (successCallback) {
      successCallback();
    }
  }

  void connectErr(const folly::AsyncSocketException &ex) noexcept override {
    state = STATE_FAILED;
    exception = ex;
    if (errorCallback) {
      errorCallback();
    }
  }

  StateEnum state;
  folly::AsyncSocketException exception;
  VoidCallback successCallback;
  VoidCallback errorCallback;
};

class MySocketHandler : public folly::AsyncReader::ReadCallback {
 public:
  explicit MySocketHandler(folly::EventBase *evb)
      : eventBase_(evb) {}

  void getReadBuffer(void **bufReturn, size_t *lenReturn) override {
    *bufReturn = readBuffer_;
    *lenReturn = sizeof(readBuffer_);
  }

  void readDataAvailable(size_t len) noexcept override {
    if (len == sizeof(hf3fs::Uuid::data)) {
      hf3fs::Uuid uuid;
      ::memcpy(uuid.data, readBuffer_, len);
      std::cout << "Received uuid: " << uuid.toHexString() << std::endl;
    } else {
      std::cout << "Received unknown data (hex): " << hf3fs::toHexString(std::string_view(readBuffer_, len))
                << std::endl;
    }
    eventBase_->terminateLoopSoon();
  }

  void readEOF() noexcept override {
    std::cout << "Connection closed by server." << std::endl;
    eventBase_->terminateLoopSoon();
  }

  void readErr(const folly::AsyncSocketException &ex) noexcept override {
    std::cerr << "Read error: " << ex.what() << std::endl;
    eventBase_->terminateLoopSoon();
  }

 private:
  folly::EventBase *eventBase_;
  char readBuffer_[1024];
};

hf3fs::Result<bool> isSocketFileOpenedByOthers(const hf3fs::Path &path) {
  if (path.string().size() > sizeof(::sockaddr_un::sun_path) - 1) {
    return MAKE_ERROR_F(hf3fs::StatusCode::kInvalidArg, "Path too long");
  }

  const char *socketPath = path.c_str();

  auto sockfd = ::socket(AF_UNIX, SOCK_STREAM, 0);
  if (sockfd == -1) {
    return MAKE_ERROR_F(hf3fs::StatusCode::kIOError, "Create socket failed: {}", std::strerror(errno));
  }

  sockaddr_un remote;
  remote.sun_family = AF_UNIX;
  ::strncpy(remote.sun_path, socketPath, sizeof(remote.sun_path) - 1);

  if (::connect(sockfd, (struct sockaddr *)&remote, sizeof(sockaddr_un)) == -1) {
    fmt::print("Probe result: {} {}\n", errno, ::strerror(errno));
    return false;
  }
  return true;
}
}  // namespace

int main(int argc, char **argv) {
  if (argc != 2) {
    fmt::print(stderr, "Usage: {} [server | client]\n", argv[0]);
    return 1;
  }
  std::string_view role(argv[1]);
  static const hf3fs::Path path = "/dev/shm/unix_socket_demo";
  if (role == "server") {
    auto res = isSocketFileOpenedByOthers(path);
    if (res.hasError()) {
      fmt::print(stderr, "Error when stat {}: {}\n", path, res.error());
      return 1;
    }
    if (*res) {
      fmt::print(stderr, "Unix socket file is used by others: {}\n", path);
      return 1;
    }

    folly::EventBase eventBase;
    auto socket = folly::AsyncServerSocket::newSocket(&eventBase);

    boost::filesystem::remove(path);
    socket->bind(folly::SocketAddress::makeFromPath(path.string()));
    socket->listen(5);
    std::cout << "Listening on Unix domain socket." << std::endl;

    AcceptCallback callback(&eventBase);
    socket->addAcceptCallback(&callback, nullptr);
    socket->startAccepting();

    eventBase.loop();
  } else if (role == "client") {
    folly::EventBase eventBase;
    auto socket = folly::AsyncSocket::newSocket(&eventBase);
    socket->connect(nullptr, folly::SocketAddress::makeFromPath(path.string()));
    MySocketHandler handler(&eventBase);
    socket->setReadCB(&handler);
    eventBase.loop();
  } else {
    std::cerr << "Unknown server role: " << role << std::endl;
    return 1;
  }
  return 0;
}
