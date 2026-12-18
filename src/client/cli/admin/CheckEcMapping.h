#pragma once

#include "common/utils/Coroutine.h"

namespace hf3fs::client::cli {
class Dispatcher;
CoTryTask<void> registerCheckEcMappingHandler(Dispatcher &dispatcher);
}  // namespace hf3fs::client::cli
