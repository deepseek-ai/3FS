#include "FuseSessionLoop.h"

#include <csignal>
#include <folly/ScopeGuard.h>
#include <folly/logging/xlog.h>

#define FUSE_USE_VERSION 312
#include <fuse_lowlevel.h>

#include "common/app/Thread.h"

namespace hf3fs::fuse {

bool installFuseSignalHandlers(fuse_session *session) {
  if (!Thread::blockInterruptSignals()) {
    XLOG(ERR, "Failed to block FUSE shutdown signals");
    return false;
  }

  // folly::init() installs a fatal SIGTERM handler. libfuse only replaces
  // SIG_DFL, so hand SIGTERM over while it is still blocked, including any
  // stop request that arrived during application initialization.
  if (std::signal(SIGTERM, SIG_DFL) == SIG_ERR) {
    XLOG(ERR, "Failed to reset the SIGTERM handler for FUSE");
    return false;
  }
  return fuse_set_signal_handlers(session) == 0;
}

int runFuseSessionLoop(fuse_session *session, fuse_loop_config *config, bool singlethread) {
  SCOPE_EXIT {
    // Keep further stop requests from terminating the process between handler
    // removal, session destruction, and FuseApplication::stop().
    Thread::blockInterruptSignals();
  };

  if (!Thread::unblockInterruptSignals()) {
    XLOG(ERR, "Failed to unblock FUSE shutdown signals");
    return 1;
  }

  const int ret = singlethread ? fuse_session_loop(session) : fuse_session_loop_mt(session, config);
  // libfuse returns the positive signal number for an orderly signal exit.
  return ret == 0 || ret == SIGINT || ret == SIGTERM || ret == SIGHUP ? 0 : 1;
}

}  // namespace hf3fs::fuse
