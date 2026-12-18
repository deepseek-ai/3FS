#pragma once

#include "client/cli/common/Dispatcher.h"
#include "common/utils/Coroutine.h"
namespace hf3fs::client::cli {

class Dispatcher;
CoTryTask<void> registerBalancedAllocatorHandler(Dispatcher &dispatcher);

}  // namespace hf3fs::client::cli