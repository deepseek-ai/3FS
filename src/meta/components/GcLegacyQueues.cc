#include "GcLegacyQueues.h"

#include <algorithm>
#include <charconv>
#include <folly/String.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <limits>
#include <scn/scan/scan.h>
#include <set>

#include "GcManager.h"
#include "GcQueues.h"
#include "InodeIdAllocator.h"
#include "meta/store/Inode.h"

namespace hf3fs::meta::server {
namespace {

bool isCorruption(const Status &error) {
  return error.code() == MetaCode::kInconsistent || error.code() == StatusCode::kDataCorruption;
}

Result<Void> validatePersistedEntry(const DirEntry &entry) {
  auto valid = entry.valid();
  if (!valid) {
    return makeError(
        MetaCode::kInconsistent,
        fmt::format("invalid persisted legacy GC entry {}/{}: {}", entry.parent, entry.name, valid.error()));
  }
  return Void{};
}

bool parseUint(std::string_view text, uint32_t &value) {
  auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), value);
  return ec == std::errc{} && end == text.data() + text.size();
}

}  // namespace

Result<std::pair<UtcTime, InodeId>> GcLegacyQueues::parseEntry(std::string_view entry) {
  char prefix;
  uint64_t timestamp;
  uint64_t inode;
  auto ret = scn::scan(entry, "{}-{}-{:i}", prefix, timestamp, inode);
  if (!ret) return makeError(StatusCode::kInvalidArg);
  return std::pair<UtcTime, InodeId>{UtcTime::fromMicroseconds(timestamp), InodeId(inode)};
}

std::optional<flat::NodeId> GcLegacyQueues::owner(std::string_view name) {
  constexpr std::string_view prefix = "GC-Node-";
  if (!name.starts_with(prefix)) return std::nullopt;
  name.remove_prefix(prefix.size());
  auto dot = name.find('.');
  uint32_t node = 0, shard = 0;  // the shard index only validates the name
  if (!parseUint(name.substr(0, dot), node) || (dot != name.npos && !parseUint(name.substr(dot + 1), shard))) {
    return std::nullopt;
  }
  return flat::NodeId(node);
}

CoTryTask<DirEntry> GcLegacyQueues::open(IReadWriteTransaction &txn,
                                         std::string_view name,
                                         InodeIdAllocator *allocator) {
  const auto node = owner(name);
  if (!node || !*node) co_return makeError(StatusCode::kInvalidArg, "invalid legacy GC directory name");
  auto entry = co_await DirEntry::load(txn, InodeId::gcRoot(), name);
  CO_RETURN_ON_ERROR(entry);
  if (*entry) {
    CO_RETURN_ON_ERROR(validatePersistedEntry(**entry));
    if (!(**entry).isDirectory() || (**entry).id.isTreeRoot()) {
      co_return makeError(MetaCode::kInconsistent, fmt::format("{} is not a legacy GC queue directory", name));
    }
    auto inode = co_await (**entry).loadInode(txn);
    CO_RETURN_ON_ERROR(inode);
    if (inode->isBlobDir() || inode->nlink != 1 || inode->asDirectory().parent != InodeId::gcRoot() ||
        (!inode->asDirectory().name.empty() && inode->asDirectory().name != name)) {
      co_return makeError(MetaCode::kInconsistent, fmt::format("{} is not a live legacy GC queue directory", name));
    }
    co_return std::move(**entry);
  }
  if (!allocator) co_return makeError(MetaCode::kNotFound, fmt::format("legacy GC directory {} does not exist", name));
  auto root = co_await Inode::load(txn, InodeId::gcRoot());
  CO_RETURN_ON_ERROR(root);
  if (!*root || !(**root).isDirectory() || (**root).isBlobDir() || (**root).nlink != 1) {
    co_return makeError(MetaCode::kInconsistent, "legacy GC root is not a live ordinary directory");
  }
  auto id = co_await allocator->allocate();
  CO_RETURN_ON_ERROR(id);
  if (id->isTreeRoot()) co_return makeError(MetaCode::kInconsistent, "invalid allocated legacy GC directory inode");
  auto existing = co_await Inode::load(txn, *id);
  CO_RETURN_ON_ERROR(existing);
  if (*existing) co_return makeError(MetaCode::kInconsistent, "allocated legacy GC directory inode already exists");
  auto inode = Inode::newDirectory(*id, InodeId::gcRoot(), std::string(name), Acl::gcRoot(), Layout(), UtcTime::now());
  auto directory = DirEntry::newDirectory(InodeId::gcRoot(), std::string(name), *id, inode.acl);
  CO_RETURN_ON_ERROR(co_await inode.store(txn));
  CO_RETURN_ON_ERROR(co_await directory.store(txn));
  co_return directory;
}

