#pragma once

#include "common/utils/Coroutine.h"

namespace hf3fs::client::cli {
class Dispatcher;
// Inspect, pad and move meta GC queues; moves also support legacy GC-Node-* directories.
CoTryTask<void> registerGcQueueHandlers(Dispatcher &dispatcher);
}  // namespace hf3fs::client::cli
