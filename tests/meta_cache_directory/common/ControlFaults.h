#pragma once

#include <algorithm>
#include <functional>
#include <memory>
#include <optional>
#include <utility>

#include "fdb/FDBTransaction.h"
#include "meta_cache_directory/common/ControlStore.h"

namespace hf3fs::meta_cache_directory::test {

// Tests arm faults around real FDB operations. Production has no operation tags
// or knowledge of these hooks.
class ControlFaults {
 public:
  explicit ControlFaults(uint32_t shard = 0)
      : controlKey_(ControlKeys::control(shard)) {}

  bool unavailable = false;
  bool loseCommitReply = false;
  bool replayLastRead = false;
  std::function<CoTask<void>()> afterControlRead;
  // Runs once after a fence write conflict range is declared, i.e. while a
  // barrier transaction is between its declaration and its commit.
  std::function<CoTask<void>()> afterFenceWrite;
  size_t commits = 0, readVersions = 0;
  ControlStore::TransactionFactory factory(kv::fdb::DB &db);

 private:
  friend class FaultTransaction;
  String controlKey_;
  std::optional<String> lastRead_;
};

class FaultTransaction final : public kv::FDBTransaction {
 public:
  FaultTransaction(kv::fdb::Transaction &&transaction, ControlFaults &faults)
      : kv::FDBTransaction(std::move(transaction)),
        faults_(faults) {}

  CoTryTask<int64_t> getReadVersion() override {
    ++faults_.readVersions;
    if (faults_.unavailable) co_return makeError(TransactionCode::kNetworkError);
    co_return co_await kv::FDBTransaction::getReadVersion();
  }
  CoTryTask<std::optional<String>> get(std::string_view key) override {
    const bool control = key == faults_.controlKey_;
    if (control && faults_.unavailable) co_return makeError(TransactionCode::kNetworkError);
    if (control && std::exchange(faults_.replayLastRead, false) && faults_.lastRead_) co_return faults_.lastRead_;
    auto value = co_await kv::FDBTransaction::get(key);
    CO_RETURN_ON_ERROR(value);
    if (control) {
      faults_.lastRead_ = *value;
      if (auto hook = std::exchange(faults_.afterControlRead, {})) co_await hook();
    }
    co_return value;
  }
  CoTryTask<void> addWriteConflictRange(std::string_view begin, std::string_view end) override {
    CO_RETURN_ON_ERROR(co_await kv::FDBTransaction::addWriteConflictRange(begin, end));
    if (auto hook = std::exchange(faults_.afterFenceWrite, {})) co_await hook();
    co_return Void{};
  }
  CoTryTask<GetRangeResult> snapshotGetRange(const KeySelector &begin, const KeySelector &end, int32_t limit) override {
    // Permit snapshots scan the control prefix; apply the same faults as the
    // per-shard point reads.
    if (faults_.unavailable) co_return makeError(TransactionCode::kNetworkError);
    auto result = co_await kv::FDBTransaction::snapshotGetRange(begin, end, limit);
    CO_RETURN_ON_ERROR(result);
    const bool replay = std::exchange(faults_.replayLastRead, false);
    auto it = std::find_if(result->kvs.begin(), result->kvs.end(), [&](const KeyValue &kv) {
      return kv.key == faults_.controlKey_;
    });
    if (it == result->kvs.end()) {
      faults_.lastRead_ = std::nullopt;
    } else if (replay && faults_.lastRead_) {
      it->value = *faults_.lastRead_;
    } else {
      faults_.lastRead_ = it->value;
    }
    if (auto hook = std::exchange(faults_.afterControlRead, {})) co_await hook();
    co_return std::move(result);
  }
  CoTryTask<void> commit() override {
    ++faults_.commits;
    CO_RETURN_ON_ERROR(co_await kv::FDBTransaction::commit());
    if (std::exchange(faults_.loseCommitReply, false)) co_return makeError(TransactionCode::kMaybeCommitted);
    co_return Void{};
  }

 private:
  ControlFaults &faults_;
};

inline ControlStore::TransactionFactory ControlFaults::factory(kv::fdb::DB &db) {
  return [this, &db]() -> std::unique_ptr<kv::IReadWriteTransaction> {
    return std::make_unique<FaultTransaction>(kv::fdb::Transaction(db), *this);
  };
}

}  // namespace hf3fs::meta_cache_directory::test
