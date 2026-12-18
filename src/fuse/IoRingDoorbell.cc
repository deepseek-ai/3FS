#include "fuse/IoRingDoorbell.h"

#include <cerrno>
#include <fmt/format.h>
#include <folly/logging/xlog.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include "common/utils/StatusCode.h"

namespace hf3fs::fuse {
namespace {
// epoll data of the wake eventfd; doorbells use ids from 1
constexpr uint64_t kWakeId = 0;
}  // namespace

struct IoRingDoorbells::State {
  folly::File epoll;
  folly::File wakeFd;

  struct Entry {
    int fd = -1;  // owned by the Doorbell
    std::pair<dev_t, ino_t> pipe;
    std::weak_ptr<Doorbell> handle;
  };
  mutable std::mutex mutex;
  uint64_t nextId = kWakeId + 1;
  std::unordered_map<uint64_t, Entry> entries;
  std::map<std::pair<dev_t, ino_t>, uint64_t> byPipe;
};

class IoRingDoorbells::Doorbell {
 public:
  Doorbell(std::shared_ptr<State> state, uint64_t id, folly::File pipe)
      : state_(std::move(state)),
        id_(id),
        pipe_(std::move(pipe)) {}
  // the entry goes first, under the lock wait() reads it with, so wait() never
  // reads a closed (or reused) fd; closing the only fd of the open file then
  // also drops it from the epoll set
  ~Doorbell() {
    std::lock_guard lock(state_->mutex);
    auto it = state_->entries.find(id_);
    if (it != state_->entries.end()) {
      auto pit = state_->byPipe.find(it->second.pipe);
      if (pit != state_->byPipe.end() && pit->second == id_) {
        state_->byPipe.erase(pit);
      }
      state_->entries.erase(it);
    }
  }

 private:
  std::shared_ptr<State> state_;
  uint64_t id_;
  folly::File pipe_;
};

Result<Void> IoRingDoorbells::init() {
  auto state = std::make_shared<State>();
  int ep = epoll_create1(EPOLL_CLOEXEC);
  if (ep < 0) {
    return makeError(StatusCode::kOSError, fmt::format("epoll_create1 failed: {}", strerror(errno)));
  }
  state->epoll = folly::File(ep, true);
  int wfd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
  if (wfd < 0) {
    return makeError(StatusCode::kOSError, fmt::format("eventfd failed: {}", strerror(errno)));
  }
  state->wakeFd = folly::File(wfd, true);
  struct epoll_event ev {};
  ev.events = EPOLLIN;
  ev.data.u64 = kWakeId;
  if (epoll_ctl(ep, EPOLL_CTL_ADD, wfd, &ev) < 0) {
    return makeError(StatusCode::kOSError, fmt::format("epoll_ctl failed: {}", strerror(errno)));
  }
  state_ = std::move(state);
  return Void{};
}

Result<std::shared_ptr<IoRingDoorbells::Doorbell>> IoRingDoorbells::attach(folly::File pipe,
                                                                           dev_t dev,
                                                                           ino_t ino,
                                                                           bool &shared) {
  std::lock_guard lock(state_->mutex);
  auto key = std::make_pair(dev, ino);
  if (auto pit = state_->byPipe.find(key); pit != state_->byPipe.end()) {
    if (auto handle = state_->entries.at(pit->second).handle.lock()) {
      shared = true;
      return handle;
    }
    // the last ring of this pipe is being destroyed: attach a fresh entry
  }

  auto id = state_->nextId++;
  struct epoll_event ev {};
  ev.events = EPOLLIN;
  ev.data.u64 = id;
  int fd = pipe.fd();
  if (epoll_ctl(state_->epoll.fd(), EPOLL_CTL_ADD, fd, &ev) < 0) {
    return makeError(StatusCode::kNotSupported, fmt::format("cannot watch ior doorbell: {}", strerror(errno)));
  }
  auto handle = std::make_shared<Doorbell>(state_, id, std::move(pipe));
  state_->entries[id] = State::Entry{fd, key, handle};
  state_->byPipe[key] = id;
  shared = false;
  return handle;
}

size_t IoRingDoorbells::wait(int timeoutMs) {
  struct epoll_event evs[64];
  int n = epoll_wait(state_->epoll.fd(), evs, std::size(evs), timeoutMs);
  if (n <= 0) {
    return 0;  // timeout or EINTR
  }

  size_t rings = 0;
  char buf[512];
  for (int i = 0; i < n; ++i) {
    if (evs[i].data.u64 == kWakeId) {
      uint64_t v;
      [[maybe_unused]] auto r = ::read(state_->wakeFd.fd(), &v, sizeof(v));
      continue;
    }
    std::lock_guard lock(state_->mutex);
    auto it = state_->entries.find(evs[i].data.u64);
    if (it == state_->entries.end()) {
      continue;  // detached after epoll_wait() returned
    }
    auto fd = it->second.fd;
    bool hangup = evs[i].events & (EPOLLHUP | EPOLLERR);
    while (true) {
      auto r = ::read(fd, buf, sizeof(buf));
      if (r > 0) {
        rings += r;
        continue;
      }
      if (r < 0 && errno == EINTR) {
        continue;
      }
      // EOF: every write end is closed, the client is gone. its rings are swept
      // when its iovs dir handle is released; stop watching so the hangup does
      // not keep the level-triggered epoll ready until then
      hangup |= r == 0;
      break;
    }
    if (hangup) {
      epoll_ctl(state_->epoll.fd(), EPOLL_CTL_DEL, fd, nullptr);
    }
  }
  return rings;
}

void IoRingDoorbells::wake() {
  uint64_t one = 1;
  [[maybe_unused]] auto r = ::write(state_->wakeFd.fd(), &one, sizeof(one));
}

size_t IoRingDoorbells::attached() const {
  std::lock_guard lock(state_->mutex);
  return state_->entries.size();
}
}  // namespace hf3fs::fuse
