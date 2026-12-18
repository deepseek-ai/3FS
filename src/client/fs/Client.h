#pragma once
#include <fcntl.h>
#include <memory>
#include <string>

#include "client/blobdir/PutSession.h"
#include "client/fs/BlobScan.h"
#include "client/meta/MetaClientImpl.h"
#include "client/mgmtd/MgmtdClient.h"
#include "client/mgmtd/MgmtdClientForAdmin.h"
#include "client/storage/StorageClient.h"
#include "client/storage/StorageClientImpl.h"
#include "client/storage/StorageClientTxn.h"
#include "common/serde/Serde.h"
#include "common/utils/ConfigBase.h"
#include "common/utils/UtcTime.h"
#include "fbs/core/user/User.h"
#include "fbs/meta/Schema.h"
#include "fbs/storage/Common.h"

namespace hf3fs::client::fs {

struct Inner;
class File;
class Client;
class ClientForAdmin;

class File {
 public:
  File(std::shared_ptr<Inner> inner,
       flat::UserInfo user,
       meta::Inode inode,
       bool readonly,
       std::optional<meta::client::SessionId> sessionId,
       bool readable = true)
      : inner_(std::move(inner)),
        user_(std::move(user)),
        inode_(inode),
        readonly_(readonly),
        sessionId_(sessionId),
        localLength_(inode.asFile().length),
        readable_(readable) {}
  File(const File &) = delete;
  File(File &&) = default;
  ~File();

  // Operations on one File must be externally serialized.
  // Metadata/layout snapshot from open or the last sync/close.
  auto &file() const { return inode_.asFile(); }
  // The snapshot length extended by successful local writes; sync() refreshes it from meta.
  auto length() const { return localLength_; }

  // Read at most data.size() bytes, stopping at length(). Storage errors fail the whole call, even
  // after earlier batches were copied into data. Without fillZero, a missing chunk is an error and
  // a short chunk ends the read. fillZero reads holes as zeros, but returns kInvalidFileLayout if the
  // layout changed since open/sync. length() is a snapshot: after another client truncates the file,
  // fillZero reads zeros up to the old length. sync() or reopen to refresh it.
  CoTryTask<uint64_t> read(std::string &data, uint64_t offset, bool fillZero = false) const;

  // A failed write may have partially reached storage; sync() before relying on length().
  CoTryTask<Void> write(std::string_view data, size_t offset, const storage::client::WriteOptions &options = {}) const;

  // Publish this handle's writes and timestamps, then refresh the metadata snapshot.
  // Check the result before reporting an upload as complete.
  CoTryTask<Void> sync();

  CoTryTask<Void> close();

 private:
  CoTryTask<Void> publish(bool close);

  std::shared_ptr<Inner> inner_;
  // Not a serde field: credentials must not reach logs.
  flat::UserInfo user_;
  SERDE_CLASS_FIELD(inode, meta::Inode{});
  SERDE_CLASS_FIELD(readonly, false);
  SERDE_CLASS_FIELD(sessionId, std::optional<meta::client::SessionId>{});
  mutable uint64_t localLength_ = 0;
  mutable std::optional<UtcTime> readTime_;
  mutable std::optional<UtcTime> writeTime_;
  bool readable_ = true;
};

// A native put session paired with its immutable authorization/deadline check.
// Keep this owner alive while using session(); do not move the session out or
// substitute another upload's check. Operations must be externally serialized.
// Release the last runtime owner outside client executors: cleanup may block.
class BlobPut {
 public:
  using Session = blobdir::BlobDirectory::PutSession;

  BlobPut(const BlobPut &) = delete;
  BlobPut(BlobPut &&) = default;

  Session &session() { return session_; }
  const Session::PreIndexCheck &check() const { return check_; }

 private:
  friend class Client;

  BlobPut(Session session, Session::PreIndexCheck check)
      : check_(std::move(check)),
        session_(std::move(session)) {}

  static CoTryTask<BlobPut> begin(std::shared_ptr<Inner> inner,
                                  flat::UserInfo user,
                                  meta::InodeId inode,
                                  meta::Layout layout,
                                  std::string name,
                                  blobdir::BlobDirectory::PutMode mode,
                                  std::optional<blobdir::BlobDirectory::BlobAttr> existingGeneration,
                                  bool enableCommitMarker,
                                  BootTime openedAt);

  // The check retains the runtime until after the native session is destroyed.
  Session::PreIndexCheck check_;
  Session session_;
};

class Client {
 private:
  static flat::Uid defaultUid;
  static flat::Gid defaultGid;
  static std::vector<flat::Gid> defaultGids;

 public:
  class UserConfig : public ConfigBase<UserConfig> {
    CONFIG_ITEM(uid, defaultUid);
    CONFIG_ITEM(gid, defaultGid);
    CONFIG_ITEM(gids, defaultGids);
    CONFIG_ITEM(token, flat::Token{});
  };

