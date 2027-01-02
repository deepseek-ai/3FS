// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "common/net/ib/RDMABuf.h"
#include <atomic>
#include <string>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <mutex>
#include <linux/magic.h>
#include <sys/vfs.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

// Single trusted SDK client per private tmpfs directory. The client publishes
// only after registration; an ordinary RDMA descriptor remains valid on miss.
namespace hf3fs::localshm {
constexpr size_t headerBytes = 65536;
constexpr size_t maxBytes = 1ULL << 30;
constexpr uint64_t signature = 0x33465353484d3031ULL;
struct Header {
  uint64_t magic, base, capacity;
  uint32_t key;
  int dev;
  std::atomic<uint64_t> getBytes{0}, putBytes{0};
};
static_assert(sizeof(Header) <= headerBytes && std::atomic<uint64_t>::is_always_lock_free);

struct Map {
  Map() = default;
  Map(const Map &) = delete;
  Map &operator=(const Map &) = delete;
  void *ptr = MAP_FAILED;
  size_t length = 0;
  dev_t dev{};
  ino_t ino{};
  ~Map() { if (ptr != MAP_FAILED) munmap(ptr, length); }
  Header *header() const { return static_cast<Header *>(ptr); }
  uint8_t *data() const { return static_cast<uint8_t *>(ptr) + headerBytes; }
  bool map(int fd, const struct stat &st) {
    struct statfs fs{};
    if (fstatfs(fd, &fs) || fs.f_type != TMPFS_MAGIC) return false;
    length = st.st_size;
    dev = st.st_dev;
    ino = st.st_ino;
    ptr = mmap(nullptr, length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    return ptr != MAP_FAILED;
  }
};

inline bool matches(const Header &h, size_t capacity, const net::RDMARemoteBuf &remote, size_t bytes) {
  return h.dev >= 0 && static_cast<size_t>(h.dev) < net::IBDevice::kMaxDeviceCnt && h.magic == signature &&
         h.capacity == capacity && remote.getRkey(h.dev) == h.key && remote.addr() >= h.base && bytes &&
         bytes <= remote.size() && bytes <= capacity && remote.addr() - h.base <= capacity - bytes;
}

inline std::shared_ptr<Map> find(const net::RDMARemoteBuf &remote, size_t bytes) {
  static const std::string file = [] { auto p = std::getenv("HF3FS_LOCAL_SHM_FILE"); return std::string(p ? p : ""); }();
  auto path = file.c_str();
  if (path[0] != '/' || !bytes || !remote.valid() || bytes > remote.size()) return {};
  static std::mutex lock;
  static std::shared_ptr<Map> current;
  std::lock_guard guard(lock);
  struct stat dir{};
  if (lstat(file.substr(0, file.rfind('/')).c_str(), &dir) || !S_ISDIR(dir.st_mode) ||
      dir.st_uid != geteuid() || (dir.st_mode & 077)) return {};
  int fd = open(path, O_RDWR | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
  if (fd == -1) return {};
  struct stat st{};
  if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 077) ||
      st.st_size <= static_cast<off_t>(headerBytes) || st.st_size > static_cast<off_t>(headerBytes + maxBytes)) {
    close(fd);
    return {};
  }
  if (!current || current->length != static_cast<size_t>(st.st_size) || current->dev != st.st_dev || current->ino != st.st_ino) {
    auto next = std::make_shared<Map>();
    if (!next->map(fd, st)) { close(fd); return {}; }
    current = std::move(next);
  }
  close(fd);
  const auto &h = *current->header();
  if (!matches(h, current->length - headerBytes, remote, bytes)) return {};
  return current;
}
inline bool copy(const net::RDMARemoteBuf &remote, net::RDMABuf &local, size_t bytes, bool get) {
  if (!local.valid() || bytes > local.size()) return false;
  auto region = find(remote, bytes);
  if (!region) return false;
  auto &h = *region->header();
  auto offset = remote.addr() - h.base;
  auto capacity = region->length - headerBytes;
  if (bytes > capacity || offset > capacity - bytes) return false;
  auto *p = region->data() + offset;
  if (get) {
    std::memcpy(p, local.ptr(), bytes);
    h.getBytes.fetch_add(bytes, std::memory_order_release);
  } else {
    std::memcpy(local.ptr(), p, bytes);
    h.putBytes.fetch_add(bytes, std::memory_order_release);
  }
  return true;
}
} // namespace hf3fs::localshm
