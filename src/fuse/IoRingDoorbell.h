#pragma once

#include <folly/File.h>
#include <map>
#include <memory>
#include <mutex>
#include <sys/types.h>
#include <unordered_map>
#include <utility>

#include "common/utils/Result.h"

namespace hf3fs::fuse {
// The doorbells of io rings registered by fd. A client library makes one pipe
// per process and mount and names it in every ring registration; it writes a
// byte to it when it submits IOs or frees CQ slots, in place of posting the
// /dev/shm submit semaphore. The daemon opens the pipe's read end once (rings of
// the same pipe share it), waits on all doorbells with epoll and scans the rings
// once per ring of a doorbell, as it does per post of the semaphore. A pipe
// stays attached while a ring using it lives.
class IoRingDoorbells {
 public:
  class Doorbell;

  Result<Void> init();

  // adopts `pipe`, a read end of the pipe with identity (dev, ino); `shared`
  // tells whether a ring already attached the same pipe
  Result<std::shared_ptr<Doorbell>> attach(folly::File pipe, dev_t dev, ino_t ino, bool &shared);

  // waits up to timeoutMs (-1 for no limit) for a doorbell to ring or for
  // wake(), drains the rung doorbells; returns how many times they rang
  size_t wait(int timeoutMs);
  // ends the current or next wait()
  void wake();

  size_t attached() const;

 private:
  struct State;
  std::shared_ptr<State> state_;
};
}  // namespace hf3fs::fuse
