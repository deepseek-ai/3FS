#pragma once

#include "common/serde/Serde.h"
#include "common/utils/Coroutine.h"

namespace hf3fs::client::cli {

class Dispatcher;
CoTryTask<void> registerMigrateFilesHandler(Dispatcher &dispatcher);
}  // namespace hf3fs::client::cli