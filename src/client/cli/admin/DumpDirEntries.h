#pragma once

#include <cstdint>
#include <string>

#include "common/utils/Coroutine.h"
#include "common/utils/Result.h"

namespace hf3fs::client::cli {

CoTryTask<Void> dumpDirEntriesFromFdb(const std::string fdbClusterFile,
                                      const uint32_t numEntriesPerDir,
                                      const std::string dentryDir,
                                      const uint32_t threads,
                                      const uint64_t maxDentriesPerShard,
                                      const bool full = false);

class Dispatcher;
CoTryTask<void> registerDumpDirEntriesHandler(Dispatcher &dispatcher);
}  // namespace hf3fs::client::cli