  class Config : public ConfigBase<Config> {
    CONFIG_ITEM(cluster_id, "");
    CONFIG_OBJ(user_info, UserConfig);
    CONFIG_OBJ(ib_devices, net::IBDevice::Config);
    CONFIG_OBJ(client, net::Client::Config);
    CONFIG_OBJ(mgmtd, client::MgmtdClientForAdmin::Config);
    CONFIG_OBJ(meta, meta::client::MetaClientImpl::Config);
    CONFIG_OBJ(storage, storage::client::StorageClient::Config);
    // Successful stat results only; zero TTL disables caching. External changes,
    // including permission/token revocation, may remain invisible for this long.
    CONFIG_ITEM(metadata_cache_ttl, 1_s);
    CONFIG_ITEM(metadata_cache_capacity, size_t(4096), ConfigCheckers::checkPositive);
    // A blob put must finish before scrub may reclaim unindexed generations.
    // Count from begin_blob_put on CLOCK_BOOTTIME, including host suspension.
    CONFIG_ITEM(blob_put_max_duration, 3_h, [](Duration value) { return value > 0_s && value <= 3_h; });
    // Maximum age of a successful blob-directory stat, measured from request
    // start on CLOCK_BOOTTIME. Meta's blob_dir_gc_delay must stay >= 5x this
    // bound; the upload lifetime above does not protect against stale stat replies.
    CONFIG_ITEM(blob_dir_stat_max_age, 1_min, [](Duration value) { return value > 0_s && value <= 1_min; });

   public:
    Config() {
      mgmtd().set_enable_auto_refresh(true);
      mgmtd().set_enable_auto_extend_client_session(true);
    }
  };
  Client(const Config &config)
      : config_(std::make_shared<Config>(config.clone())),
        userInfo_{config_->user_info().uid(),
                  config_->user_info().gid(),
                  config_->user_info().gids(),
                  config_->user_info().token()} {}

  Client(const Client &) = delete;
  Client &operator=(const Client &) = delete;

  // Lifecycle calls must be serialized with all requests, including implicit close
  // during File destruction. Close files before stop().
  // The client owns a configuration snapshot; outstanding handles retain its runtime.
  // stop(), destruction of an unclosed writable File, and release of the last
  // runtime handle must run outside the 3FS executors: cleanup blocks/joins them.
  Result<Void> start();
  void stop();

  // Overloads without a user use the configured identity. Tasks start lazily:
  // reference arguments must remain valid until the operation completes.
  CoTryTask<meta::Inode> mkdir(const Path &path,
                               meta::Permission perm = meta::Permission{0755},
                               bool recursive = false,
                               std::optional<meta::Layout> layout = {});
  CoTryTask<meta::Inode> mkdir(const flat::UserInfo &user,
                               const Path &path,
                               meta::Permission perm = meta::Permission{0755},
                               bool recursive = false,
                               std::optional<meta::Layout> layout = {});

  // Open from the root, with the same flag and path rules as open_at.
  CoTryTask<File> open(const Path &path, int flags = O_RDONLY, meta::Permission perm = meta::Permission{0644});

  // Resolve a relative path from parent; an absolute path starts at the root.
  // Input paths containing ".." are rejected. Other paths follow symlinks and may
  // leave parent; callers must enforce any exported subtree boundary.
  // O_NOFOLLOW requires one basename (not "." or ".."). It rejects
  // symlinks and opens existing files by inode, without a second path lookup.
  // Writable opens reject an already deleted parent; concurrent namespace
  // changes may race. Supported flags: an access mode other than O_ACCMODE,
  // O_CREAT, O_EXCL, O_TRUNC and O_NOFOLLOW; O_TRUNC requires O_WRONLY or O_RDWR.
  // Others (e.g. O_APPEND, O_SYNC) are rejected; publish via File::sync().
  CoTryTask<File> open_at(meta::InodeId parent,
                          const Path &path,
                          int flags = O_RDONLY,
                          meta::Permission perm = meta::Permission{0644});

  // The returned handle uses this identity for its IO, sync and close.
  // The same flag and path rules apply.
  CoTryTask<File> open_at(const flat::UserInfo &user,
                          meta::InodeId parent,
                          const Path &path,
                          int flags = O_RDONLY,
                          meta::Permission perm = meta::Permission{0644});

  // Cache successful results by full request identity, path and follow flag.
  // TTL starts at query issue. Local namespace changes, writable opens and
  // sync/close of written files invalidate it; read-only handles don't.
  // list/open and IO consistency checks always query metadata.
  CoTryTask<meta::Inode> stat(const Path &path, bool followLastSymlink = true);
  CoTryTask<meta::Inode> stat(const flat::UserInfo &user, const Path &path, bool followLastSymlink = true);

