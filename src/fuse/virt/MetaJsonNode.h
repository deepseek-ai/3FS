#pragma once

#include <functional>

#include "fuse/virt/VirtNode.h"

namespace hf3fs::fuse {
// Transport for the server-registered JSON operations (capabilities, chown).
// Supports two mutually exclusive modes per open handle:
// - Inline control channel (O_RDONLY or O_RDWR + ioctl(capacity > 0)): stateless, concurrent,
//   no session slot or byte budget consumed.
// - Large write/read session (O_RDWR + write + ioctl(capacity == 0) + read): one opaque
//   request/response up to 16 MiB, lazily acquiring a session slot and byte budget on first write.
class MetaJsonNode : public VirtNode {
 public:
  using Execute = std::function<CoTryTask<std::string>(const meta::UserInfo &, std::string)>;
  static constexpr size_t kMaxSessions = 256;
  static constexpr size_t kMaxTotalBytes = 256 * 1024 * 1024;

  explicit MetaJsonNode(Execute execute, size_t maxSessions = kMaxSessions, size_t maxTotalBytes = kMaxTotalBytes);
  Result<Void> enterInline(VirtFileHandle &fh) const;
  CoTryTask<VirtAttrs> getattr(meta::InodeId ino, const meta::UserInfo &ui) override;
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

 private:
  struct State;
  struct Session;
  std::shared_ptr<State> state_;
};
}  // namespace hf3fs::fuse
