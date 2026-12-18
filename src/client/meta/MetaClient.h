#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <string>

#include "common/app/ClientId.h"
#include "common/app/NodeId.h"
#include "common/utils/CPUExecutorGroup.h"
#include "common/utils/Coroutine.h"
#include "common/utils/Path.h"
#include "common/utils/UtcTime.h"
#include "common/utils/Uuid.h"
#include "fbs/meta/Common.h"
#include "fbs/meta/Service.h"

namespace hf3fs::meta::client {

using SessionId = hf3fs::Uuid;

// Client API options. Keep the wire request's existing fields for peer compatibility.
enum class SyncFlags : uint32_t {
  kNone = 0,
  kUpdateLength = 1u << 0,
  kDataOnly = 1u << 1,
  kTimeNeutral = 1u << 2,
  kAllowLazyEof = 1u << 3,
  kAll = 0x0f,
};
BOOST_BITMASK(SyncFlags)

class MetaClient;
struct SharedWriteLeaseState;

// One successful write open. Must be consumed by closeV2 before destroying the client.
// The remote session is shared; the unique_ptr owning this token represents one local open.
class WriteLease {
 public:
  WriteLease(const WriteLease &) = delete;
  WriteLease &operator=(const WriteLease &) = delete;

 private:
  friend class MetaClientImpl;
  WriteLease(MetaClient *owner, std::shared_ptr<SharedWriteLeaseState> state)
      : owner_(owner),
        state_(std::move(state)) {}
  MetaClient *owner_;
  std::shared_ptr<SharedWriteLeaseState> state_;
};

struct OpenResult {
  Inode inode;
  std::unique_ptr<WriteLease> lease{};
  bool needTruncate = false;
  std::optional<Uuid> exclusiveWriteToken;
};

class MetaClient {
 public:
  virtual ~MetaClient() = default;

  // Server-registered operations (capabilities, chown); the client does not interpret them.
  // No automatic replay: an extension may have non-idempotent side effects.
  virtual CoTryTask<JsonRsp> jsonRequest(const UserInfo &,
                                         std::string,
                                         bool,
                                         uint64_t,
                                         std::optional<InodeId> = std::nullopt) {
    co_return makeError(StatusCode::kNotSupported);
  }

  virtual void start(CPUExecutorGroup &exec) = 0;
  virtual void stop() = 0;

  virtual CoTryTask<UserInfo> authenticate(const UserInfo &userInfo) = 0;

  virtual CoTryTask<Inode> stat(const UserInfo &userInfo,
                                InodeId inodeId,
                                const std::optional<Path> &path,
                                bool followLastSymlink) = 0;

  virtual CoTryTask<std::vector<std::optional<Inode>>> batchStat(const UserInfo &userInfo,
                                                                 std::vector<InodeId> inodeIds) = 0;

  virtual CoTryTask<std::vector<Result<Inode>>> batchStatByPath(const UserInfo &userInfo,
                                                                std::vector<PathAt> paths,
                                                                bool followLastSymlink) = 0;

  virtual CoTryTask<StatFsRsp> statFs(const UserInfo &userInfo) = 0;

  virtual CoTryTask<Path> getRealPath(const UserInfo &userInfo,
                                      InodeId parent,
                                      const std::optional<Path> &path,
                                      bool absolute) = 0;

  // Optional output for client-side O_TRUNC: false until storage mutation starts;
  // true includes uncertain outcomes and partial writes. Open RPC failures leave it false.
  virtual CoTryTask<Inode> open(const UserInfo &userInfo,
                                InodeId inodeId,
                                const std::optional<Path> &path,
                                std::optional<SessionId> sessionId,
                                int flags,
                                bool *dataMayHaveChanged = nullptr) = 0;

  // FUSE-facing opens never truncate storage. openV2 accepts writable inode opens only.
  // Creates inherit the parent layout and seed inode reuse if absent; otherwise their session is independent.
  // The caller must finish needTruncate under its inode IO lock before exposing open success.
  // openV2 returns the inode as stored: the length of a lazy-EOF file is its anchor.
  // sessionless: open for writing without a Meta write session (Meta must allow it, see
  // allow_sessionless_write_open). The lease then belongs to this open alone and its close
  // publishes pending changes through CloseReq; GC, session pruning and the writer credential do not see it.
  virtual CoTryTask<OpenResult> openV2(const UserInfo &, InodeId, int, bool = false) {
    co_return makeError(StatusCode::kNotImplemented);
  }
  // clientTime: the caller's clock for the times of a new file, ignored if the name exists.
  // sessionless: as for openV2, for a writable create.
  virtual CoTryTask<OpenResult> createV2(const UserInfo &,
                                         InodeId,
                                         const Path &,
                                         Permission,
                                         int,
                                         std::optional<UtcTime> = std::nullopt,
                                         bool = false) {
    co_return makeError(StatusCode::kNotImplemented);
  }
  // Caller holds its inode IO lock exclusively through this call and local cache publication.
  // Use the inode/token from the current open/create result; no additional stat is issued.
  // A real token only completes the open's zero-length truncate. The zero UUID, for any
  // length, claims that the caller is the only writer (Meta's trust_zero_write_token).
  // mtime is the caller's write time for this truncate; without it meta stamps its own clock.
  virtual CoTryTask<Inode> truncate(const UserInfo &,
                                    const Inode &,
                                    uint64_t,
                                    std::optional<Uuid> = std::nullopt,
                                    bool * = nullptr,
                                    std::optional<UtcTime> = std::nullopt) {
    co_return makeError(StatusCode::kNotImplemented);
  }

