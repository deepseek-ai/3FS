#pragma once

#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "common/utils/BackgroundRunner.h"
#include "meta/store/DirEntry.h"

namespace hf3fs::meta::server {

class GcManager;
class GcQueues;
class InodeIdAllocator;

// Pre-v2 GC queues: `GC-Node-<node>.<shard>` directories under InodeId::gcRoot() whose entries are
// named `<prefix>-<timestamp>-<inode>`. They are never executed; each node migrates its own
// directories (and only those, as the pre-v2 consumer did) into GcQueues in the background,
// restarting the delay from migration time. Directories of nodes that left the cluster are left
// alone. This class can be deleted once every cluster has drained its legacy directories.
class GcLegacyQueues {
 public:
  GcLegacyQueues(GcManager &manager, GcQueues &queues)
      : manager_(manager),
        queues_(queues) {}
  void start(CPUExecutorGroup &executor);
  void stopAndJoin();

  // Legacy entry names, still shown by `gc-list` until every legacy directory is drained.
  static Result<std::pair<UtcTime, InodeId>> parseEntry(std::string_view entry);

  // Owner node of a legacy directory name, or nullopt for any other name.
  static std::optional<flat::NodeId> owner(std::string_view name);
  // Load and validate a queue directory. An allocator permits creating a missing directory;
  // the caller must provide a metadata-tracked transaction and commit it.
  static CoTryTask<DirEntry> open(IReadWriteTransaction &txn,
                                  std::string_view name,
                                  InodeIdAllocator *allocator = nullptr);
  // One raw page without decoding task values or loading their inodes. `after` is a full key.
  // Open the source first; move() also rechecks its persisted identity before calling this.
  static CoTryTask<IReadOnlyTransaction::GetRangeResult> listRaw(IReadOnlyTransaction &txn,
                                                                 const DirEntry &source,
                                                                 size_t limit,
                                                                 std::string_view after = {});
  // Move one bounded raw page, changing only the DENT parent prefix. Queue identities are
  // rechecked in this transaction; task names, values and referenced inodes are untouched.
  // The caller commits the transaction and must not retry an ambiguous commit.
  static CoTryTask<size_t> move(IReadWriteTransaction &txn,
                                const DirEntry &source,
                                std::span<const DirEntry> targets,
                                size_t limit,
                                size_t targetOffset = 0);

 private:
  friend class TestGcLegacyQueues;
  static CoTryTask<flat::NodeId> checkIdentity(IReadWriteTransaction &txn, const DirEntry &expected);
  CoTryTask<std::vector<DirEntry>> discover();
  CoTryTask<void> migrate();
  CoTryTask<bool> migrateDirectory(const DirEntry &dir);

  GcManager &manager_;
  GcQueues &queues_;
  std::unique_ptr<BackgroundRunner> runner_;
};

}  // namespace hf3fs::meta::server
