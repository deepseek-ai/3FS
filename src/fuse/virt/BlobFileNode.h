#pragma once

#include "fuse/virt/VirtNode.h"

namespace hf3fs::fuse {

// VirtNode serving blob *entry* vinos for
// getattr/forget, the data plane (open/read/write/sync/release) and
// setattr. Reached through the first-layer tag dispatch (VirtTag::kBlob);
// every answer comes from the vino's current generation state in
// FuseClients::blobTable - session progress is never exposed through stat.
class BlobFileNode : public VirtNode {
 public:
  CoTryTask<VirtAttrs> getattr(meta::InodeId ino, const meta::UserInfo &ui) override;
  CoTask<void> forget(meta::InodeId ino, uint64_t n) override;

  CoTryTask<std::unique_ptr<VirtFileHandle>> open(meta::InodeId ino, int flags, const meta::UserInfo &ui) override;
  CoTryTask<uint64_t> read(VirtFileHandle &fh,
                           uint64_t off,
                           uint8_t *data,
                           uint64_t len,
                           storage::client::IOBuffer *buffer) override;
  CoTryTask<uint64_t> write(VirtFileHandle &fh,
                            uint64_t off,
                            const uint8_t *data,
                            uint64_t len,
                            storage::client::IOBuffer *buffer,
                            uint64_t lockOwner) override;
  CoTryTask<void> sync(VirtFileHandle &fh, bool isFsync, uint64_t lockOwner) override;
  CoTryTask<void> ioctl(VirtFileHandle &fh, unsigned int cmd, std::span<const char> input) override;
  CoTask<void> release(meta::InodeId ino, VirtFileHandle &fh) override;
  CoTryTask<VirtAttrs> setattr(meta::InodeId ino,
                               const struct stat &attr,
                               int toSet,
                               const meta::UserInfo &ui) override;
};
}  // namespace hf3fs::fuse
