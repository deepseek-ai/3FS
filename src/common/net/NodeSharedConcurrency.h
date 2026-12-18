#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <sys/types.h>

#include "common/utils/FdWrapper.h"
#include "common/utils/Path.h"
#include "common/utils/Result.h"

namespace hf3fs::net {

// One in-flight count for clients sharing a local directory on a host or inside one container.
// Each acquisition uses its caller's current threshold. A successful acquisition must be
// released once by the acquiring process. The kernel recovers outstanding permits on exit.
class NodeSharedConcurrency {
 public:
  static Result<std::shared_ptr<NodeSharedConcurrency>> open(const Path &directory);

  ~NodeSharedConcurrency();
  Result<bool> tryAcquire(uint32_t callerLimit);
  Result<Void> release();

 private:
  NodeSharedConcurrency(int semid, FdWrapper directory, FdWrapper membership);

  int semid_;
  pid_t pid_;
  FdWrapper directory_;
  FdWrapper membership_;
  std::atomic<uint32_t> held_{};
};

}  // namespace hf3fs::net
