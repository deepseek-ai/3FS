#pragma once

#include <folly/Function.h>
#include <folly/Synchronized.h>

#include "common/kv/mem/MemKVEngine.h"
#include "tests/meta/UntrackedTestTransaction.h"

namespace hf3fs::meta::server {

// Interleave one real metadata operation with GC between pages or around an inode deletion commit.
class GcInterleaveEngine : public kv::MemKVEngine {
 public:
  enum class Point { AfterRead, AfterReadCommit, BeforeClear, AfterClearCommit };
  using Callback = folly::Function<CoTryTask<void>()>;
  void setHook(Point point, std::string key, Callback callback) {
    *hook_.wlock() = Hook{point, std::move(key), std::move(callback)};
  }
  std::unique_ptr<kv::IReadWriteTransaction> createReadWriteTransaction() override {
    return std::make_unique<tests::UntrackedTestTransaction<Transaction>>(*this);
  }

 private:
  struct Hook {
    Point point = Point::AfterReadCommit;
    std::string key;
    Callback callback;
  };
  folly::Synchronized<Hook> hook_;
  class Transaction : public kv::MemTransaction {
   public:
    explicit Transaction(GcInterleaveEngine &engine)
        : MemTransaction(engine.getKV()),
          engine_(engine) {}
    CoTryTask<std::optional<String>> get(std::string_view key) override {
      auto result = co_await MemTransaction::get(key);
      auto callback = engine_.hook_.withWLock([&](auto &hook) -> Callback {
        if (hook.point == Point::AfterRead && hook.key == key) return std::move(hook.callback);
        return {};
      });
      if (callback) CO_RETURN_ON_ERROR(co_await callback());
      if (engine_.hook_.withRLock([&](const auto &hook) {
            return hook.callback && hook.point == Point::AfterReadCommit && hook.key == key;
          }))
        selected_ = true;
      co_return result;
    }
    CoTryTask<void> clear(std::string_view key) override {
      if (engine_.hook_.withRLock([&](const auto &hook) {
            return hook.callback && hook.point == Point::AfterClearCommit && hook.key == key;
          }))
        selected_ = true;
      auto callback = engine_.hook_.withWLock([&](auto &hook) -> Callback {
        if (hook.point == Point::BeforeClear && hook.key == key) return std::move(hook.callback);
        return {};
      });
      if (callback) CO_RETURN_ON_ERROR(co_await callback());
      co_return co_await MemTransaction::clear(key);
    }
    CoTryTask<void> commit() override {
      CO_RETURN_ON_ERROR(co_await MemTransaction::commit());
      if (selected_) {
        auto callback = engine_.hook_.withWLock([](auto &hook) { return std::move(hook.callback); });
        if (callback) CO_RETURN_ON_ERROR(co_await callback());
      }
      co_return Void{};
    }
    void reset() override {
      MemTransaction::reset();
      selected_ = false;
    }

   private:
    GcInterleaveEngine &engine_;
    bool selected_ = false;
  };
};

// Return an ambiguous result after durably deleting a selected source task.
class GcCommitUnknownEngine : public kv::MemKVEngine {
 public:
  folly::Synchronized<std::string> failClear;
  std::unique_ptr<kv::IReadWriteTransaction> createReadWriteTransaction() override {
    return std::make_unique<tests::UntrackedTestTransaction<Transaction>>(*this);
  }

 private:
  class Transaction : public kv::MemTransaction {
   public:
    explicit Transaction(GcCommitUnknownEngine &engine)
        : MemTransaction(engine.getKV()),
          engine_(engine) {}
    CoTryTask<void> clear(std::string_view key) override {
      fail_ |= engine_.failClear.withRLock([&](const auto &value) { return !value.empty() && value == key; });
      co_return co_await MemTransaction::clear(key);
    }
    CoTryTask<void> commit() override {
      CO_RETURN_ON_ERROR(co_await MemTransaction::commit());
      if (fail_ && engine_.failClear.withWLock([](auto &value) { return !std::exchange(value, {}).empty(); })) {
        co_return makeError(TransactionCode::kMaybeCommitted);
      }
      co_return Void{};
    }
    void reset() override {
      MemTransaction::reset();
      fail_ = false;
    }

   private:
    GcCommitUnknownEngine &engine_;
    bool fail_ = false;
  };
};

}  // namespace hf3fs::meta::server
