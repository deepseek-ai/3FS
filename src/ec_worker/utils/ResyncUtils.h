#pragma once

#include <algorithm>
#include <cmath>
#include <exception>
#include <fmt/core.h>
#include <folly/CancellationToken.h>
#include <folly/Function.h>
#include <folly/MPMCQueue.h>
#include <folly/concurrency/UnboundedQueue.h>
#include <folly/executors/CPUThreadPoolExecutor.h>
#include <folly/experimental/coro/BoundedQueue.h>
#include <folly/futures/Future.h>
#include <memory>
#include <optional>
#include <stdexcept>
#include <vector>

#include "common/kv/IKVEngine.h"
#include "common/kv/ITransaction.h"
#include "common/kv/KeyPrefix.h"
#include "common/utils/ConfigBase.h"
#include "common/utils/Coroutine.h"
#include "common/utils/Duration.h"
#include "common/utils/Result.h"
#include "ec_worker/protocol/Constants.h"
#include "ec_worker/service/EcWorkerData.h"
#include "fbs/storage/Common.h"
#include "fdb/FDBRetryStrategy.h"

namespace hf3fs::ec_worker::server {
class ResyncUtils {
 public:
  struct Options {
    std::string fdbClusterFile;
    kv::FDBRetryStrategy retryStrategy;
  };

  ResyncUtils(Options options, std::shared_ptr<kv::IKVEngine> kvEngine = {});
  ~ResyncUtils();

  CoTryTask<std::vector<std::pair<flat::ChainId, ResyncChainStatus>>> listResync();
  // List chain ids currently in a non-NORMAL (resyncing) state via the small active index
  // prefix, avoiding a full scan of the status prefix.
  CoTryTask<std::vector<flat::ChainId>> listActiveResync();
  CoTryTask<std::optional<ResyncChainStatus>> getResync(flat::ChainId chainId);

 private:
  void createKVEngine();

  Options options_;
  std::optional<std::jthread> fdbNetwork_;
  std::shared_ptr<kv::IKVEngine> kvEngine_;
};
}  // namespace hf3fs::ec_worker::server