  // The existing blob protocol client, retained with this runtime. It does not
  // perform Meta authorization. Keep it alive until all PutSessions are destroyed.
  // Releasing the last runtime owner blocks; do so outside client executors.
  // See README.md for the native blob protocol and caller responsibilities.
  Result<std::shared_ptr<blobdir::BlobDirectory>> blob_client() const;

  // Refresh directory liveness and ACLs before direct blob operations. Pass the
  // original layout on later checks; removal always requires WRITE | EXEC in
  // addition to access and enforces the sticky bit. Always pass removing=true
  // before calling BlobDirectory::removeBlob, even for a non-sticky directory.
  CoTryTask<meta::Inode> check_blob_directory(const flat::UserInfo &user,
                                              meta::InodeId inode,
                                              meta::AccessType access,
                                              std::optional<meta::Layout> expectedLayout = {},
                                              bool removing = false) const;

  // Bind a native session to its check before any data can be written. The deadline
  // starts when this factory is called, before authorization or awaiting the task;
  // both the task and result retain the runtime and own their input values.
  // Await put.check()() before each write and at commit entry, then pass
  // put.check() to put.session().commit(). Copies of the check keep the same deadline.
  // A failed write requires abort/discard; never commit that upload. If commit throws
  // or is cancelled, discard without abort: the index may already be published.
  // PutSession owns normal result cleanup. Release the last owner (including a copied
  // callback or awaited check task) outside client executors because cleanup blocks.
  // `layout` is the directory (index) layout; data uses the directory's current data layout.
  CoTryTask<BlobPut> begin_blob_put(flat::UserInfo user,
                                    meta::InodeId inode,
                                    meta::Layout layout,
                                    std::string name,
                                    blobdir::BlobDirectory::PutMode mode,
                                    std::optional<blobdir::BlobDirectory::BlobAttr> existingGeneration = {},
                                    bool enableCommitMarker = false) const;

  // Incremental enumeration; each next() rechecks READ permission and liveness,
  // including at EOF. Like begin_blob_put, this binds the runtime when called, not
  // when the task is awaited; the task and cursor retain it and own their inputs.
  // The cursor also retains the original layout.
  CoTryTask<BlobScan> scan_blobs(flat::UserInfo user, meta::InodeId inode) const;

  // limit is a page-size hint; the actual count may be larger or smaller.
  // Pass the last entry name as prev while ListRsp::more is true.
  CoTryTask<meta::ListRsp> list(const Path &path, std::string prev = {}, int32_t limit = 1024, bool needStatus = true);
  CoTryTask<meta::ListRsp> list(const flat::UserInfo &user,
                                const Path &path,
                                std::string prev = {},
                                int32_t limit = 1024,
                                bool needStatus = true);

  CoTryTask<Void> remove(const Path &path, bool recursive = false);
  CoTryTask<Void> remove(const flat::UserInfo &user, const Path &path, bool recursive = false);

  CoTryTask<meta::Inode> rename(const Path &src, const Path &dst, uint8_t flags = 0);
  CoTryTask<meta::Inode> rename(const flat::UserInfo &user, const Path &src, const Path &dst, uint8_t flags = 0);

  // get a client for admin.
  ClientForAdmin client_for_admin() const;

  // for testing
  std::shared_ptr<MgmtdClientForAdmin> mgmtd_client() const;

  // For testing. Direct metadata mutations bypass the FS stat cache invalidation.
  std::shared_ptr<meta::client::MetaClient> meta_client() const;

  // for testing
  std::shared_ptr<storage::client::StorageClient> storage_client() const;
  std::shared_ptr<storage::client::StorageClientImpl> storage_client_impl() const;
  std::shared_ptr<storage::client::txn::StorageClientTxn> storage_client_txn() const;

 private:
  std::shared_ptr<const Config> config_;
  const flat::UserInfo userInfo_;
  std::shared_ptr<Inner> inner_;
};

class ClientForAdmin {
 public:
  ClientForAdmin(std::shared_ptr<Inner> inner)
      : inner_(inner) {}

  // get routing info.
  std::shared_ptr<flat::RoutingInfo> routing_info(bool force = true) const;

  // create storage target.
  CoTryTask<Void> create_target(flat::NodeId node_id, storage::CreateTargetReq req);

  // set chains.
  CoTryTask<Void> set_chains(const std::vector<flat::ChainSetting> &chains);

  // set chain table.
  CoTryTask<Void> set_chain_table(flat::ChainTableId tableId,
                                  const std::vector<flat::ChainId> &chains,
                                  std::string_view desc = {});

  CoTryTask<Void> add_cr_ec_mapping(flat::CrEcMappingId id,
                                    flat::ChainTableId crChainTableId,
                                    flat::ChainTableId ecChainTableId,
                                    uint32_t crGroupSize,
                                    uint32_t dataFragments,
                                    uint32_t parityFragments);

 private:
  std::shared_ptr<Inner> inner_;
};

}  // namespace hf3fs::client::fs
