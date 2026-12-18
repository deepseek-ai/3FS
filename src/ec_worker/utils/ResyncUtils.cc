#include "ResyncUtils.h"

#include <algorithm>
#include <chrono>
#include <fmt/format.h>
#include <folly/Likely.h>
#include <folly/Synchronized.h>
#include <folly/experimental/coro/AsyncGenerator.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/Collect.h>
#include <folly/experimental/coro/CurrentExecutor.h>
#include <folly/experimental/coro/Invoke.h>
#include <folly/futures/Future.h>
#include <folly/init/Init.h>
#include <folly/logging/xlog.h>
#include <iterator>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "common/kv/ITransaction.h"
#include "common/kv/KeyPrefix.h"
#include "common/kv/WithTransaction.h"
#include "common/logging/LogInit.h"
#include "common/utils/Coroutine.h"
#include "common/utils/ExponentialBackoffRetry.h"
#include "common/utils/Result.h"
#include "ec_worker/protocol/Constants.h"
#include "fbs/storage/Common.h"
#include "fdb/FDB.h"
#include "fdb/FDBKVEngine.h"
#include "fdb/FDBRetryStrategy.h"

namespace hf3fs::ec_worker::server {
namespace {
flat::ChainId getChainIdFromKey(const hf3fs::String &key, std::string_view prefix) {
  return flat::ChainId(std::stoull(key.substr(prefix.size())));
}
}  // namespace

ResyncUtils::ResyncUtils(Options options, std::shared_ptr<kv::IKVEngine> kvEngine)
    : options_(options),
      kvEngine_(kvEngine) {
  if (!kvEngine && options_.fdbClusterFile.empty()) {
    throw std::runtime_error("Should set kvEngine or fdb cluster file");
  }

  createKVEngine();
}

ResyncUtils::~ResyncUtils() {
  if (fdbNetwork_) {
    kv::fdb::DB::stopNetwork();
    fdbNetwork_->join();
  }
}

void ResyncUtils::createKVEngine() {
  if (kvEngine_) {
    return;
  }

  kv::fdb::DB::selectAPIVersion(FDB_API_VERSION);
  auto error = kv::fdb::DB::setupNetwork();
  if (error) {
    throw std::runtime_error(fmt::format("Failed to setup fdb network, error {}", kv::fdb::DB::errorMsg(error)));
  }
  fdbNetwork_ = std::jthread([&]() { kv::fdb::DB::runNetwork(); });
  kvEngine_ = std::make_shared<kv::FDBKVEngine>(kv::fdb::DB(options_.fdbClusterFile, true /* readonly */));
}

CoTryTask<std::vector<std::pair<flat::ChainId, ResyncChainStatus>>> ResyncUtils::listResync() {
  // The full status prefix can be large (one key per chain), so split the scan across
  // multiple transactions to avoid hitting the FDB transaction time limit.
  auto result = co_await kv::listByPrefixMultiTxn(*kvEngine_, kResyncStatusPrefix, {}, options_.retryStrategy);
  CO_RETURN_ON_ERROR(result);
  auto vec = result.value();

  std::vector<std::pair<flat::ChainId, ResyncChainStatus>> res;
  for (auto &kv : vec) {
    auto chainId = getChainIdFromKey(kv.key, kResyncStatusPrefix);
    auto status = ResyncChainStatus::unpackFrom(kv.value);
    CO_RETURN_ON_ERROR(status);
    res.push_back(std::make_pair(chainId, status.value()));
  }

  co_return res;
}

CoTryTask<std::vector<flat::ChainId>> ResyncUtils::listActiveResync() {
  auto txn = kvEngine_->createReadonlyTransaction();

  auto result =
      co_await kv::WithTransaction(options_.retryStrategy)
          .run(std::move(txn),
               [&](kv::IReadOnlyTransaction &txn) -> CoTryTask<std::vector<kv::IReadOnlyTransaction::KeyValue>> {
                 co_return co_await kv::TransactionHelper::listByPrefix(txn, kResyncActivePrefix, {});
               });
  CO_RETURN_ON_ERROR(result);

  std::vector<flat::ChainId> res;
  for (auto &kv : result.value()) {
    res.push_back(getChainIdFromKey(kv.key, kResyncActivePrefix));
  }

  co_return res;
}

CoTryTask<std::optional<ResyncChainStatus>> ResyncUtils::getResync(flat::ChainId chainId) {
  auto txn = kvEngine_->createReadonlyTransaction();

  auto result = co_await kv::WithTransaction(options_.retryStrategy)
                    .run(std::move(txn), [&](kv::IReadOnlyTransaction &txn) -> CoTryTask<std::optional<String>> {
                      co_return co_await txn.get(getResyncStatusKey(chainId));
                    });
  CO_RETURN_ON_ERROR(result);
  auto ret = result.value();

  auto status = ResyncChainStatus::unpackFrom(ret);
  CO_RETURN_ON_ERROR(status);
  if (!status.value()) {
    co_return std::nullopt;
  }
  co_return status.value().value();
}
}  // namespace hf3fs::ec_worker::server