  // timeNeutral: preserve mtime; update ctime only if the committed length changes (see SyncReq).
  // A close that fails with an ErrorHandling::retryable error is handed to the background closer
  // without the length update, write time, hint and timeNeutral: it only ends the session, and the
  // caller must commit the length and write time itself. Best-effort atime is retained.
  virtual CoTryTask<Inode> closeV2(const UserInfo &,
                                   std::unique_ptr<WriteLease>,
                                   bool,
                                   std::optional<UtcTime>,
                                   std::optional<UtcTime>,
                                   std::optional<VersionedLength> = std::nullopt,
                                   bool = false) {
    co_return makeError(StatusCode::kNotImplemented);
  }

  virtual CoTryTask<Inode> close(const UserInfo &userInfo,
                                 InodeId inodeId,
                                 std::optional<SessionId> sessionId,
                                 bool read,
                                 bool written) = 0;
  virtual CoTryTask<Inode> close(const UserInfo &userInfo,
                                 InodeId inodeId,
                                 std::optional<SessionId> sessionId,
                                 bool updateLength,
                                 const std::optional<UtcTime> atime,
                                 const std::optional<UtcTime> mtime,
                                 std::optional<VersionedLength> hint = std::nullopt,
                                 bool timeNeutral = false) = 0;

  virtual CoTryTask<Inode> setPermission(const UserInfo &userInfo,
                                         InodeId parent,
                                         const std::optional<Path> &path,
                                         bool followLastSymlink,
                                         std::optional<Uid> uid,
                                         std::optional<Gid> gid,
                                         std::optional<Permission> perm,
                                         std::optional<IFlags> iflags = std::nullopt) = 0;

  virtual CoTryTask<Inode> setIFlags(const UserInfo &userInfo, InodeId inode, IFlags iflags) = 0;

  // clientTime: the operation clock for NOW fields and ctime; meta takes it only from the owner
  // or root of a regular file, independently of explicit atime/mtime values.
  virtual CoTryTask<Inode> utimes(const UserInfo &userInfo,
                                  InodeId inodeId,
                                  const std::optional<Path> &path,
                                  bool followLastSymlink,
                                  std::optional<UtcTime> atime,
                                  std::optional<UtcTime> mtime,
                                  std::optional<UtcTime> clientTime = std::nullopt) = 0;

  // On failure, identifies the inode whose client-side O_TRUNC may have changed
  // data. Cleared on success and failures before data modification; no path lookup
  // is needed to invalidate that inode's local hint, even if its name has changed.
  virtual CoTryTask<Inode> create(const UserInfo &userInfo,
                                  InodeId parent,
                                  const Path &path,
                                  std::optional<SessionId> sessionId,
                                  Permission perm,
                                  int flags,
                                  std::optional<Layout> layout = std::nullopt,
                                  std::optional<InodeId> *possiblyModifiedInode = nullptr) = 0;

  // blobDir creates the leaf directory as a blob directory. NOTE: old meta servers
  // silently ignore the field (see MkdirsReq). Upgrade all meta servers before
  // enabling blob directory creation on clients.
  virtual CoTryTask<Inode> mkdirs(const UserInfo &userInfo,
                                  InodeId parent,
                                  const Path &path,
                                  Permission perm,
                                  bool recursive,
                                  std::optional<Layout> layout = std::nullopt,
                                  bool blobDir = false) = 0;

  virtual CoTryTask<Inode> symlink(const UserInfo &userInfo, InodeId parent, const Path &path, const Path &target) = 0;

  // Create a FIFO or Unix domain socket. Meta servers older than this RPC reject it.
  virtual CoTryTask<Inode> mknod(const UserInfo &userInfo,
                                 InodeId parent,
                                 const Path &path,
                                 Permission perm,
                                 Special::Kind kind) = 0;

  // remove without check inode type
  virtual CoTryTask<void> remove(const UserInfo &userInfo,
                                 InodeId parent,
                                 const std::optional<Path> &path,
                                 bool recursive) = 0;

  // only remove directory
  virtual CoTryTask<void> rmdir(const UserInfo &userInfo,
                                InodeId parent,
                                const std::optional<Path> &path,
                                bool recursive) = 0;

