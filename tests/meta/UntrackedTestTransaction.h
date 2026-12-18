#pragma once

#include <utility>

#include "common/kv/mem/MemKVEngine.h"
#include "fdb/FDBKVEngine.h"

namespace hf3fs::tests {

// Deliberate fixture/corruption writes in isolated test databases only. Never
// include this from production code: it bypasses the cache coherence protocol.
template <typename Base>
class UntrackedTestTransaction : public Base {
 public:
  using Base::Base;
  explicit UntrackedTestTransaction(Base &&base)
      : Base(std::move(base)) {}

  Result<Void> checkMetadataWrite() const override { return Void{}; }

 protected:
  Result<Void> beforeClearRange(std::string_view, std::string_view) override { return Void{}; }
};

class UntrackedTestMemKVEngine : public kv::MemKVEngine {
 public:
  std::unique_ptr<kv::IReadWriteTransaction> createReadWriteTransaction() override {
    return std::make_unique<UntrackedTestTransaction<kv::MemTransaction>>(getKV());
  }
};

class UntrackedTestFDBKVEngine : public kv::FDBKVEngine {
 public:
  using kv::FDBKVEngine::FDBKVEngine;
  std::unique_ptr<kv::IReadWriteTransaction> createReadWriteTransaction() override {
    auto base = kv::FDBKVEngine::createReadWriteTransaction();
    if (!base) return nullptr;
    return std::make_unique<UntrackedTestTransaction<kv::FDBTransaction>>(
        std::move(dynamic_cast<kv::FDBTransaction &>(*base)));
  }
};

}  // namespace hf3fs::tests
