#include "client/blob_kv/cli/CliSupport.h"

#include <csignal>

namespace hf3fs::blob_kv::cli {
namespace {

std::atomic<bool> stopFlag{false};
static_assert(std::atomic<bool>::is_always_lock_free);

void stop(int) { stopFlag.store(true, std::memory_order_relaxed); }

}  // namespace

std::atomic<bool> &stopRequested() { return stopFlag; }

void installStopHandlers() {
  std::signal(SIGINT, stop);
  std::signal(SIGTERM, stop);
}

Result<TableRecord> openTable(internal::Runtime &runtime, std::string_view name) {
  TableCatalog catalog(runtime.client().keyStore());
  return runtime.run(catalog.open(name, Client::makeUserInfo(), Deadline::fromTimeout(kCatalogTimeoutUs)));
}

Result<Void> forEachTable(internal::Runtime &runtime,
                          uint32_t listConcurrency,
                          const std::function<Result<Void>(const TableRecord &)> &visit) {
  TableCatalog catalog(runtime.client().keyStore());
  const auto onCorrupt = [](const ChunkId &key, const Status &error) {
    fmt::print(stderr, "Skipping unreadable Catalog entry {}: {}\n", key, error);
  };
  std::string cursor;
  do {
    auto page = runtime.run(catalog.list(cursor,
                                         kMaxCatalogPageSize,
                                         listConcurrency,
                                         Client::makeUserInfo(),
                                         Deadline::fromTimeout(kCatalogTimeoutUs),
                                         onCorrupt));
    RETURN_ON_ERROR(page);
    for (const auto &table : page->tables) RETURN_ON_ERROR(visit(table));
    cursor = std::move(page->next);
  } while (!cursor.empty());
  return Void{};
}

}  // namespace hf3fs::blob_kv::cli
