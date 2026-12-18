#include "HybridKvEngine.h"

#include <cmath>
#include <folly/Random.h>
#include <folly/logging/xlog.h>
#include <set>
#include <string>

#include "FDBContext.h"
#include "FDBKVEngine.h"
#include "HybridKvEngineConfig.h"
#include "common/kv/mem/MemKVEngine.h"
#include "common/monitor/Recorder.h"

namespace hf3fs::kv {
namespace {
std::mutex gBusynessNamesMutex;
std::set<std::string, std::less<>> gBusynessNames;  // Names of live reporters.
}  // namespace

class HybridKvEngine::BusynessReporter {
 public:
  static std::unique_ptr<BusynessReporter> create(std::string_view name, const std::vector<FDBDatabase *> &dbs) {
    if (name.empty()) return nullptr;
    {
      std::lock_guard lock(gBusynessNamesMutex);
      if (!gBusynessNames.emplace(name).second) {
        XLOGF(WARN, "FDB network busyness of engine {} is not reported: the name is already in use", name);
        return nullptr;
      }
    }
    return std::unique_ptr<BusynessReporter>(new BusynessReporter(name, dbs));
  }

  ~BusynessReporter() {
    recorders_.clear();
    std::lock_guard lock(gBusynessNamesMutex);
    gBusynessNames.erase(name_);
  }

 private:
  BusynessReporter(std::string_view name, const std::vector<FDBDatabase *> &dbs)
      : name_(name) {
    recorders_.reserve(dbs.size());
    for (size_t i = 0; i < dbs.size(); ++i) {
      auto tag = monitor::TagSet::create(monitor::TagKey::kTag, name_);
      tag.addTag(monitor::TagKey::kInstance, std::to_string(i));
      auto &recorder = recorders_.emplace_back(
          std::make_unique<monitor::LambdaRecorder>("fdb.network_busyness", std::move(tag), /*reportZero=*/true));
      recorder->setLambda(
          [db = dbs[i]]() -> int64_t { return std::llround(fdb_database_get_main_thread_busyness(db) * 1000); });
    }
  }

  std::string name_;
  std::vector<std::unique_ptr<monitor::LambdaRecorder>> recorders_;
};

HybridKvEngine::HybridKvEngine() = default;
HybridKvEngine::~HybridKvEngine() = default;

std::shared_ptr<HybridKvEngine> HybridKvEngine::fromMem() {
  std::shared_ptr<HybridKvEngine> p(new HybridKvEngine);
  p->kvEngines_.push_back(std::make_unique<kv::MemKVEngine>());
  return p;
}

std::shared_ptr<HybridKvEngine> HybridKvEngine::fromFdb(const kv::fdb::FDBConfig &config, std::string_view name) {
  std::shared_ptr<HybridKvEngine> p(new HybridKvEngine);
  p->fdbContext_ = kv::fdb::FDBContext::create(config);
  p->kvEngines_.reserve(p->fdbContext_->maxDbCount());
  std::vector<FDBDatabase *> dbs;
  dbs.reserve(p->fdbContext_->maxDbCount());
  for (auto i = 0; i < p->fdbContext_->maxDbCount(); ++i) {
    auto db = p->fdbContext_->getDB();
    dbs.push_back(db);
    p->kvEngines_.push_back(std::make_unique<kv::FDBKVEngine>(std::move(db)));
  }
  p->busynessReporter_ = BusynessReporter::create(name, dbs);
  return p;
}

std::shared_ptr<HybridKvEngine> HybridKvEngine::from(bool useMemKV,
                                                     const kv::fdb::FDBConfig &config,
                                                     std::string_view name) {
  if (useMemKV) return fromMem();
  return fromFdb(config, name);
}

std::shared_ptr<HybridKvEngine> HybridKvEngine::from(const HybridKvEngineConfig &config, std::string_view name) {
  return from(config.use_memkv(), config.fdb(), name);
}

HybridKvEngine::SelectedConfig HybridKvEngine::selectConfig(const HybridKvEngineConfig &config,
                                                            bool useMemKV,
                                                            const kv::fdb::FDBConfig &fdbConfig) {
  if (config.use_memkv() || !config.fdb().clusterFile().empty()) {
    return {config.use_memkv(), config.fdb(), true};
  }
  return {useMemKV, fdbConfig, false};
}

std::shared_ptr<HybridKvEngine> HybridKvEngine::from(const HybridKvEngineConfig &config,
                                                     bool useMemKV,
                                                     const kv::fdb::FDBConfig &fdbConfig,
                                                     std::string_view name) {
  const auto selected = selectConfig(config, useMemKV, fdbConfig);
  XLOGF(INFO,
        "KV configuration source={}, backend={}, clusterFile source={}; FDB settings are not merged",
        selected.fromKvEngine ? "kv_engine" : "top-level",
        selected.useMemKV ? "MemKV" : "FDB",
        selected.useMemKV ? "unused" : (selected.fromKvEngine ? "kv_engine.fdb.clusterFile" : "fdb.clusterFile"));
  return from(selected.useMemKV, selected.fdb, name);
}

kv::IKVEngine &HybridKvEngine::controlEngine() {
  if (!fdbContext_) return *kvEngines_.front();
  std::call_once(controlInit_,
                 [this] { controlEngine_ = std::make_unique<kv::FDBKVEngine>(fdbContext_->getControlDB()); });
  return *controlEngine_;
}

kv::IKVEngine &HybridKvEngine::pick() const {
  assert(!kvEngines_.empty());
  auto idx = folly::Random::rand32() % kvEngines_.size();
  return *kvEngines_[idx];
}

std::unique_ptr<kv::IReadOnlyTransaction> HybridKvEngine::createReadonlyTransaction() {
  return pick().createReadonlyTransaction();
}

std::unique_ptr<kv::IReadWriteTransaction> HybridKvEngine::createReadWriteTransaction() {
  return pick().createReadWriteTransaction();
}
}  // namespace hf3fs::kv
