#pragma once

#include <mutex>
#include <string_view>

#include "common/kv/IKVEngine.h"

namespace hf3fs::kv::fdb {
struct FDBConfig;
class FDBContext;
}  // namespace hf3fs::kv::fdb

namespace hf3fs::kv {
struct HybridKvEngineConfig;
// A non-empty `name` reports the FDB network thread busyness behind each business DB as
// `fdb.network_busyness` (per mille, from fdb_database_get_main_thread_busyness), tagged
// tag=<name> and instance=<DB index>. The N business DBs are created consecutively and FDB
// binds databases to client threads round-robin, so the N series cover every client thread
// of the process. Each value is the larger of that client thread and the local `fdb_net`
// thread, and only the local thread before the DB connects. All engines share these threads,
// so one named engine per process is enough. Callers keep names unique among live engines; a
// name already in use logs a warning and that engine does not report. Unnamed and MemKV
// engines never report.
class HybridKvEngine : public kv::IKVEngine {
 public:
  static std::shared_ptr<HybridKvEngine> fromMem();
  static std::shared_ptr<HybridKvEngine> fromFdb(const kv::fdb::FDBConfig &config, std::string_view name = {});
  static std::shared_ptr<HybridKvEngine> from(bool useMemKV,
                                              const kv::fdb::FDBConfig &config,
                                              std::string_view name = {});
  static std::shared_ptr<HybridKvEngine> from(const HybridKvEngineConfig &config, std::string_view name = {});

  struct SelectedConfig {
    bool useMemKV;
    const kv::fdb::FDBConfig &fdb;
    bool fromKvEngine;
  };

  // The returned FDB reference borrows from one of the input configurations.
  static SelectedConfig selectConfig(const HybridKvEngineConfig &config,
                                     bool useMemKV,
                                     const kv::fdb::FDBConfig &fdbConfig);

  // Use `config` when it enables MemKV or specifies an FDB cluster file.
  // Otherwise fall back to `useMemKV` and `fdbConfig`; FDB settings are not merged.
  static std::shared_ptr<HybridKvEngine> from(const HybridKvEngineConfig &config,
                                              bool useMemKV,
                                              const kv::fdb::FDBConfig &fdbConfig,
                                              std::string_view name = {});

  // config contains:
  // 1. use_memkv (fallback mode)
  // 2. fdb (fallback mode)
  // 3. kv_engine (new)
  static std::shared_ptr<HybridKvEngine> fromSuperConfig(const auto &cfg, std::string_view name = {}) {
    return from(cfg.kv_engine(), cfg.use_memkv(), cfg.fdb(), name);
  }

  ~HybridKvEngine();

  // Lazily adds one safe FDB handle after the business handles, sharing their
  // context but never entering the random business pool. MemKV returns its
  // existing engine so control and business transactions see the same data.
  // The returned reference remains valid for this HybridKvEngine's lifetime.
  kv::IKVEngine &controlEngine();

  std::unique_ptr<kv::IReadOnlyTransaction> createReadonlyTransaction() override;
  std::unique_ptr<kv::IReadWriteTransaction> createReadWriteTransaction() override;

 private:
  HybridKvEngine();

  kv::IKVEngine &pick() const;

  std::shared_ptr<kv::fdb::FDBContext> fdbContext_;
  std::vector<std::unique_ptr<kv::IKVEngine>> kvEngines_;
  std::once_flag controlInit_;
  std::unique_ptr<kv::IKVEngine> controlEngine_;
  // Declared last so its recorders stop reading the DBs before the engines are destroyed.
  class BusynessReporter;
  std::unique_ptr<BusynessReporter> busynessReporter_;
};

}  // namespace hf3fs::kv
