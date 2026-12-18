#include "meta/event/Scan.h"

#include <chrono>
#include <fmt/format.h>
#include <folly/experimental/coro/Sleep.h>
#include <folly/logging/xlog.h>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "common/kv/ITransaction.h"
#include "common/kv/KeyPrefix.h"
#include "common/logging/LogInit.h"
#include "common/utils/Coroutine.h"
#include "common/utils/ExponentialBackoffRetry.h"
#include "common/utils/Result.h"
#include "fdb/FDB.h"
#include "fdb/FDBKVEngine.h"
#include "meta/store/DirEntry.h"
#include "meta/store/Inode.h"

namespace hf3fs::meta::server {

static ExponentialBackoffRetry createBackoff(const MetaScan::Options &options) {
  return ExponentialBackoffRetry(std::chrono::milliseconds((int)(options.backoff_min_wait * 1000)),
                                 std::chrono::milliseconds((int)(options.backoff_max_wait * 1000)),
                                 std::chrono::milliseconds((int)(options.backoff_total_wait * 1000)));
}

MetaScan::MetaScan(Options options, std::shared_ptr<kv::IKVEngine> kvEngine)
    : options_(options),
      kvEngine_(kvEngine) {
  if (!kvEngine && options_.fdb_cluster_file.empty()) {
    throw std::runtime_error("Should set kvEngine or fdb cluster file");
  }
  if (!options_.logging.empty()) {
    XLOGF(INFO, "Setup log: {}", options_.logging);
    logging::initOrDie(options_.logging);
  }

  createKVEngine();
}

MetaScan::~MetaScan() {
  if (fdbNetwork_) {
    kv::fdb::DB::stopNetwork();
    fdbNetwork_->join();
  }
}

void MetaScan::createKVEngine() {
  if (kvEngine_) {
    return;
  }

  kv::fdb::DB::selectAPIVersion(FDB_API_VERSION);
  auto error = kv::fdb::DB::setupNetwork();
  if (error) {
    throw std::runtime_error(fmt::format("Failed to setup fdb network, error {}", kv::fdb::DB::errorMsg(error)));
  }
  fdbNetwork_ = std::jthread([&]() { kv::fdb::DB::runNetwork(); });

  kv::fdb::DB db(options_.fdb_cluster_file, true /* readonly */);
  if (!db) {
    throw std::runtime_error(fmt::format("Failed to create fdb database with cluster file '{}', error: {}",
                                         options_.fdb_cluster_file,
                                         kv::fdb::DB::errorMsg(db.error())));
  }
  kvEngine_ = std::make_shared<kv::FDBKVEngine>(std::move(db));
}

ScanCursor<Inode> MetaScan::inodeCursor(size_t shard) {
  return ScanCursor<Inode>(kvEngine_, options_, kv::toStr(kv::KeyPrefix::Inode), shard);
}

ScanCursor<DirEntry> MetaScan::dirEntryCursor(size_t shard) {
  return ScanCursor<DirEntry>(kvEngine_, options_, kv::toStr(kv::KeyPrefix::Dentry), shard);
}

template <typename T>
ScanCursor<T>::ScanCursor(std::shared_ptr<kv::IKVEngine> kvEngine,
                          MetaScan::Options options,
                          std::string_view prefix,
                          size_t shard)
    : options_(std::move(options)),
      kvEngine_(std::move(kvEngine)),
      shard_(shard) {
  XLOGF_IF(FATAL, shard >= MetaScan::kNumShards, "shard {} out of range [0, {})", shard, MetaScan::kNumShards);
  range_.begin = std::string(prefix) + (char)shard;
  range_.end = shard + 1 < MetaScan::kNumShards ? std::string(prefix) + (char)(shard + 1)
                                                : kv::TransactionHelper::prefixListEndKey(prefix);
}

template <typename T>
CoTryTask<kv::IReadOnlyTransaction::GetRangeResult> ScanCursor<T>::KeyRange::snapshotGetRange(
    kv::IReadOnlyTransaction &txn,
    int32_t limit) {
  XLOGF(DBG, "MetaScan snapshotGetRange {}", describe());
  auto result = co_await txn.snapshotGetRange({begin, true}, {end, false}, limit);
  CO_RETURN_ON_ERROR(result);
  hasMore = result->hasMore;
  if (!result->kvs.empty()) {
    begin = kv::TransactionHelper::keyAfter(result->kvs.rbegin()->key);
  }
  co_return result;
}

template <typename T>
CoTryTask<std::vector<T>> ScanCursor<T>::next() {
  if (!txn_) {
    txn_ = kvEngine_->createReadonlyTransaction();
    txnCreateTime_ = RelativeTime::now();
  }

  while (range_.hasMore) {
    auto retry = createBackoff(options_);
    std::vector<T> items;
    while (true) {
      // todo: tune FDB transaction get range mode
      auto result = co_await range_.snapshotGetRange(*txn_, options_.items_per_getrange);

      // handle error
      if (result.hasError()) {
        stats_.retries++;
        auto wait = retry.getWaitTime();
        if (wait.count() == 0) {
          XLOGF(ERR, "Failed to get range {} after retry {}ms", range_.describe(), retry.getElapsedTime().count());
          CO_RETURN_ERROR(result);
        }
        if (result.error().code() == TransactionCode::kTooOld) {
          txnCreateTime_ = RelativeTime::now();
          txn_->reset();
        }
        co_await folly::coro::sleep(wait);
        continue;
      }

      // deserialize and continue
      stats_.rounds++;
      items.reserve(result->kvs.size());
      for (auto [key, value] : result->kvs) {
        auto unpacked = T::newUnpacked(key, value);
        if (unpacked.hasError()) {
          // todo: maybe should return error here, or give caller a statistic data?
          XLOGF(FATAL, "Failed to deserialize key {:02x}, value {:02x}", fmt::join(key, ""), fmt::join(value, ""));
        } else {
          items.emplace_back(std::move(*unpacked));
        }
      }

      // reset transaction to avoid transaction too old
      if (RelativeTime::now() - txnCreateTime_ > std::chrono::seconds(3)) {
        txnCreateTime_ = RelativeTime::now();
        txn_->reset();
      }
      break;
    }

    total_ += items.size();
    if (!range_.hasMore) {
      XLOGF(INFO, "MetaScan finished shard {} of range {}, found {} kvs", shard_, range_.describe(), total_);
    }
    if (!items.empty()) {
      co_return items;
    }
  }

  co_return std::vector<T>{};
}

template class ScanCursor<Inode>;
template class ScanCursor<DirEntry>;

}  // namespace hf3fs::meta::server