  // unlink file
  virtual CoTryTask<void> unlink(const UserInfo &userInfo, InodeId parent, const Path &path) = 0;

  virtual CoTryTask<Inode> rename(const UserInfo &userInfo,
                                  InodeId srcParent,
                                  const Path &src,
                                  InodeId dstParent,
                                  const Path &dst,
                                  bool moveToTrash = false,
                                  uint8_t flags = 0) = 0;

  // limit is a page-size hint, capped at 4096 before cache-block alignment;
  // the actual count may be larger or smaller than the hint. Resume with the
  // last returned name while more is true.
  virtual CoTryTask<ListRsp> list(const UserInfo &userInfo,
                                  InodeId inodeId,
                                  const std::optional<Path> &path,
                                  std::string_view prev,
                                  int32_t limit,
                                  bool needStatus) = 0;

  virtual CoTryTask<Inode> setLayout(const UserInfo &userInfo,
                                     InodeId inodeId,
                                     const std::optional<Path> &path,
                                     Layout layout) = 0;

  // dataMayHaveChanged has the same conservative semantics as open(O_TRUNC).
  // exclusiveWriteToken: as for the inode-valued overload, after this call's own stat.
  virtual CoTryTask<Inode> truncate(const UserInfo &userInfo,
                                    InodeId inodeId,
                                    uint64_t length,
                                    bool *dataMayHaveChanged = nullptr,
                                    std::optional<UtcTime> mtime = std::nullopt,
                                    std::optional<Uuid> exclusiveWriteToken = std::nullopt) = 0;

  virtual CoTryTask<Inode> sync(const UserInfo &userInfo,
                                InodeId inode,
                                bool read,
                                bool written,
                                std::optional<VersionedLength> hint) = 0;
  virtual CoTryTask<Inode> sync(const UserInfo &userInfo,
                                InodeId inode,
                                bool updateLength,
                                const std::optional<UtcTime> atime,
                                const std::optional<UtcTime> mtime,
                                std::optional<VersionedLength> hint,
                                bool timeNeutral = false) = 0;

  // Unified sync API; the bool overloads are adapters. DataOnly confirms the length
  // and may leave the supplied times pending, see SyncRsp::timesCommitted.
  virtual CoTryTask<SyncRsp> sync(const UserInfo &userInfo,
                                  InodeId inode,
                                  SyncFlags flags,
                                  std::optional<UtcTime> atime = std::nullopt,
                                  std::optional<UtcTime> mtime = std::nullopt,
                                  std::optional<VersionedLength> hint = std::nullopt) = 0;

  virtual CoTryTask<Inode> hardLink(const UserInfo &userInfo,
                                    InodeId oldParent,
                                    const std::optional<Path> &oldPath,
                                    InodeId newParent,
                                    const Path &newPath,
                                    bool followLastSymlink) = 0;

  virtual CoTryTask<void> lockDirectory(const UserInfo &userInfo,
                                        InodeId inode,
                                        LockDirectoryReq::LockAction action) = 0;

  virtual CoTryTask<Inode> extendStripe(const UserInfo &userInfo, InodeId inodeId, uint32_t stripe) = 0;

  // The file length found on storage by this client, a lower bound of the written data. `inode` must be fresh: chains
  // past a stale dynStripe are not queried.
  virtual CoTryTask<uint64_t> queryLength(const UserInfo &userInfo, const Inode &inode) = 0;

  virtual CoTryTask<void> startMigration(const UserInfo &userInfo, InodeId inode, Layout layout) = 0;

  virtual CoTryTask<void> completeMigration(const UserInfo &userInfo, InodeId inode) = 0;

  virtual CoTryTask<void> removeSecondLayout(const UserInfo &userInfo, InodeId inode) = 0;

  virtual CoTryTask<void> setPhysicalSize(const UserInfo &userInfo,
                                          InodeId inode,
                                          std::optional<uint64_t> physicalSize) = 0;

  virtual CoTryTask<Void> testRpc() = 0;

  virtual CoTryTask<Void> batchUpdateAtime(const UserInfo &userInfo, std::vector<InodeId> inodes) = 0;

  // Splits and retries a snapshot of open files; all attempts retain its observation time.
  virtual CoTryTask<void> reportReadSessions(std::vector<InodeId>, UtcTime) {
    co_return makeError(StatusCode::kNotImplemented);
  }

  // Reobserve each batch before sending it. The sampler keeps only still-open
  // candidates and returns their collection time; retries do not resample.
  using ReadSessionSampler = std::function<UtcTime(std::vector<InodeId> &)>;
  virtual CoTryTask<void> reportReadSessions(std::vector<InodeId>, ReadSessionSampler) {
    co_return makeError(StatusCode::kNotImplemented);
  }

  // True means queued or coalesced by the collector, not persisted by the server.
  // False means disabled or rejected for capacity; callers may retry later.
  virtual bool reportAtime(InodeId id) = 0;
};
}  // namespace hf3fs::meta::client
