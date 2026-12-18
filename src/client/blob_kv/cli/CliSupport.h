#pragma once

#include <atomic>
#include <functional>
#include <string_view>

#include "client/blob_kv/TableCatalog.h"
#include "client/blob_kv/internal/Runtime.h"

// Shared by the BlobKV command-line programs (maintenance CLI and service, user tool); not linked into the SDK.
namespace hf3fs::blob_kv::cli {

inline constexpr uint64_t kCatalogTimeoutUs = 30'000'000;

// Set by SIGINT/SIGTERM once installStopHandlers() ran. Only the maintenance programs install it: their passes merge
// stats on the way out. The user tool keeps the default action; an interrupted dump leaves .tmp files a rerun
// overwrites.
std::atomic<bool> &stopRequested();
void installStopHandlers();

Result<TableRecord> openTable(internal::Runtime &runtime, std::string_view name);

// Visits every Catalog table in listing order (grouped by key chain, not sorted) and stops at the first error the
// visitor or the listing returns; a visitor honoring stopRequested() ends the walk by returning kInterrupted.
Result<Void> forEachTable(internal::Runtime &runtime,
                          uint32_t listConcurrency,
                          const std::function<Result<Void>(const TableRecord &)> &visit);

}  // namespace hf3fs::blob_kv::cli