CoTryTask<IReadOnlyTransaction::GetRangeResult> GcLegacyQueues::listRaw(IReadOnlyTransaction &txn,
                                                                        const DirEntry &source,
                                                                        size_t limit,
                                                                        std::string_view after) {
  CO_RETURN_ON_ERROR(source.valid());
  const auto node = owner(source.name);
  if (!limit || !node || !*node || source.parent != InodeId::gcRoot() || !source.isDirectory() ||
      source.id.isTreeRoot()) {
    co_return makeError(StatusCode::kInvalidArg, "invalid legacy GC source directory or scan limit");
  }
  const auto prefix = DirEntry::packKey(source.id, "");
  if (!after.empty() && !after.starts_with(prefix)) {
    co_return makeError(StatusCode::kInvalidArg, "legacy GC cursor does not belong to the selected directory");
  }
  const auto end = kv::TransactionHelper::prefixListEndKey(prefix);
  const auto count = static_cast<int32_t>(std::min<size_t>(limit, std::numeric_limits<int32_t>::max()));
  auto page =
      co_await txn.getRange({after.empty() ? std::string_view(prefix) : after, after.empty()}, {end, false}, count);
  CO_RETURN_ON_ERROR(page);
  if ((page->kvs.empty() && page->hasMore) || page->kvs.size() > size_t(count)) {
    co_return makeError(MetaCode::kInconsistent, "invalid legacy GC scan page");
  }
  co_return std::move(*page);
}

CoTryTask<flat::NodeId> GcLegacyQueues::checkIdentity(IReadWriteTransaction &txn, const DirEntry &expected) {
  CO_RETURN_ON_ERROR(expected.valid());
  const auto node = owner(expected.name);
  if (!node || !*node || expected.parent != InodeId::gcRoot() || !expected.isDirectory() || expected.id.isTreeRoot()) {
    co_return makeError(StatusCode::kInvalidArg, "invalid legacy GC directory");
  }
  auto current = co_await open(txn, expected.name);
  CO_RETURN_ON_ERROR(current);
  if (current->id != expected.id) {
    co_return makeError(MetaCode::kInconsistent,
                        fmt::format("legacy GC directory {} changed during migration", expected.name));
  }
  co_return *node;
}

CoTryTask<size_t> GcLegacyQueues::move(IReadWriteTransaction &txn,
                                       const DirEntry &source,
                                       std::span<const DirEntry> targets,
                                       size_t limit,
                                       size_t targetOffset) {
  if (targets.empty() || !limit)
    co_return makeError(StatusCode::kInvalidArg, "invalid legacy GC move targets or limit");
  auto sourceNode = co_await checkIdentity(txn, source);
  CO_RETURN_ON_ERROR(sourceNode);
  std::set<flat::NodeId> nodes{*sourceNode};
  std::set<InodeId> directories{source.id};
  for (const auto &target : targets) {
    auto node = co_await checkIdentity(txn, target);
    CO_RETURN_ON_ERROR(node);
    if (!nodes.insert(*node).second || !directories.insert(target.id).second) {
      co_return makeError(StatusCode::kInvalidArg, "legacy GC move queues must have distinct owners and inodes");
    }
  }

  const auto prefix = DirEntry::packKey(source.id, "");
  auto page = co_await listRaw(txn, source, std::min(limit, GcQueues::kMoveBatchSize));
  CO_RETURN_ON_ERROR(page);
  size_t moved = 0, bytes = 0, targetIndex = targetOffset % targets.size();
  for (const auto &record : page->kvs) {
    if (!record.key.starts_with(prefix)) {
      co_return makeError(MetaCode::kInconsistent, "invalid legacy GC move task prefix");
    }
    const auto size = 2 * record.key.size() + record.value.size() + 128;
    if (size > GcQueues::kMoveBatchBytes - bytes) {
      if (!moved) co_return makeError(StatusCode::kInvalidArg, "legacy GC task exceeds move batch byte limit");
      break;
    }
    const auto key = DirEntry::packKey(targets[targetIndex].id, record.key.substr(prefix.size()));
    auto existing = co_await txn.get(key);
    CO_RETURN_ON_ERROR(existing);
    if (*existing) {
      co_return makeError(MetaCode::kExists,
                          fmt::format("legacy GC destination key {} already exists", folly::hexlify(key)));
    }
    CO_RETURN_ON_ERROR(co_await txn.set(key, record.value));
    CO_RETURN_ON_ERROR(co_await txn.clear(record.key));
    bytes += size;
    ++moved;
    if (++targetIndex == targets.size()) targetIndex = 0;
  }
  co_return moved;
}

void GcLegacyQueues::start(CPUExecutorGroup &executor) {
  runner_ = std::make_unique<BackgroundRunner>(executor);
  runner_->start(
      "GcLegacyMigrate",
      [this]() -> CoTask<void> {
        if (!manager_.config_.gc().enable()) co_return;
        auto result = co_await migrate();
        // Corrupt metadata is already reported as DFATAL at the discovery/migration boundary.
        XLOGF_IF(ERR, !result && !isCorruption(result.error()), "GC legacy migration failed: {}", result.error());
      },
      [] { return 30_s; });
}

void GcLegacyQueues::stopAndJoin() {
  if (runner_) folly::coro::blockingWait(runner_->stopAll());
  runner_.reset();
}

