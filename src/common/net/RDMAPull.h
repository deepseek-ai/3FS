#pragma once

#include <cstdint>
#include <folly/experimental/coro/Baton.h>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "common/net/RDMAControl.h"
#include "common/net/RequestOptions.h"
#include "common/net/ib/RDMABuf.h"
#include "common/serde/CallContext.h"
#include "common/serde/Service.h"
#include "common/utils/ConfigBase.h"
#include "common/utils/Duration.h"
#include "common/utils/Result.h"
#include "common/utils/Size.h"
#include "common/utils/Uuid.h"

namespace hf3fs::net {

struct RDMAPullRequest {
  SERDE_STRUCT_FIELD(transferId, Uuid{});
  SERDE_STRUCT_FIELD(maxSegmentBytes, uint32_t{});
  SERDE_STRUCT_FIELD(maxTotalBytes, uint64_t{});
  SERDE_STRUCT_FIELD(explicitDestinationLayout, false);

 public:
  bool valid() const { return transferId != Uuid::zero() && maxSegmentBytes != 0 && maxTotalBytes != 0; }
};
static_assert(serde::Serializable<RDMAPullRequest>);

struct RDMAPullResult {
  SERDE_STRUCT_FIELD(transferId, Uuid{});
  SERDE_STRUCT_FIELD(totalBytes, uint64_t{});
  SERDE_STRUCT_FIELD(segmentCount, uint64_t{});
  SERDE_STRUCT_FIELD(checksum, uint32_t{});

 public:
  bool valid() const { return transferId != Uuid::zero(); }
};
static_assert(serde::Serializable<RDMAPullResult>);

struct RDMAPullDestinationSpan {
  SERDE_STRUCT_FIELD(destinationId, uint32_t{});
  SERDE_STRUCT_FIELD(offset, uint64_t{});
  SERDE_STRUCT_FIELD(length, uint32_t{});

 public:
  bool operator==(const RDMAPullDestinationSpan &) const = default;
};
static_assert(serde::Serializable<RDMAPullDestinationSpan>);

struct RDMAPullSegmentReq {
  SERDE_STRUCT_FIELD(transferId, Uuid{});
  SERDE_STRUCT_FIELD(sequence, uint64_t{});
  SERDE_STRUCT_FIELD(offset, uint64_t{});
  SERDE_STRUCT_FIELD(totalBytes, uint64_t{});
  SERDE_STRUCT_FIELD(sources, std::vector<RDMARemoteBuf>{});
  SERDE_STRUCT_FIELD(destinations, std::vector<RDMAPullDestinationSpan>{});
};

struct RDMAPullSegmentRsp {
  SERDE_STRUCT_FIELD(dummy, Void{});
};
static_assert(serde::Serializable<RDMAPullSegmentReq>);
static_assert(serde::Serializable<RDMAPullSegmentRsp>);

// Service IDs are global within a serde service registry. 10 and 11 are used by
// RDMAControl and IBConnect respectively.
SERDE_SERVICE(RDMAPull, 12) {
  // Access control off (full bypass): pull() only drives RDMA segment transfers keyed
  // by an unguessable transferId, is part of the connection plumbing, and must never
  // block a peer that already holds an established connection.
  static constexpr bool kAccessControl = false;
  SERDE_SERVICE_METHOD(pull, 1, RDMAPullSegmentReq, RDMAPullSegmentRsp);
};

class RDMAPullConfig : public ConfigBase<RDMAPullConfig> {
  CONFIG_ITEM(buffer_size, 4_MB, [](Size value) { return value > 0_B; });
  CONFIG_HOT_UPDATED_ITEM(segment_size, 4_MB, [](Size value) { return value > 0_B; });
  CONFIG_HOT_UPDATED_ITEM(buffer_count, 64u, ConfigCheckers::checkPositive);
  CONFIG_HOT_UPDATED_ITEM(post_timeout, 30_s, [](Duration value) { return value > 0_s; });
  CONFIG_HOT_UPDATED_ITEM(reclaim_timeout, 100_ms, [](Duration value) { return value > 0_ms; });
  CONFIG_HOT_UPDATED_ITEM(max_transfer_size, 2_GB, [](Size value) { return value > 0_B; });
  CONFIG_HOT_UPDATED_ITEM(reverse_rpc_timeout, 30_s, [](Duration value) { return value > 0_s; });
};

class OwnedRDMABuffer {
 public:
  OwnedRDMABuffer() = default;
  explicit OwnedRDMABuffer(RDMABuf buffer, std::shared_ptr<void> owner = {})
      : owner_(std::move(owner)),
        buffer_(std::move(buffer)) {}

  OwnedRDMABuffer(const OwnedRDMABuffer &) = delete;
  OwnedRDMABuffer &operator=(const OwnedRDMABuffer &) = delete;
  OwnedRDMABuffer(OwnedRDMABuffer &&other) noexcept
      : owner_(std::move(other.owner_)),
        buffer_(std::move(other.buffer_)) {}
  OwnedRDMABuffer &operator=(OwnedRDMABuffer &&other) noexcept {
    if (this != &other) {
      buffer_ = {};
      owner_.reset();
      owner_ = std::move(other.owner_);
      buffer_ = std::move(other.buffer_);
    }
    return *this;
  }

