#pragma once

#include <cstdint>
#include <string>

#include "common/utils/Coroutine.h"
#include "common/utils/Result.h"

namespace hf3fs::client::cli {

CoTryTask<Void> dumpInodesFromFdb(const std::string fdbClusterFile,
                                  const uint32_t numInodesPerFile,
                                  const std::string inodeDir,
                                  const bool dumpAllInodes = false,
                                  const uint32_t threads = 8,
                                  const uint64_t maxInodesPerShard = 0 /* 0 = unlimited */,
                                  const bool full = false);

class Dispatcher;
CoTryTask<void> registerDumpInodesHandler(Dispatcher &dispatcher);
}  // namespace hf3fs::client::cli