CoTryTask<std::vector<DirEntry>> GcLegacyQueues::discover() {
  std::vector<DirEntry> directories;
  std::string cursor;
  const auto limit = manager_.config_.gc().scan_batch();
  while (!manager_.stop_ && manager_.config_.gc().enable()) {
    auto txn = manager_.kvEngine_->createReadonlyTransaction();
    auto page = co_await DirEntryList::snapshotLoad(*txn, InodeId::gcRoot(), cursor, limit);
    XLOGF_IF(DFATAL,
             !page && isCorruption(page.error()),
             "GC legacy discovery found corrupt metadata under {} after {}: {}",
             InodeId::gcRoot(),
             cursor,
             page.error());
    CO_RETURN_ON_ERROR(page);
    if (page->entries.empty()) break;
    cursor = page->entries.back().name;
    for (auto &entry : page->entries) {
      // Only migrate this node's directories, including historical shard 0. Ownership is not
      // inferred from routing information when a node has left the cluster.
      auto node = owner(entry.name);
      if (node && *node == manager_.nodeId_) directories.push_back(std::move(entry));
    }
    if (!page->more) break;
  }
  co_return directories;
}

CoTryTask<void> GcLegacyQueues::migrate() {
  auto directories = co_await discover();
  CO_RETURN_ON_ERROR(directories);
  // Keep draining while work remains, one page per directory per round. Drained or failed
  // directories leave this run; the next periodic discovery picks up late writes by old binaries.
  while (!directories->empty()) {
    for (auto it = directories->begin(); it != directories->end();) {
      if (manager_.stop_ || !manager_.config_.gc().enable()) co_return Void{};
      auto result = co_await migrateDirectory(*it);
      if (!result && !isCorruption(result.error())) {
        XLOGF(ERR, "GC legacy migration of {} failed: {}", it->name, result.error());
      }
      if (!result || *result) {
        it = directories->erase(it);
      } else {
        ++it;
      }
    }
  }
  co_return Void{};
}

CoTryTask<bool> GcLegacyQueues::migrateDirectory(const DirEntry &dir) {
  // Task names are opaque keys. Restart the delay in the new entry queue, including legacy batch
  // directories; their previous timestamp and lane are irrelevant.
  auto result = co_await manager_.runReadWrite([&](IReadWriteTransaction &txn) -> CoTryTask<bool> {
    // Discovery supplied persisted metadata, not a caller-provided CLI argument.
    CO_RETURN_ON_ERROR(validatePersistedEntry(dir));
    const auto node = owner(dir.name);
    if (!node || !*node || dir.parent != InodeId::gcRoot() || !dir.isDirectory() || dir.id.isTreeRoot()) {
      co_return makeError(MetaCode::kInconsistent, "invalid persisted legacy GC directory");
    }
    // Recheck discovery in this transaction, including conflicts against replacement or unlink.
    CO_RETURN_ON_ERROR(co_await checkIdentity(txn, dir));
    // One bounded transaction per page; a drained directory waits for the next discovery.
    auto page = co_await DirEntryList::snapshotLoad(
        txn,
        dir.id,
        "",
        std::min<size_t>(manager_.config_.gc().scan_batch(), manager_.config_.gc().transfer_batch_size()));
    CO_RETURN_ON_ERROR(page);
    if (page->entries.empty()) co_return true;
    size_t migrated = 0, bytes = 0;
    for (const auto &entry : page->entries) {
      // The snapshot already read this key at this transaction's version.
      CO_RETURN_ON_ERROR(co_await entry.addIntoReadConflict(txn));
      CO_RETURN_ON_ERROR(validatePersistedEntry(entry));
      // V1 removed the task entry and inode atomically. A dangling task is corruption, not
      // an ambiguous commit: preserve it for repair instead of inventing an executable task.
      auto inode = co_await entry.loadInode(txn);
      CO_RETURN_ON_ERROR(inode);
      // Account for source/target values and conflict keys; large recorded paths must not
      // turn a raised record limit into an oversized transaction. One record always advances.
      const auto size = 2 * entry.packKey().size() + 2 * serde::serialize(entry.data()).size() +
                        inode->packKey().size() + serde::serialize(inode->data()).size() + 256;
      if (migrated && size > GcConfig::kMaxTransferBatchBytes - std::min(bytes, GcConfig::kMaxTransferBatchBytes)) {
        co_return false;
      }
      bytes += size;
      ++migrated;
      // Older directory tasks recorded no user: fall back to the owner of the removed inode.
      auto info = entry.gcInfo.value_or(GcInfo{inode->acl.uid, Path()});
      CO_RETURN_ON_ERROR(co_await queues_.add(txn, *inode, std::move(info)));
      CO_RETURN_ON_ERROR(co_await txn.clear(entry.packKey()));
    }
    co_return !page->more;
  });
  // Dentry/inode inconsistencies and undecodable metadata are bugs, not ordinary storage
  // failures. Preserve the whole page for repair; do not skip a damaged task and continue.
  XLOGF_IF(DFATAL,
           !result && isCorruption(result.error()),
           "GC legacy migration found corrupt metadata in {} (inode {}): {}",
           dir.name,
           dir.id,
           result.error());
  co_return result;
}

}  // namespace hf3fs::meta::server