  const RDMABuf &buffer() const { return buffer_; }
  RDMABuf &buffer() { return buffer_; }

 private:
  // Keeps an allocator lease or external backing allocation alive. RDMABuf only
  // owns its MR and does not necessarily own those resources.
  std::shared_ptr<void> owner_;
  // Declared after owner_ so the MR is released before external backing storage.
  RDMABuf buffer_;
};

struct OwnedRDMADestination {
  uint32_t id{};
  OwnedRDMABuffer buffer;
};

struct RDMAPullData {
  std::string bytes;
  std::vector<OwnedRDMABuffer> buffers;
  std::vector<RDMAPullDestinationSpan> destinations;
  uint64_t size{};

  bool usesOwnedBuffers() const { return !buffers.empty(); }
};

class RDMAPullReceiver : public serde::ServiceWrapper<RDMAPullReceiver, RDMAPull>,
                         public std::enable_shared_from_this<RDMAPullReceiver> {
 public:
  class Ticket;

  RDMAPullReceiver(const RDMAPullConfig &config, std::shared_ptr<RDMAControlImpl> rdmaControl);

  Result<Ticket> prepare();
  Result<Ticket> prepare(uint64_t maxTotalBytes);
  Result<Ticket> prepareOwned(std::vector<OwnedRDMABuffer> buffers);
  Result<Ticket> prepareOwnedExplicit(std::vector<OwnedRDMADestination> destinations);

  CoTryTask<RDMAPullSegmentRsp> pull(serde::CallContext &ctx, const RDMAPullSegmentReq &req);

  size_t segmentBytes() const;

 private:
  struct State;

  Result<Ticket> prepare(std::shared_ptr<State> state);
  void cancel(const Uuid &id, const std::shared_ptr<State> &state);
  Result<RDMAPullData> finish(const Uuid &id, const std::shared_ptr<State> &state, const RDMAPullResult &result);

  const RDMAPullConfig &config_;
  std::shared_ptr<RDMAControlImpl> rdmaControl_;
  std::shared_ptr<RDMABufPool> pool_;
  std::unique_ptr<ConfigCallbackGuard> configGuard_;
  std::mutex mutex_;
  std::unordered_map<Uuid, std::shared_ptr<State>> states_;
};

class RDMAPullReceiver::Ticket {
 public:
  Ticket() = default;
  ~Ticket();

  Ticket(const Ticket &) = delete;
  Ticket &operator=(const Ticket &) = delete;
  Ticket(Ticket &&other) noexcept;
  Ticket &operator=(Ticket &&other) noexcept;

  const RDMAPullRequest &request() const { return request_; }
  Result<RDMAPullData> finish(const RDMAPullResult &result);
  CoTask<std::vector<OwnedRDMABuffer>> cancelAndTakeOwned();
  CoTask<std::vector<OwnedRDMABuffer>> cancelAndTakeOwned(Duration reclaimTimeout);
  void cancel();

 private:
  friend class RDMAPullReceiver;
  Ticket(std::shared_ptr<RDMAPullReceiver> receiver, std::shared_ptr<State> state, RDMAPullRequest request)
      : receiver_(std::move(receiver)),
        state_(std::move(state)),
        request_(std::move(request)) {}

  std::weak_ptr<RDMAPullReceiver> receiver_;
  std::shared_ptr<State> state_;
  RDMAPullRequest request_;
};

class RDMAPullSender {
 public:
  explicit RDMAPullSender(const RDMAPullConfig &config);

  CoTryTask<RDMAPullResult> send(serde::CallContext &ctx, const RDMAPullRequest &request, std::string_view bytes);
  // The caller keeps the source allocation alive until this returns. On timeout
  // the memory may be reused immediately, but its MR must remain registered.
  CoTryTask<RDMAPullResult> sendBorrowed(serde::CallContext &ctx,
                                         const RDMAPullRequest &request,
                                         std::span<const RDMABuf> buffers);
  CoTryTask<RDMAPullResult> sendBorrowedExplicit(serde::CallContext &ctx,
                                                 const RDMAPullRequest &request,
                                                 std::span<const RDMABuf> buffers,
                                                 std::span<const RDMAPullDestinationSpan> destinations);

 private:
  CoTryTask<void> sendSegment(serde::CallContext &ctx,
                              const RDMAPullRequest &request,
                              std::vector<RDMARemoteBuf> sources,
                              std::vector<RDMAPullDestinationSpan> destinations,
                              uint64_t sequence,
                              uint64_t offset,
                              uint64_t totalBytes);

  const RDMAPullConfig &config_;
  std::shared_ptr<RDMABufPool> pool_;
  std::unique_ptr<ConfigCallbackGuard> configGuard_;
};

}  // namespace hf3fs::net
