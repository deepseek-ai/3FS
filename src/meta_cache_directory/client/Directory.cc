#include "Directory.h"

#include <algorithm>
#include <cstring>
#include <folly/ScopeGuard.h>
#include <folly/experimental/coro/Collect.h>
#include <folly/small_vector.h>
#include <map>
#include <span>
#include <type_traits>
#include <utility>

#include "common/monitor/Recorder.h"
#include "common/net/Client.h"
#include "common/net/Transport.h"
#include "common/net/ib/IBSocket.h"
#include "meta_cache_directory/common/SerdeService.h"

namespace hf3fs::meta_cache_directory::client {
namespace {
monitor::LatencyRecorder beginLatency("meta_cache_directory.client.begin_latency");
monitor::LatencyRecorder finishLatency("meta_cache_directory.client.finish_latency");

// Shards served by one node share one address list, so items are grouped by the
// descriptor endpoints and each group becomes one batch RPC.
using AddressKey = std::vector<uint64_t>;

AddressKey addressKey(const ShardDescriptor &descriptor) {
  AddressKey key;
  key.reserve(descriptor.addresses.size());
  for (const auto &address : descriptor.addresses) key.push_back(uint64_t(address));
  return key;
}

const ShardDescriptor &descriptorOf(const ShardDescriptor &descriptor) { return descriptor; }
template <typename Request>
const ShardDescriptor &descriptorOf(const Request &request) {
  return request.descriptor;
}

// Descriptors come from validated control records, so grouping never fails.
template <typename Request>
std::map<AddressKey, std::vector<size_t>> groupByServer(const std::vector<Request> &requests) {
  std::map<AddressKey, std::vector<size_t>> groups;
  for (size_t index = 0; index < requests.size(); ++index) {
    const auto &descriptor = descriptorOf(requests[index]);
    descriptor.check();
    groups[addressKey(descriptor)].push_back(index);
  }
  return groups;
}

ReadSessionItem readSessionItem(ReadSessionBatch &batch) {
  ReadSessionItem item;
  item.shard = batch.descriptor.shard;
  item.instanceId = batch.descriptor.instanceId;
  item.inodes = std::move(batch.inodes);
  return item;
}

// Group by server, send once per group, then scatter results to the original
// positions. A failed node never discards another node's send observation.
template <typename Req, typename ItemResult, typename Request, typename MakeItem, typename Call>
CoTryTask<std::vector<ItemResult>> batchRpc(net::Client &rpc,
                                            Duration timeout,
                                            std::vector<Request> requests,
                                            MakeItem makeItem,
                                            Call call) {
  using ItemStatus = std::conditional_t<std::is_same_v<ItemResult, BeginResult>, Result<Void>, ItemResult>;
  // Every slot is assigned below: each request belongs to exactly one group.
  std::vector<ItemResult> results(requests.size(), ItemResult{makeError(StatusCode::kUnknown)});
  const auto groups = groupByServer(requests);
  auto assign = [&](size_t index, ItemStatus status, bool mayHaveBeenSent) {
    if constexpr (std::is_same_v<ItemResult, BeginResult>)
      results[index] = BeginResult{std::move(status), mayHaveBeenSent};
    else
      results[index] = std::move(status);
  };
  auto sendGroup = [&](const std::vector<size_t> &indices) -> CoTask<void> {
    Req request;
    request.items.reserve(indices.size());
    for (auto index : indices) request.items.push_back(makeItem(requests[index]));

    auto context = rpc.serdeCtx(net::AddressList::from(descriptorOf(requests[indices.front()]).addresses));
    // Only a context that explicitly observes the pre-send path may prove this
    // false. A context without that observation must remain conservative.
    bool mayHaveBeenSent = true;
    net::UserRequestOptions options;
    options.timeout = timeout;
    options.sendRetryTimes = 0;
    options.mayHaveBeenSent = &mayHaveBeenSent;
    auto response = co_await call(context, request, &options);
    std::optional<Status> groupError;
    if (!response) {
      groupError = response.error();
    } else if (response->results.size() != indices.size()) {
      groupError = Status(StatusCode::kDataCorruption, "cache directory batch size mismatch");
    }
    if (groupError) {
      for (auto index : indices) assign(index, makeError(*groupError), mayHaveBeenSent);
      co_return;
    }
    for (size_t offset = 0; offset < indices.size(); ++offset)
      assign(indices[offset], std::move(response->results[offset]), true);
  };

  // Groups own disjoint result slots. Join every call before request/result
  // storage is destroyed, including failed mutations and partially sent batches.
  if (groups.size() == 1) {
    co_await sendGroup(groups.begin()->second);
  } else {
    std::vector<CoTask<void>> tasks;
    tasks.reserve(groups.size());
    for (const auto &[address, indices] : groups) tasks.push_back(sendGroup(indices));
    co_await folly::coro::collectAllRange(std::move(tasks));
  }
  co_return results;
}

constexpr size_t kWordsPerSlot = ReadBufferPool::kWordsPerSlot;

// A bucket outside the layout or of another shard fails that read only:
// descriptor.bucket() treats it as a fatal contract violation.
bool owns(const ShardDescriptor &descriptor, uint64_t bucket) {
  return bucket < Layout::bucketCount() && Layout::shardFor(bucket) == descriptor.shard;
}

// Shards served by one node share one address list, so their reads share one
// connection and one batch.
bool serverBefore(const ShardDescriptor &a, const ShardDescriptor &b) {
  return &a != &b &&
         std::lexicographical_compare(a.addresses.begin(), a.addresses.end(), b.addresses.begin(), b.addresses.end());
}
bool sameServer(const ShardDescriptor &a, const ShardDescriptor &b) { return &a == &b || a.addresses == b.addresses; }

struct ReadConnection {
  net::TransportPtr transport;
  net::IBSocket *socket = nullptr;
};

// Never waits for a connection. A ready connection without RDMA bypasses the
// cache and stays usable for RPCs.
Result<ReadConnection> connect(net::Client &rpc, const ShardDescriptor &descriptor) {
  auto transport = rpc.ioWorker().tryAcquireTransport(net::AddressList::from(descriptor.addresses));
  if (!transport) return makeError(RPCCode::kConnectRetryable);
  auto *socket = transport->ibSocket();
  if (!socket) {
    XLOGF_EVERY_MS(WARN,
                   60000,
                   "Cache directory connection has no RDMA socket; reads bypass the cache. "
                   "Check directory addresses and force_use_tcp: {}",
                   transport->describe());
    return makeError(RPCCode::kConnectRetryable, "directory has no ready RDMA connection");
  }
  return ReadConnection{std::move(transport), socket};
}

// Posts one wave of a server group; the i-th added word is staged in one of the
// fixed 128-byte leases, which the caller holds across waves. add() can fail
// even when the descriptor itself validates (the remote rkey for this
// connection's device may be missing), so an add failure is confined to its
// read. post() consumes all terminal completions before returning, including
// error draining, so the slots can be reused afterwards.
CoTryTask<void> postWave(net::IBSocket &socket,
                         std::span<const ReadBufferPool::Lease> buffers,
                         std::span<const WordRead> reads,
                         std::span<const uint32_t> wave,
                         std::span<Result<uint64_t>> words,
                         std::vector<uint32_t> &added,
                         Duration timeout) {
  net::IBSocket::RDMAReqBatch batch(&socket, IBV_WR_RDMA_READ);
  batch.reserve(wave.size(), wave.size());
  added.clear();
  for (auto index : wave) {
    const auto position = added.size();
    auto result = batch.add(
        reads[index].descriptor->bucket(reads[index].bucket),
        buffers[position / kWordsPerSlot].buffer((position % kWordsPerSlot) * sizeof(uint64_t), sizeof(uint64_t)));
    if (!result) {
      words[index] = makeError(std::move(result).error());
      continue;
    }
    added.push_back(index);
  }
  if (added.empty()) co_return Void{};

  CO_RETURN_ON_ERROR(co_await batch.post(timeout));
  for (size_t position = 0; position < added.size(); ++position) {
    uint64_t value;
    std::memcpy(&value,
                buffers[position / kWordsPerSlot].data() + (position % kWordsPerSlot) * sizeof(uint64_t),
                sizeof(value));
    words[added[position]] = value;
  }
  co_return Void{};
}

}  // namespace

const RpcDirectory::Config RpcDirectory::kDefaultConfig;

RpcDirectory::RpcDirectory(net::Client &rpc, const Config &config)
    : rpc_(rpc),
      config_(config),
      buffers_(config.read_buffer()) {}

CoTryTask<std::vector<BeginResult>> RpcDirectory::beginBatch(std::vector<Registration> requests) {
  const auto started = BootClock::now();
  SCOPE_EXIT { beginLatency.addSample(BootClock::now() - started); };
  co_return co_await batchRpc<BeginReq, BeginResult>(
      rpc_,
      config_.timeout(),
      std::move(requests),
      [](Registration &r) {
        BeginItem item;
        item.shard = r.descriptor.shard;
        item.instanceId = r.descriptor.instanceId;
        item.attempt = r.attempt;
        item.buckets = std::move(r.buckets);
        item.commitFence = r.commitFence;
        return item;
      },
      [](auto &ctx, const BeginReq &req, auto *opts) { return MetaCacheDirectorySerde<>::begin(ctx, req, opts); });
}

CoTryTask<std::vector<Result<Void>>> RpcDirectory::finishBatch(std::vector<Completion> requests) {
  const auto started = BootClock::now();
  SCOPE_EXIT { finishLatency.addSample(BootClock::now() - started); };
  co_return co_await batchRpc<FinishReq, Result<Void>>(
      rpc_,
      config_.timeout(),
      std::move(requests),
      [](const Completion &c) {
        FinishItem item;
        item.shard = c.descriptor.shard;
        item.instanceId = c.descriptor.instanceId;
        item.attempt = c.attempt;
        item.upperBound = c.upperBound;
        return item;
      },
      [](auto &ctx, const FinishReq &req, auto *opts) { return MetaCacheDirectorySerde<>::finish(ctx, req, opts); });
}

CoTask<void> RpcDirectory::readWords(std::span<const WordRead> reads, std::span<Result<uint64_t>> words) {
  XLOGF_IF(FATAL, reads.size() != words.size(), "cache directory read: {} reads, {} words", reads.size(), words.size());
  // A single word takes the point path: one staging slot and one WR, no grouping.
  return reads.size() == 1 ? readOne(reads.front(), words.front()) : readMany(reads, words);
}

CoTask<void> RpcDirectory::readOne(const WordRead &read, Result<uint64_t> &word) {
  XLOGF_IF(FATAL, !read.descriptor, "cache directory read without a shard descriptor");
  const auto &descriptor = *read.descriptor;
  descriptor.check();
  if (!owns(descriptor, read.bucket)) {
    word = makeError(StatusCode::kInvalidArg, "cache directory bucket does not belong to the shard");
    co_return;
  }
  auto connection = connect(rpc_, descriptor);
  if (!connection) {
    word = makeError(std::move(connection).error());
    co_return;
  }
  auto lease = buffers_.tryAcquire();
  if (!lease) {
    word = makeError(RPCCode::kRDMANoBuf);
    co_return;
  }
  net::IBSocket::RDMAReqBatch batch(connection->socket, IBV_WR_RDMA_READ);
  if (auto added = batch.add(descriptor.bucket(read.bucket), lease->buffer(0, sizeof(uint64_t))); !added) {
    word = makeError(std::move(added).error());
    co_return;
  }
  // post() drains terminal completions on errors too: the lease outlives every
  // in-flight WR, and a timeout never recycles a slot still being written.
  auto posted = co_await batch.post(config_.rdma_read_timeout());
  if (!posted) {
    connection->transport->invalidate();
    word = makeError(std::move(posted).error());
    co_return;
  }
  uint64_t value;
  std::memcpy(&value, lease->data(), sizeof(value));
  word = value;
}

CoTask<void> RpcDirectory::readMany(std::span<const WordRead> reads, std::span<Result<uint64_t>> words) {
  // Valid reads, ordered by server; the original position breaks ties, so the
  // reads of one server keep the caller's order.
  std::vector<uint32_t> order;
  order.reserve(reads.size());
  const ShardDescriptor *checked = nullptr;
  for (uint32_t index = 0; index < reads.size(); ++index) {
    const auto *descriptor = reads[index].descriptor;
    XLOGF_IF(FATAL, !descriptor, "cache directory read without a shard descriptor");
    if (descriptor != checked) {
      descriptor->check();
      checked = descriptor;
    }
    if (!owns(*descriptor, reads[index].bucket)) {
      words[index] = makeError(StatusCode::kInvalidArg, "cache directory bucket does not belong to the shard");
      continue;
    }
    order.push_back(index);
  }
  auto before = [&](uint32_t a, uint32_t b) {
    const auto &x = *reads[a].descriptor;
    const auto &y = *reads[b].descriptor;
    if (serverBefore(x, y)) return true;
    if (serverBefore(y, x)) return false;
    return a < b;
  };
  if (!std::is_sorted(order.begin(), order.end(), before)) std::sort(order.begin(), order.end(), before);

  const auto timeout = config_.rdma_read_timeout();
  auto fail = [&](std::span<const uint32_t> indices, const Status &status) {
    for (auto index : indices) words[index] = makeError(status);
  };
  // Staging slots are reused across sequential waves and server groups.
  folly::small_vector<ReadBufferPool::Lease, 4> buffers;
  std::vector<uint32_t> added;
  for (size_t begin = 0; begin < order.size();) {
    const auto &server = *reads[order[begin]].descriptor;
    auto end = begin + 1;
    while (end < order.size() && sameServer(server, *reads[order[end]].descriptor)) ++end;
    const auto group = std::span<const uint32_t>(order).subspan(begin, end - begin);
    begin = end;

    auto connection = connect(rpc_, server);
    if (!connection) {
      fail(group, connection.error());
      continue;
    }
    // Take staging slots only for a ready connection. A partial acquisition
    // returns this group's new slots and keeps the reusable earlier ones.
    const auto needed = (std::min(group.size(), kBatchWords) + kWordsPerSlot - 1) / kWordsPerSlot;
    const auto previous = buffers.size();
    while (buffers.size() < needed) {
      auto lease = buffers_.tryAcquire();
      if (!lease) break;
      buffers.push_back(std::move(*lease));
    }
    if (buffers.size() < needed) {
      buffers.erase(buffers.begin() + previous, buffers.end());
      fail(group, Status(RPCCode::kRDMANoBuf));
      continue;
    }
    added.reserve(std::min(group.size(), kBatchWords));
    for (size_t first = 0; first < group.size(); first += kBatchWords) {
      const auto wave = group.subspan(first, std::min(kBatchWords, group.size() - first));
      auto posted = co_await postWave(*connection->socket,
                                      std::span<const ReadBufferPool::Lease>(buffers.data(), buffers.size()),
                                      reads,
                                      wave,
                                      words,
                                      added,
                                      timeout);
      if (!posted) {
        connection->transport->invalidate();
        // A failed wave fails the whole server group, completed waves included.
        fail(group, posted.error());
        break;
      }
    }
  }
}

CoTryTask<std::vector<Result<Void>>> RpcDirectory::probeBatch(std::vector<ShardDescriptor> descriptors) {
  // A probe has no side effect, so a failed group only fails its own items.
  return batchRpc<ProbeBatchReq, Result<Void>>(
      rpc_,
      config_.timeout(),
      std::move(descriptors),
      [](const ShardDescriptor &d) {
        ProbeItem item;
        item.shard = d.shard;
        item.instanceId = d.instanceId;
        return item;
      },
      [](auto &ctx, const ProbeBatchReq &req, auto *opts) {
        return MetaCacheDirectorySerde<>::probeBatch(ctx, req, opts);
      });
}

CoTryTask<std::vector<Result<Void>>> RpcDirectory::reportReadSessions(std::vector<ReadSessionBatch> batches) {
  co_return co_await batchRpc<ReportReadSessionsReq, Result<Void>>(
      rpc_,
      config_.timeout(),
      std::move(batches),
      readSessionItem,
      [](auto &ctx, const ReportReadSessionsReq &req, auto *opts) {
        return MetaCacheDirectorySerde<>::reportReadSessions(ctx, req, opts);
      });
}

CoTryTask<std::vector<Result<ReadSessionReply>>> RpcDirectory::queryReadSessions(
    std::vector<ReadSessionBatch> batches) {
  co_return co_await batchRpc<QueryReadSessionsReq, Result<ReadSessionReply>>(
      rpc_,
      config_.timeout(),
      std::move(batches),
      readSessionItem,
      [](auto &ctx, const QueryReadSessionsReq &req, auto *opts) {
        return MetaCacheDirectorySerde<>::queryReadSessions(ctx, req, opts);
      });
}

}  // namespace hf3fs::meta_cache_directory::client
