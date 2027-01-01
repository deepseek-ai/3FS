#include "common/net/RDMAPull.h"

#include <algorithm>
#include <cstring>
#include <folly/experimental/coro/Sleep.h>
#include <limits>
#include <tuple>

#include "common/monitor/Recorder.h"
#include "common/serde/ClientContext.h"
#include "common/utils/Crc32c.h"

namespace hf3fs::net {

namespace {

monitor::OperationRecorder rdmaPullPrepareRecorder{"common.rdma_pull.prepare", std::nullopt, true};
monitor::OperationRecorder rdmaPullPrepareOwnedRecorder{"common.rdma_pull.prepare_owned", std::nullopt, true};
monitor::OperationRecorder rdmaPullFinishRecorder{"common.rdma_pull.finish", std::nullopt, true};
monitor::OperationRecorder rdmaPullReceiveSegmentRecorder{"common.rdma_pull.receive_segment", std::nullopt, true};
monitor::OperationRecorder rdmaPullAllocateDestinationRecorder{"common.rdma_pull.allocate_destination",
                                                               std::nullopt,
                                                               true};
monitor::OperationRecorder rdmaPullReadAdmissionRecorder{"common.rdma_pull.read_admission", std::nullopt, true};
monitor::OperationRecorder rdmaPullReadPostRecorder{"common.rdma_pull.read_post", std::nullopt, true};
monitor::OperationRecorder rdmaPullSendRecorder{"common.rdma_pull.send", std::nullopt, true};
monitor::OperationRecorder rdmaPullSendBorrowedRecorder{"common.rdma_pull.send_borrowed", std::nullopt, true};
monitor::OperationRecorder rdmaPullAllocateSourceRecorder{"common.rdma_pull.allocate_source", std::nullopt, true};
monitor::OperationRecorder rdmaPullSendSegmentRecorder{"common.rdma_pull.send_segment", std::nullopt, true};

uint32_t checksum(std::string_view bytes) { return ~crc32c::extend(~0u, bytes.data(), bytes.size()); }

}  // namespace

struct RDMAPullReceiver::State {
  State(uint64_t maxBytes, uint32_t maxSegmentBytes, bool explicitDestinationLayout = false)
      : maxBytes(maxBytes),
        maxSegmentBytes(maxSegmentBytes),
        explicitDestinationLayout(explicitDestinationLayout) {}

