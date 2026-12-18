#pragma once

#include "fuse/virt/VirtNode.h"
#include "lib/api/hf3fs_blob_usrbio.h"

namespace hf3fs::fuse {

// The per-blob-dir USRBIO control file `.hf3fs_usrbio`,
// tag kBlobUsrbio, payload = the real directory id. A lookup-only regular file: opening it
// yields an fd to register with hf3fs_reg_fd(); the fd carries no data through the kernel.
// The directory comes from the inode cache, which keeps it while the kernel holds the
// control file below it.
class BlobUsrbioNode : public VirtNode {
 public:
  static constexpr std::string_view kName = HF3FS_BLOB_USRBIO_NAME;

  static meta::InodeId dirOf(meta::InodeId ino) { return meta::InodeId(ino.virtPayload()); }
  static VirtAttrs attrs(const meta::Inode &dir);

  CoTryTask<VirtAttrs> getattr(meta::InodeId ino, const meta::UserInfo &ui) override;
  CoTryTask<std::unique_ptr<VirtFileHandle>> open(meta::InodeId ino, int flags, const meta::UserInfo &ui) override;
  // The control file has no data and nothing to commit: close's FLUSH/FSYNC succeed.
  CoTryTask<void> sync(VirtFileHandle &fh, bool isFsync, uint64_t lockOwner) override { co_return Void{}; }

  // Read bits where the directory grants EXEC (blob reads), write bits where it grants
  // WRITE and EXEC (puts and deletes), so the kernel's open check matches the daemon's.
  static mode_t permissions(const meta::Acl &acl) {
    const auto perm = acl.perm.toUnderType();
    mode_t mode = 0;
    for (int shift : {6, 3, 0}) {
      const auto bits = (perm >> shift) & 07;
      if (bits & 01) mode |= 04 << shift;          // EXEC: read blobs
      if ((bits & 03) == 03) mode |= 02 << shift;  // WRITE | EXEC: put and delete
    }
    return mode;
  }
};

}  // namespace hf3fs::fuse
