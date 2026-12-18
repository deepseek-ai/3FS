#pragma once
#include "common/utils/Coroutine.h"
namespace hf3fs::client::cli {
class Dispatcher;
// argv[0] is acl-probe. Folly must be initialized by the caller.
int runAclProbe(int argc, char **argv);
CoTryTask<void> registerAclProbeHandler(Dispatcher &dispatcher);
}  // namespace hf3fs::client::cli
