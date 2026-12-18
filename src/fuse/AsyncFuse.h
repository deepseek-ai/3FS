#pragma once

#include "FuseClients.h"
#include "FuseConfig.h"
#include "MetadataRequestObserver.h"
#include "WritePayload.h"
#include "common/utils/DynamicCoroutinesPool.h"
#include "common/utils/RequestInfo.h"

namespace hf3fs::fuse {
class AsyncFuse {
 public:
  AsyncFuse(const AsyncFuse &) = delete;
  AsyncFuse &operator=(const AsyncFuse &) = delete;
  AsyncFuse(AsyncFuse &&) = delete;
  AsyncFuse &operator=(AsyncFuse &&) = delete;

  static AsyncFuse &getInstance() {
    static AsyncFuse instance;
    return instance;
  }

  static FuseClients &getFuseClientsInstance() { return getInstance().d; }

  void init(const FuseConfig &config);
  void stop();

  void handleInit(void *userdata, struct fuse_conn_info *conn);
  void handleDestroy(void *userdata);
  CoTask<void> handleLookup(fuse_req_t req,
                            fuse_ino_t fparent,
                            const std::string name,
                            std::optional<MetadataRequestObserver::Ticket> ticket = std::nullopt);
  CoTask<void> handleForget(fuse_req_t req, fuse_ino_t fino, uint64_t nlookup);
  // attrTimeout overrides the configured one, e.g. 0 when the reply answers a SETATTR.
  CoTask<void> handleGetattr(fuse_req_t req,
                             fuse_ino_t fino,
                             std::optional<struct fuse_file_info> fi,
                             std::optional<MetadataRequestObserver::Ticket> ticket = std::nullopt,
                             std::optional<double> attrTimeout = std::nullopt);
#ifndef FUSE_READ_ONLY
  CoTask<void> handleSetattr(fuse_req_t req,
                             fuse_ino_t fino,
                             struct stat attr,
                             int to_set,
                             std::optional<struct fuse_file_info> fi);
#endif
  CoTask<void> handleReadlink(fuse_req_t req, fuse_ino_t fino);
#ifndef FUSE_READ_ONLY
  CoTask<void> handleMknod(fuse_req_t req, fuse_ino_t fparent, const std::string name, mode_t mode, dev_t rdev);
  CoTask<void> handleMkdir(fuse_req_t req, fuse_ino_t fparent, const std::string name, mode_t mode);
#endif
  CoTask<void> handleUnlink(fuse_req_t req, fuse_ino_t fparent, const std::string name);
#ifndef FUSE_READ_ONLY
  CoTask<void> handleRmdir(fuse_req_t req, fuse_ino_t fparent, const std::string name);
#endif
  CoTask<void> handleSymlink(fuse_req_t req, const std::string link, fuse_ino_t fparent, const std::string name);
#ifndef FUSE_READ_ONLY
  CoTask<void> handleRename(fuse_req_t req,
                            fuse_ino_t fparent,
                            const std::string name,
                            fuse_ino_t fnewparent,
                            const std::string newname,
                            unsigned int flags);
  CoTask<void> handleLink(fuse_req_t req, fuse_ino_t fino, fuse_ino_t fnewparent, const std::string newname);
#endif
  bool tryHandleOpen(fuse_req_t req, fuse_ino_t fino, struct fuse_file_info &fi);
  CoTask<void> handleOpen(fuse_req_t req, fuse_ino_t fino, std::optional<struct fuse_file_info> fi);
  CoTask<void> handlePoll(fuse_req_t req,
                          fuse_ino_t fino,
                          std::optional<struct fuse_file_info> fi,
                          std::shared_ptr<fuse_pollhandle> ph);
  CoTask<void> handleRead(fuse_req_t req,
                          fuse_ino_t fino,
                          size_t size,
                          off_t off,
                          std::optional<struct fuse_file_info> fi);
  CoTask<void> handleWrite(fuse_req_t req,
                           fuse_ino_t fino,
                           WritePayload buffer,
                           off_t off,
                           std::optional<struct fuse_file_info> fi);
  CoTask<void> handleFlush(fuse_req_t req, fuse_ino_t fino, std::optional<struct fuse_file_info> fi);
  bool tryHandleFlush(fuse_req_t req, fuse_ino_t fino, const struct fuse_file_info &fi);
  bool tryHandleRelease(fuse_req_t req, fuse_ino_t fino, const struct fuse_file_info &fi);
  CoTask<void> handleRelease(fuse_req_t req, fuse_ino_t fino, std::optional<struct fuse_file_info> fi);
  CoTask<void> handleFsync(fuse_req_t req, fuse_ino_t fino, int datasync, std::optional<struct fuse_file_info> fi);
  CoTask<void> handleOpendir(fuse_req_t req, fuse_ino_t fino, std::optional<struct fuse_file_info> fi);
  CoTask<void> handleReleasedir(fuse_req_t req, fuse_ino_t fino, std::optional<struct fuse_file_info> fi);
  CoTask<void> handleStatfs(fuse_req_t req, fuse_ino_t fino);
#ifndef FUSE_READ_ONLY
  CoTask<void> handleSetxattr(fuse_req_t req,
                              fuse_ino_t fino,
                              const std::string cname,
                              std::vector<char> cvalue,
                              int flags);
#endif
  CoTask<void> handleGetxattr(fuse_req_t req, fuse_ino_t fino, const std::string cname, size_t size);
  CoTask<void> handleListxattr(fuse_req_t req, fuse_ino_t fino, size_t size);
#ifndef FUSE_READ_ONLY
  CoTask<void> handleRemovexattr(fuse_req_t req, fuse_ino_t fino, const std::string cname);
  CoTask<void> handleCreate(fuse_req_t req,
                            fuse_ino_t fparent,
                            const std::string name,
                            mode_t mode,
                            std::optional<struct fuse_file_info> fi);
#endif
  CoTask<void> handleIoctl(fuse_req_t req,
                           fuse_ino_t fino,
                           unsigned int cmd,
                           void *arg,
                           std::optional<struct fuse_file_info> fi,
                           unsigned flags,
                           std::vector<char> in_buf_vec,
                           size_t out_bufsz);
  CoTask<void> handleReaddir(fuse_req_t req,
                             fuse_ino_t fino,
                             size_t size,
                             off_t off,
                             std::optional<struct fuse_file_info> fi);
  CoTask<void> handleReaddirplus(fuse_req_t req,
                                 fuse_ino_t fino,
                                 size_t size,
                                 off_t off,
                                 std::optional<struct fuse_file_info> fi);

  void enqueue(CoTask<void> &&task) { pool_->enqueue(std::move(task)); }

 private:
  AsyncFuse() = default;
  ~AsyncFuse() = default;

  FuseClients d;
  std::unique_ptr<DynamicCoroutinesPool> pool_;
  std::once_flag stopped_;
};
}  // namespace hf3fs::fuse
