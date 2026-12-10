#pragma once

#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <sys/types.h>
#include <unordered_map>
#include <vector>

#include "common/net/EventLoop.h"
#include "common/net/ib/PciTopology.h"
#include "common/net/ib/RDMABuf.h"
#include "common/utils/Result.h"
#include "common/utils/Uuid.h"
#include "lib/common/GdrSocket.h"

namespace hf3fs::storage::client {
class IOBuffer;
}

namespace hf3fs::fuse {

class IovTable;

// Serves the GDR UDS protocol (lib/common/GdrProtocol.h) on a net::EventLoop thread. Registered GPU IOVs are
// refcounted IOBuffers shared by IovTable, the owning session and in-flight IOs; the MR is deregistered, the
// quota released and a pending UnregisterRsp sent when the last reference drops, so nothing ever blocks the loop.
class GdrServer {
 public:
  // Test hooks. Defaults: IBManager-backed PciTopology::findAffineDevices and net::RDMABuf::createFromDmabuf.
  // registerFn must not take ownership of dmabufFd; the server closes it as soon as registerFn returns.
  using ProbeFn = std::function<std::vector<uint8_t>(std::string_view normalizedPciBusId, net::PciDistanceTier)>;
  using RegisterFn = std::function<Result<net::RDMABuf>(uint64_t alignedIova,
                                                        size_t alignedLen,
                                                        size_t viewOffset,
                                                        size_t viewLen,
                                                        int dmabufFd,
                                                        std::span<const uint8_t> affineIbDevIds,
                                                        bool allowRelaxedOrdering)>;

  struct Config {
    std::string sockPath;
    mode_t sockMode = 0666;
    uint32_t maxIovsPerUid = 1024;
    size_t maxBytesPerUid = 64ULL << 30;
    size_t maxRegBytes = 16ULL << 30;
    bool allowRelaxedOrdering = true;
    std::string maxPcieTier = "PHB";
    ProbeFn probeFn;
    RegisterFn registerFn;
  };

  GdrServer() = default;
  ~GdrServer() { stop(); }
  GdrServer(const GdrServer &) = delete;
  GdrServer &operator=(const GdrServer &) = delete;

  Result<Void> start(const Config &config, IovTable &iovs);
  void stop();

  const std::string &sockPath() const { return config_.sockPath; }
  size_t activeSessionCount() const;

  struct Quota;
  struct Session;

 private:
  struct Listener;

  void acceptAll();
  void drainSession(const std::shared_ptr<Session> &s);
  bool handleMessage(const std::shared_ptr<Session> &s, const uint8_t *pkt, size_t len, lib::gdr::ScopedFd fd);
  bool handleRegister(const std::shared_ptr<Session> &s, const lib::gdr::RegisterReq &req, lib::gdr::ScopedFd fd);
  bool handleUnregister(Session &s, const lib::gdr::UnregisterReq &req);
  void closeSession(const std::shared_ptr<Session> &s);
  std::vector<uint8_t> findAffine(std::string_view bdf) const;

  Config config_;
  net::PciDistanceTier maxTier_ = net::PciDistanceTier::kPhb;
  IovTable *iovs_ = nullptr;
  std::shared_ptr<Quota> quota_;
  std::shared_ptr<net::EventLoop> loop_;
  std::shared_ptr<Listener> listener_;
  mutable std::mutex sessionsMu_;
  std::unordered_map<Session *, std::shared_ptr<Session>> sessions_;
};

}  // namespace hf3fs::fuse