  std::mutex mutex;
  uint64_t maxBytes{};
  uint32_t maxSegmentBytes{};
  uint64_t expectedTotalBytes{};
  uint64_t nextSequence{};
  uint64_t nextOffset{};
  bool totalBytesSet{};
  bool inFlight{};
  bool rdmaPosted{};
  bool hasCudaDestination{};
  bool cancelled{};
  bool explicitDestinationLayout{};
  folly::coro::Baton inFlightDone;
  std::optional<Status> error;
  std::string bytes;
  std::vector<OwnedRDMABuffer> buffers;
  std::unordered_map<uint32_t, size_t> destinationIndices;
  std::unordered_map<uint32_t, std::vector<std::pair<uint64_t, uint64_t>>> destinationRanges;
  std::vector<RDMAPullDestinationSpan> destinations;
  TransportPtr transport;
};

RDMAPullReceiver::RDMAPullReceiver(const RDMAPullConfig &config, std::shared_ptr<RDMAControlImpl> rdmaControl)
    : config_(config),
      rdmaControl_(std::move(rdmaControl)),
      pool_(RDMABufPool::create(config_.buffer_size(), config_.buffer_count())),
      configGuard_(config_.addCallbackGuard([this] { pool_->setBufCnt(config_.buffer_count()); })) {}

size_t RDMAPullReceiver::segmentBytes() const {
  return std::min<size_t>({config_.segment_size(), config_.buffer_size(), uint64_t(UINT32_MAX)});
}

Result<RDMAPullReceiver::Ticket> RDMAPullReceiver::prepare() { return prepare(config_.max_transfer_size()); }

Result<RDMAPullReceiver::Ticket> RDMAPullReceiver::prepare(uint64_t maxTotalBytes) {
  auto recordGuard = rdmaPullPrepareRecorder.record();
  auto maxSegmentBytes = segmentBytes();
  if (UNLIKELY(maxTotalBytes == 0 || maxSegmentBytes == 0)) {
    recordGuard.reportWithCode(StatusCode::kInvalidArg);
    return makeError(StatusCode::kInvalidArg, "invalid RDMA pull limits");
  }
  auto result = prepare(std::make_shared<State>(maxTotalBytes, maxSegmentBytes));
  if (UNLIKELY(!result)) {
    recordGuard.reportWithCode(result.error().code());
    return result;
  }
  recordGuard.succ();
  return result;
}

Result<RDMAPullReceiver::Ticket> RDMAPullReceiver::prepareOwned(std::vector<OwnedRDMABuffer> buffers) {
  auto recordGuard = rdmaPullPrepareOwnedRecorder.record();
  uint64_t capacity = 0;
  for (const auto &buffer : buffers) {
    if (UNLIKELY(!buffer.buffer().valid() ||
                 std::numeric_limits<uint64_t>::max() - capacity < buffer.buffer().size())) {
      recordGuard.reportWithCode(StatusCode::kInvalidArg);
      return makeError(StatusCode::kInvalidArg, "invalid owned RDMA pull buffer");
    }
    capacity += buffer.buffer().size();
  }
  if (UNLIKELY(capacity == 0)) {
    recordGuard.reportWithCode(StatusCode::kInvalidArg);
    return makeError(StatusCode::kInvalidArg, "empty owned RDMA pull destination");
  }
  auto state = std::make_shared<State>(capacity, segmentBytes());
  state->buffers = std::move(buffers);
  auto result = prepare(std::move(state));
  if (UNLIKELY(!result)) {
    recordGuard.reportWithCode(result.error().code());
    return result;
  }
  recordGuard.succ();
  return result;
}

Result<RDMAPullReceiver::Ticket> RDMAPullReceiver::prepareOwnedExplicit(
    std::vector<OwnedRDMADestination> destinations) {
  auto recordGuard = rdmaPullPrepareOwnedRecorder.record();
  uint64_t capacity = 0;
  auto state = std::make_shared<State>(0, UINT32_MAX, true);
  state->buffers.reserve(destinations.size());
  for (auto &destination : destinations) {
    const auto &buffer = destination.buffer.buffer();
    if (UNLIKELY(!buffer.valid() || std::numeric_limits<uint64_t>::max() - capacity < buffer.size() ||
                 !state->destinationIndices.try_emplace(destination.id, state->buffers.size()).second)) {
      recordGuard.reportWithCode(StatusCode::kInvalidArg);
      return makeError(StatusCode::kInvalidArg, "invalid explicit RDMA pull destination");
    }
    capacity += buffer.size();
    state->hasCudaDestination |= buffer.isCuda();
    state->buffers.push_back(std::move(destination.buffer));
  }
  if (UNLIKELY(capacity == 0)) {
    recordGuard.reportWithCode(StatusCode::kInvalidArg);
    return makeError(StatusCode::kInvalidArg, "empty explicit RDMA pull destination");
  }
  state->maxBytes = capacity;
  auto result = prepare(std::move(state));
  if (UNLIKELY(!result)) {
    recordGuard.reportWithCode(result.error().code());
    return result;
  }
  recordGuard.succ();
  return result;
}

Result<RDMAPullReceiver::Ticket> RDMAPullReceiver::prepare(std::shared_ptr<State> state) {
  const auto maxBytes = state->maxBytes;
  const auto maxSegmentBytes = state->maxSegmentBytes;
  for (;;) {
    auto id = Uuid::random();
    std::lock_guard lock(mutex_);
    auto [_, inserted] = states_.try_emplace(id, state);
    if (inserted) {
      const bool explicitDestinationLayout = state->explicitDestinationLayout;
      return Ticket(shared_from_this(),
                    std::move(state),
                    RDMAPullRequest{id, maxSegmentBytes, maxBytes, explicitDestinationLayout});
    }
  }
}

void RDMAPullReceiver::cancel(const Uuid &id, const std::shared_ptr<State> &state) {
  {
    std::lock_guard lock(mutex_);
    auto it = states_.find(id);
    if (it != states_.end() && it->second == state) {
      states_.erase(it);
    }
  }
  std::lock_guard lock(state->mutex);
  state->cancelled = true;
  state->bytes.clear();
}

Result<RDMAPullData> RDMAPullReceiver::finish(const Uuid &id,
                                              const std::shared_ptr<State> &state,
                                              const RDMAPullResult &result) {
  auto recordGuard = rdmaPullFinishRecorder.record();
  {
    std::lock_guard lock(mutex_);
    auto it = states_.find(id);
    if (it == states_.end() || it->second != state) {
      recordGuard.reportWithCode(StatusCode::kInvalidArg);
      return makeError(StatusCode::kInvalidArg, "RDMA pull receiver is not active");
    }
    states_.erase(it);
  }

  std::lock_guard lock(state->mutex);
  if (state->cancelled) {
    recordGuard.reportWithCode(RPCCode::kRequestExpired);
    return makeError(RPCCode::kRequestExpired, "RDMA pull receiver was cancelled");
  }
  if (state->inFlight) {
    recordGuard.reportWithCode(StatusCode::kFoundBug);
    return makeError(StatusCode::kFoundBug, "RDMA pull completed with an in-flight segment");
  }
  if (state->error) {
    recordGuard.reportWithCode(state->error->code());
    return makeError(*state->error);
  }
  if (result.transferId != id || result.totalBytes != state->nextOffset || result.segmentCount != state->nextSequence ||
      (result.totalBytes != 0 && (!state->totalBytesSet || result.totalBytes != state->expectedTotalBytes))) {
    recordGuard.reportWithCode(StatusCode::kDataCorruption);
    return makeError(StatusCode::kDataCorruption, "RDMA pull result does not match received segments");
  }

  if (!state->explicitDestinationLayout) {
    uint32_t actualChecksum = 0;
    if (state->buffers.empty()) {
      actualChecksum = checksum(state->bytes);
    } else {
      uint32_t running = ~0u;
      uint64_t remaining = result.totalBytes;
      for (const auto &buffer : state->buffers) {
        auto length = std::min<uint64_t>(remaining, buffer.buffer().size());
        running = crc32c::extend(running, buffer.buffer().ptr(), length);
        remaining -= length;
        if (remaining == 0) {
          break;
        }
      }
      actualChecksum = ~running;
    }
    if (actualChecksum != result.checksum) {
      recordGuard.reportWithCode(StatusCode::kDataCorruption);
      return makeError(StatusCode::kDataCorruption, "RDMA pull checksum mismatch");
    }
  }

  RDMAPullData data;
  data.bytes = std::move(state->bytes);
  data.buffers = std::move(state->buffers);
  data.destinations = std::move(state->destinations);
  data.size = result.totalBytes;
  state->cancelled = true;
  recordGuard.succ();
  return data;
}

CoTryTask<RDMAPullSegmentRsp> RDMAPullReceiver::pull(serde::CallContext &ctx, const RDMAPullSegmentReq &req) {
  auto recordGuard = rdmaPullReceiveSegmentRecorder.record();
  if (UNLIKELY(!ctx.transport() || !ctx.transport()->ibSocket())) {
    recordGuard.reportWithCode(StatusCode::kInvalidArg);
    co_return makeError(StatusCode::kInvalidArg, "RDMA pull requires an RDMA transport");
  }

  std::shared_ptr<State> state;
  {
    std::lock_guard lock(mutex_);
    auto it = states_.find(req.transferId);
    if (it == states_.end()) {
      recordGuard.reportWithCode(StatusCode::kInvalidArg);
      co_return makeError(StatusCode::kInvalidArg, "unknown RDMA pull transfer");
    }
    state = it->second;
  }

  std::vector<RDMABuf> destinations;
  uint64_t sourceBytes = 0;
  bool staging = false;
  {
    std::lock_guard lock(state->mutex);
    if (state->cancelled || state->error) {
      recordGuard.reportWithCode(RPCCode::kRequestExpired);
      co_return makeError(RPCCode::kRequestExpired, "RDMA pull transfer is no longer active");
    }
    if (req.sources.empty()) {
      recordGuard.reportWithCode(StatusCode::kInvalidArg);
      co_return makeError(StatusCode::kInvalidArg, "invalid RDMA pull source count");
    }
    for (const auto &source : req.sources) {
      if (!source.valid() || source.size() == 0 || std::numeric_limits<uint64_t>::max() - sourceBytes < source.size()) {
        recordGuard.reportWithCode(StatusCode::kInvalidArg);
        co_return makeError(StatusCode::kInvalidArg, "invalid RDMA pull source");
      }
      sourceBytes += source.size();
    }
    if (state->inFlight || req.sequence != state->nextSequence || req.offset != state->nextOffset || sourceBytes == 0 ||
        sourceBytes > state->maxSegmentBytes || req.totalBytes > state->maxBytes || req.offset > req.totalBytes ||
        sourceBytes > req.totalBytes - req.offset) {
      recordGuard.reportWithCode(StatusCode::kInvalidArg);
      co_return makeError(StatusCode::kInvalidArg, "invalid RDMA pull segment");
    }
    if (state->totalBytesSet && state->expectedTotalBytes != req.totalBytes) {
      recordGuard.reportWithCode(StatusCode::kInvalidArg);
      co_return makeError(StatusCode::kInvalidArg, "RDMA pull total size changed");
    }
    state->totalBytesSet = true;
    state->expectedTotalBytes = req.totalBytes;

    if (state->explicitDestinationLayout) {
      uint64_t totalDestinationBytes = 0;
      std::vector<std::tuple<uint32_t, uint64_t, uint64_t>> ranges;
      ranges.reserve(req.destinations.size());
      for (const auto &destination : req.destinations) {
        auto index = state->destinationIndices.find(destination.destinationId);
        if (destination.length == 0 || index == state->destinationIndices.end() ||
            destination.offset > state->buffers[index->second].buffer().size() ||
            destination.length > state->buffers[index->second].buffer().size() - destination.offset ||
            std::numeric_limits<uint64_t>::max() - totalDestinationBytes < destination.length) {
          recordGuard.reportWithCode(StatusCode::kInvalidArg);
          co_return makeError(StatusCode::kInvalidArg, "invalid explicit RDMA pull destination span");
        }
        const uint64_t end = destination.offset + destination.length;
        auto overlaps = [&](const auto &range) {
          return destination.destinationId == std::get<0>(range) && destination.offset < std::get<2>(range) &&
                 std::get<1>(range) < end;
        };
        if (std::any_of(ranges.begin(), ranges.end(), overlaps) ||
            std::any_of(state->destinationRanges[destination.destinationId].begin(),
                        state->destinationRanges[destination.destinationId].end(),
                        [&](const auto &range) { return destination.offset < range.second && range.first < end; })) {
          recordGuard.reportWithCode(StatusCode::kInvalidArg);
          co_return makeError(StatusCode::kInvalidArg, "overlapping explicit RDMA pull destination span");
        }
        ranges.emplace_back(destination.destinationId, destination.offset, end);
        destinations.push_back(state->buffers[index->second].buffer().subrange(destination.offset, destination.length));
        totalDestinationBytes += destination.length;
      }
      if (totalDestinationBytes != sourceBytes) {
        recordGuard.reportWithCode(StatusCode::kInvalidArg);
        co_return makeError(StatusCode::kInvalidArg, "RDMA pull destination size does not match source");
      }
      for (const auto &[id, begin, end] : ranges) {
        state->destinationRanges[id].emplace_back(begin, end);
      }
    } else if (!req.destinations.empty()) {
      recordGuard.reportWithCode(StatusCode::kInvalidArg);
      co_return makeError(StatusCode::kInvalidArg, "unexpected explicit RDMA pull destination layout");
    } else if (!state->buffers.empty()) {
      uint64_t skip = req.offset;
      uint64_t remaining = sourceBytes;
      for (auto &owned : state->buffers) {
        if (skip >= owned.buffer().size()) {
          skip -= owned.buffer().size();
          continue;
        }
        auto length = std::min<uint64_t>(remaining, owned.buffer().size() - skip);
        destinations.push_back(owned.buffer().subrange(skip, length));
        remaining -= length;
        skip = 0;
        if (remaining == 0) {
          break;
        }
      }
      if (remaining != 0) {
        state->inFlight = false;
        recordGuard.reportWithCode(StatusCode::kInvalidArg);
        co_return makeError(StatusCode::kInvalidArg, "RDMA pull segment exceeds owned destination");
      }
    } else {
      staging = true;
    }
    state->inFlight = true;
  }

  std::optional<Status> transferError;
  std::string received;
  {
    RDMABuf stagingBuffer;
    if (staging) {
      auto allocateGuard = rdmaPullAllocateDestinationRecorder.record();
      stagingBuffer = co_await pool_->allocate(config_.post_timeout());
      if (UNLIKELY(!stagingBuffer)) {
        allocateGuard.reportWithCode(RPCCode::kRDMANoBuf);
        transferError = Status(RPCCode::kRDMANoBuf, "RDMA pull destination pool exhausted");
      } else {
        allocateGuard.succ();
        destinations.push_back(stagingBuffer.first(sourceBytes));
      }
    }

    if (!transferError) {
      std::lock_guard lock(state->mutex);
      if (state->cancelled) {
        transferError = Status(RPCCode::kRequestExpired, "RDMA pull transfer was cancelled");
      }
    }

    if (!transferError) {
      auto read = ctx.readTransmission();
      size_t destinationIndex = 0;
      size_t destinationOffset = 0;
      for (const auto &source : req.sources) {
        size_t remaining = source.size();
        std::vector<RDMABuf> sourceDestinations;
        while (remaining != 0) {
          if (UNLIKELY(destinationIndex >= destinations.size())) {
            transferError = Status(StatusCode::kInvalidArg, "RDMA pull destination layout is incomplete");
            break;
          }
          const auto &destination = destinations[destinationIndex];
          auto length = std::min(remaining, destination.size() - destinationOffset);
          sourceDestinations.push_back(destination.subrange(destinationOffset, length));
          destinationOffset += length;
          remaining -= length;
          if (destinationOffset == destination.size()) {
            ++destinationIndex;
            destinationOffset = 0;
          }
        }
        if (transferError) {
          break;
        }
        auto addResult = read.add(source, sourceDestinations);
        if (UNLIKELY(!addResult)) {
          transferError = std::move(addResult.error());
          break;
        }
      }
      if (!transferError && UNLIKELY(destinationIndex != destinations.size() || destinationOffset != 0)) {
        transferError = Status(StatusCode::kInvalidArg, "RDMA pull destination layout has trailing bytes");
      }
      if (!transferError) {
        auto admissionTimeout = config_.post_timeout();
        if (auto remaining = ctx.remainingTime()) {
          admissionTimeout = std::min(admissionTimeout, *remaining);
        }
        auto admissionGuard = rdmaPullReadAdmissionRecorder.record();
        const auto &port = ctx.transport()->ibSocket()->port();
        auto rdmaGuard =
            co_await rdmaControl_->acquireRead(port.dev()->id(), port.portNum(), read.totalBytes(), admissionTimeout);
        if (!rdmaGuard) {
          admissionGuard.reportWithCode(rdmaGuard.error().code());
          transferError = std::move(rdmaGuard.error());
        } else {
          admissionGuard.succ();
          {
            std::lock_guard lock(state->mutex);
            if (state->cancelled || ctx.isExpired()) {
              transferError = Status(RPCCode::kRequestExpired, "RDMA pull transfer expired before admission");
            } else {
              state->rdmaPosted = true;
              state->transport = ctx.transport();
            }
          }
          if (!transferError) {
            auto postGuard = rdmaPullReadPostRecorder.record();
            auto postResult = co_await read.post(config_.post_timeout());
            if (UNLIKELY(!postResult)) {
              postGuard.reportWithCode(postResult.error().code());
              transferError = std::move(postResult.error());
            } else if (staging) {
              postGuard.succ();
              received.assign(reinterpret_cast<const char *>(destinations.front().ptr()), destinations.front().size());
            } else {
              postGuard.succ();
            }
          }
        }
      }
    }
  }
  destinations.clear();  // Drop every in-flight slice before returning logical ownership.

  bool cancelled = false;
  {
    std::lock_guard lock(state->mutex);
    state->inFlight = false;
    state->rdmaPosted = false;
    state->transport.reset();
    if (transferError && !state->error) {
      state->error = *transferError;
    }
    cancelled = state->cancelled;
    if (!transferError && !cancelled) {
      if (staging) {
        state->bytes.append(received);
      }
      if (state->explicitDestinationLayout) {
        for (const auto &destination : req.destinations) {
          if (!state->destinations.empty() && state->destinations.back().destinationId == destination.destinationId &&
              state->destinations.back().offset + state->destinations.back().length == destination.offset &&
              uint64_t{state->destinations.back().length} + destination.length <= UINT32_MAX) {
            state->destinations.back().length += destination.length;
          } else {
            state->destinations.push_back(destination);
          }
        }
      }
      ++state->nextSequence;
      state->nextOffset += sourceBytes;
    }
  }
  if (cancelled) {
    state->inFlightDone.post();
  }
  if (transferError) {
    recordGuard.reportWithCode(transferError->code());
    co_return makeError(std::move(*transferError));
  }
  if (cancelled) {
    recordGuard.reportWithCode(RPCCode::kRequestExpired);
    co_return makeError(RPCCode::kRequestExpired, "RDMA pull transfer was cancelled");
  }

  recordGuard.succ();
  co_return RDMAPullSegmentRsp{};
}

RDMAPullReceiver::Ticket::~Ticket() { cancel(); }

RDMAPullReceiver::Ticket::Ticket(Ticket &&other) noexcept
    : receiver_(std::move(other.receiver_)),
      state_(std::move(other.state_)),
      request_(std::exchange(other.request_, {})) {}

RDMAPullReceiver::Ticket &RDMAPullReceiver::Ticket::operator=(Ticket &&other) noexcept {
  if (this != &other) {
    cancel();
    receiver_ = std::move(other.receiver_);
    state_ = std::move(other.state_);
    request_ = std::exchange(other.request_, {});
  }
  return *this;
}

Result<RDMAPullData> RDMAPullReceiver::Ticket::finish(const RDMAPullResult &result) {
  auto receiver = receiver_.lock();
  if (!receiver || !state_) {
    return makeError(StatusCode::kInvalidArg, "invalid RDMA pull ticket");
  }
  auto data = receiver->finish(request_.transferId, state_, result);
  if (data) {
    receiver_.reset();
    state_.reset();
    request_ = {};
  }
  return data;
}

CoTask<std::vector<OwnedRDMABuffer>> RDMAPullReceiver::Ticket::cancelAndTakeOwned() {
  if (!state_) {
    co_return std::vector<OwnedRDMABuffer>{};
  }
  auto state = state_;
  if (auto receiver = receiver_.lock()) {
    receiver->cancel(request_.transferId, state);
  } else {
    std::lock_guard lock(state->mutex);
    state->cancelled = true;
    state->bytes.clear();
  }
  bool wait = false;
  {
    std::lock_guard lock(state->mutex);
    wait = state->inFlight;
  }
  if (wait) {
    co_await folly::coro::co_withCancellation(folly::CancellationToken{}, state->inFlightDone);
  }
  std::vector<OwnedRDMABuffer> buffers;
  {
    std::lock_guard lock(state->mutex);
    buffers = std::move(state->buffers);
  }
  receiver_.reset();
  state_.reset();
  request_ = {};
  co_return buffers;
}

CoTask<std::vector<OwnedRDMABuffer>> RDMAPullReceiver::Ticket::cancelAndTakeOwned(Duration reclaimTimeout) {
  if (!state_) {
    co_return std::vector<OwnedRDMABuffer>{};
  }
  auto state = state_;
  if (auto receiver = receiver_.lock()) {
    receiver->cancel(request_.transferId, state);
  } else {
    std::lock_guard lock(state->mutex);
    state->cancelled = true;
    state->bytes.clear();
  }

  auto deadline = RelativeTime::now() + reclaimTimeout;
  TransportPtr transport;
  for (;;) {
    {
      std::lock_guard lock(state->mutex);
      if (!state->rdmaPosted) {
        break;
      }
      transport = state->transport;
    }
    if (RelativeTime::now() >= deadline) {
      {
        std::lock_guard lock(state->mutex);
        if (!state->rdmaPosted) {
          break;
        }
        transport = state->transport;
        if (transport) {
          transport->invalidate();
          if (auto *ibSocket = transport->ibSocket()) {
            ibSocket->forceQpError();
          }
        }
      }
      co_await folly::coro::co_withCancellation(folly::CancellationToken{}, state->inFlightDone);
      break;
    }
    co_await folly::coro::co_withCancellation(folly::CancellationToken{}, folly::coro::sleep(1_ms));
  }

  // A cancelled pre-admission segment cannot post, but it may still own
  // subranges. The caller can free its CUDA allocation as soon as IO returns
  // and the last public handle is dropped. Retire those MR references first.
  bool waitForViews;
  {
    std::lock_guard lock(state->mutex);
    waitForViews = state->hasCudaDestination && state->inFlight;
  }
  if (waitForViews) {
    co_await folly::coro::co_withCancellation(folly::CancellationToken{}, state->inFlightDone);
  }
  std::vector<OwnedRDMABuffer> buffers;
  {
    std::lock_guard lock(state->mutex);
    buffers = std::move(state->buffers);
  }
  receiver_.reset();
  state_.reset();
  request_ = {};
  co_return buffers;
}

void RDMAPullReceiver::Ticket::cancel() {
  if (auto receiver = receiver_.lock(); receiver && state_) {
    receiver->cancel(request_.transferId, state_);
  }
  receiver_.reset();
  state_.reset();
  request_ = {};
}

RDMAPullSender::RDMAPullSender(const RDMAPullConfig &config)
    : config_(config),
      pool_(RDMABufPool::create(config_.buffer_size(), config_.buffer_count())),
      configGuard_(config_.addCallbackGuard([this] {
        // A timed-out client may still be reading a recycled source buffer. Keep
        // all source MRs registered until shutdown; only pool growth is safe.
        if (config_.buffer_count() > pool_->bufCnt()) {
          pool_->setBufCnt(config_.buffer_count());
        }
      })) {}

CoTryTask<void> RDMAPullSender::sendSegment(serde::CallContext &ctx,
                                            const RDMAPullRequest &request,
                                            std::vector<RDMARemoteBuf> sources,
                                            std::vector<RDMAPullDestinationSpan> destinations,
                                            uint64_t sequence,
                                            uint64_t offset,
                                            uint64_t totalBytes) {
  auto recordGuard = rdmaPullSendSegmentRecorder.record();
  if (UNLIKELY(ctx.isExpired())) {
    recordGuard.reportWithCode(RPCCode::kRequestExpired);
    co_return makeError(RPCCode::kRequestExpired, "RDMA pull source request expired");
  }
  auto timeout = config_.reverse_rpc_timeout();
  if (auto remaining = ctx.remainingTime()) {
    timeout = std::min(timeout, *remaining);
  }
  if (UNLIKELY(timeout == Duration::zero())) {
    recordGuard.reportWithCode(RPCCode::kRequestExpired);
    co_return makeError(RPCCode::kRequestExpired, "RDMA pull source request expired");
  }

  RDMAPullSegmentReq req;
  req.transferId = request.transferId;
  req.sequence = sequence;
  req.offset = offset;
  req.totalBytes = totalBytes;
  req.sources = std::move(sources);
  req.destinations = std::move(destinations);

  UserRequestOptions options;
  options.timeout = timeout;
  options.closeTransportOnTimeout = false;
  serde::Timestamp timestamp;
  serde::ClientContext reverseCtx(ctx.transport());
  auto result = co_await RDMAPull<>::pull(reverseCtx, req, &options, &timestamp);
  if (UNLIKELY(!result)) {
    recordGuard.reportWithCode(result.error().code());
    co_return makeError(std::move(result.error()));
  }
  recordGuard.succ();
  co_return Void{};
}

CoTryTask<RDMAPullResult> RDMAPullSender::send(serde::CallContext &ctx,
                                               const RDMAPullRequest &request,
                                               std::string_view bytes) {
  auto recordGuard = rdmaPullSendRecorder.record();
  if (UNLIKELY(!request.valid() || request.explicitDestinationLayout || !ctx.transport() ||
               !ctx.transport()->ibSocket())) {
    recordGuard.reportWithCode(StatusCode::kInvalidArg);
    co_return makeError(StatusCode::kInvalidArg, "invalid RDMA pull request or transport");
  }
  auto maxTotalBytes = std::min<uint64_t>(request.maxTotalBytes, config_.max_transfer_size());
  if (UNLIKELY(bytes.size() > maxTotalBytes)) {
    recordGuard.reportWithCode(StatusCode::kInvalidArg);
    co_return makeError(StatusCode::kInvalidArg, "RDMA pull payload exceeds receiver limit");
  }

  const auto segmentBytes = std::min<size_t>({size_t(config_.segment_size()),
                                              size_t(config_.buffer_size()),
                                              size_t(request.maxSegmentBytes),
                                              size_t(UINT32_MAX)});
  if (UNLIKELY(segmentBytes == 0)) {
    recordGuard.reportWithCode(StatusCode::kInvalidArg);
    co_return makeError(StatusCode::kInvalidArg, "invalid RDMA pull segment size");
  }

  uint64_t sequence = 0;
  for (uint64_t offset = 0; offset < bytes.size(); offset += segmentBytes, ++sequence) {
    auto timeout = config_.reverse_rpc_timeout();
    if (auto remaining = ctx.remainingTime()) {
      timeout = std::min(timeout, *remaining);
    }
    if (UNLIKELY(timeout == Duration::zero())) {
      recordGuard.reportWithCode(RPCCode::kRequestExpired);
      co_return makeError(RPCCode::kRequestExpired, "RDMA pull source request expired");
    }
    auto length = std::min<size_t>(segmentBytes, bytes.size() - offset);
    auto allocateGuard = rdmaPullAllocateSourceRecorder.record();
    auto source = co_await pool_->allocate(timeout);
    if (UNLIKELY(!source)) {
      allocateGuard.reportWithCode(RPCCode::kRDMANoBuf);
      recordGuard.reportWithCode(RPCCode::kRDMANoBuf);
      co_return makeError(RPCCode::kRDMANoBuf, "RDMA pull source pool exhausted");
    }
    allocateGuard.succ();
    std::memcpy(source.ptr(), bytes.data() + offset, length);
    auto segmentResult =
        co_await sendSegment(ctx, request, {source.toRemoteBuf(0, length)}, {}, sequence, offset, bytes.size());
    if (UNLIKELY(!segmentResult)) {
      recordGuard.reportWithCode(segmentResult.error().code());
      co_return makeError(std::move(segmentResult.error()));
    }
  }

  auto crc = checksum(bytes);
  recordGuard.succ();
  co_return RDMAPullResult{request.transferId, bytes.size(), sequence, crc};
}

CoTryTask<RDMAPullResult> RDMAPullSender::sendBorrowed(serde::CallContext &ctx,
                                                       const RDMAPullRequest &request,
                                                       std::span<const RDMABuf> buffers) {
  auto recordGuard = rdmaPullSendBorrowedRecorder.record();
  if (UNLIKELY(!request.valid() || request.explicitDestinationLayout || !ctx.transport() ||
               !ctx.transport()->ibSocket())) {
    recordGuard.reportWithCode(StatusCode::kInvalidArg);
    co_return makeError(StatusCode::kInvalidArg, "invalid RDMA pull request or transport");
  }

  uint64_t totalBytes = 0;
  uint32_t runningChecksum = ~0u;
  for (const auto &source : buffers) {
    if (UNLIKELY(!source.valid() || std::numeric_limits<uint64_t>::max() - totalBytes < source.size())) {
      recordGuard.reportWithCode(StatusCode::kInvalidArg);
      co_return makeError(StatusCode::kInvalidArg, "invalid borrowed RDMA pull source");
    }
    totalBytes += source.size();
    runningChecksum = crc32c::extend(runningChecksum, source.ptr(), source.size());
  }
  auto maxTotalBytes = std::min<uint64_t>(request.maxTotalBytes, config_.max_transfer_size());
  if (UNLIKELY(totalBytes > maxTotalBytes)) {
    recordGuard.reportWithCode(StatusCode::kInvalidArg);
    co_return makeError(StatusCode::kInvalidArg, "RDMA pull payload exceeds receiver limit");
  }

  const auto segmentBytes = std::min<size_t>({size_t(config_.segment_size()),
                                              size_t(config_.buffer_size()),
                                              size_t(request.maxSegmentBytes),
                                              size_t(UINT32_MAX)});
  if (UNLIKELY(segmentBytes == 0)) {
    recordGuard.reportWithCode(StatusCode::kInvalidArg);
    co_return makeError(StatusCode::kInvalidArg, "invalid RDMA pull segment size");
  }

  uint64_t sequence = 0;
  uint64_t logicalOffset = 0;
  for (const auto &source : buffers) {
    for (size_t sourceOffset = 0; sourceOffset < source.size();) {
      auto length = std::min(segmentBytes, source.size() - sourceOffset);
      auto segmentResult = co_await sendSegment(ctx,
                                                request,
                                                {source.toRemoteBuf(sourceOffset, length)},
                                                {},
                                                sequence++,
                                                logicalOffset,
                                                totalBytes);
      if (UNLIKELY(!segmentResult)) {
        recordGuard.reportWithCode(segmentResult.error().code());
        co_return makeError(std::move(segmentResult.error()));
      }
      sourceOffset += length;
      logicalOffset += length;
    }
  }

  recordGuard.succ();
  co_return RDMAPullResult{request.transferId, totalBytes, sequence, ~runningChecksum};
}

CoTryTask<RDMAPullResult> RDMAPullSender::sendBorrowedExplicit(serde::CallContext &ctx,
                                                               const RDMAPullRequest &request,
                                                               std::span<const RDMABuf> buffers,
                                                               std::span<const RDMAPullDestinationSpan> destinations) {
  auto recordGuard = rdmaPullSendBorrowedRecorder.record();
  if (UNLIKELY(!request.valid() || !request.explicitDestinationLayout || !ctx.transport() ||
               !ctx.transport()->ibSocket())) {
    recordGuard.reportWithCode(StatusCode::kInvalidArg);
    co_return makeError(StatusCode::kInvalidArg, "invalid explicit RDMA pull request or transport");
  }

  uint64_t totalBytes = 0;
  for (const auto &source : buffers) {
    if (UNLIKELY(!source.valid() || source.empty() ||
                 std::numeric_limits<uint64_t>::max() - totalBytes < source.size())) {
      recordGuard.reportWithCode(StatusCode::kInvalidArg);
      co_return makeError(StatusCode::kInvalidArg, "invalid explicit RDMA pull source");
    }
    totalBytes += source.size();
  }
  uint64_t totalDestinationBytes = 0;
  for (const auto &destination : destinations) {
    if (UNLIKELY(destination.length == 0 ||
                 std::numeric_limits<uint64_t>::max() - totalDestinationBytes < destination.length)) {
      recordGuard.reportWithCode(StatusCode::kInvalidArg);
      co_return makeError(StatusCode::kInvalidArg, "invalid explicit RDMA pull destination");
    }
    totalDestinationBytes += destination.length;
  }
  auto maxTotalBytes = std::min<uint64_t>(request.maxTotalBytes, config_.max_transfer_size());
  if (UNLIKELY(totalBytes != totalDestinationBytes || totalBytes > maxTotalBytes)) {
    recordGuard.reportWithCode(StatusCode::kInvalidArg);
    co_return makeError(StatusCode::kInvalidArg, "explicit RDMA pull source and destination sizes differ");
  }

  std::vector<RDMARemoteBuf> sources;
  sources.reserve(buffers.size());
  for (const auto &source : buffers) {
    sources.push_back(source.toRemoteBuf());
  }
  if (totalBytes != 0) {
    auto segmentResult =
        co_await sendSegment(ctx,
                             request,
                             std::move(sources),
                             std::vector<RDMAPullDestinationSpan>(destinations.begin(), destinations.end()),
                             0,
                             0,
                             totalBytes);
    if (UNLIKELY(!segmentResult)) {
      recordGuard.reportWithCode(segmentResult.error().code());
      co_return makeError(std::move(segmentResult.error()));
    }
  }

  recordGuard.succ();
  co_return RDMAPullResult{request.transferId, totalBytes, totalBytes == 0 ? 0u : 1u, 0};
}

}  // namespace hf3fs::net
