#pragma once

#include <functional>
#include <memory>

#include "common/kv/IKVEngine.h"

namespace hf3fs::net {
class Client;
}  // namespace hf3fs::net

namespace hf3fs::meta::server {

// Write-side cache registration for tools that mutate INOD/DENT outside MetaStore.
// Refresh permits before each transaction attempt.
// Finish and destroy all returned transactions,
// then await stop() on both success and failure before destroying this object. stop()
// waits for in-flight commits and their foreground finish.
class MetadataWriter {
 public:
  using ClientGetter = std::function<std::shared_ptr<net::Client>()>;

  // controlEngine must provide fresh, safe read versions. clientGetter is called lazily
  // only when the cache directory requires RPC registration or cleanup.
  MetadataWriter(std::shared_ptr<kv::IKVEngine> engine,
                 std::shared_ptr<kv::IKVEngine> controlEngine,
                 ClientGetter clientGetter);
  ~MetadataWriter();

  CoTryTask<void> refresh();
  std::unique_ptr<kv::IReadWriteTransaction> createTransaction();
  CoTask<void> stop();

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace hf3fs::meta::server
