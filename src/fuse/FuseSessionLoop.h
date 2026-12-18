#pragma once

struct fuse_session;
struct fuse_loop_config;

namespace hf3fs::fuse {

// Install before mounting, leaving SIGINT/SIGTERM blocked until the loop runs.
// The caller must remove the handlers before destroying the session.
bool installFuseSignalHandlers(fuse_session *session);

// Requires installFuseSignalHandlers(). Returns a process exit status, leaving
// SIGINT/SIGTERM blocked during caller cleanup.
int runFuseSessionLoop(fuse_session *session, fuse_loop_config *config, bool singlethread);

}  // namespace hf3fs::fuse
