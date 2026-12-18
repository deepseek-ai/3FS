#include <algorithm>
#include <array>
#include <atomic>
#include <folly/ScopeGuard.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/Collect.h>
#include <folly/experimental/coro/Sleep.h>
#include <gtest/gtest.h>
#include <netinet/in.h>
#include <random>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

#include "common/net/Client.h"
#include "common/net/IfAddrs.h"
#include "common/net/Server.h"
#include "meta_cache_directory/client/Directory.h"
#include "meta_cache_directory/server/DirectoryShard.h"
#include "meta_cache_directory/server/MetaCacheDirectoryService.h"
#include "tests/GtestHelpers.h"
#include "tests/meta_cache_directory/common/DirectoryTestHelpers.h"

namespace hf3fs::meta_cache_directory::test {

// Hardware-gated: samples the platform's aligned CPU-store / multi-QP RDMA-read
// contract on the actual NIC path. Passing is evidence, not a proof.
class TestDirectoryTable : public ::testing::Test {
 protected:
  void SetUp() override {
    if (!net::IBManager::initialized()) {
      auto started = net::IBManager::start(net::IBConfig{});
      if (!started) GTEST_SKIP() << "RDMA is unavailable: " << started.error().describe();
      ownsIb_ = true;
    }
    auto interfaces = net::IfAddrs::load();
    ASSERT_OK(interfaces);
    for (const auto &[name, info] : *interfaces) {
      if (info.up && (name.starts_with("en") || name.starts_with("eth"))) {
        interface_ = name;
        break;
      }
    }
    if (interface_.empty()) GTEST_SKIP() << "No Ethernet control interface";
  }

  void TearDown() override {
    if (ownsIb_) net::IBManager::stop();
  }

  // Observe only: the cold read itself must have started the connection.
  static CoTryTask<net::TransportPtr> awaitBackgroundConnection(net::Client &client,
                                                                const ShardDescriptor &descriptor) {
    const auto endpoint = net::AddressList::from(descriptor.addresses);
    const auto deadline = SteadyClock::now() + std::chrono::seconds(10);
    while (SteadyClock::now() < deadline) {
      for (const auto &ref : client.ioWorker().snapshotOutcomeTransports()) {
        auto transport = client.ioWorker().acquireOutcomeTransport(ref);
        if (transport && transport->endpoint() == endpoint && transport->isRDMA() && transport->ibSocket()->ready())
          co_return transport;
      }
      co_await folly::coro::sleep(std::chrono::milliseconds(1));
    }
    co_return makeError(RPCCode::kConnectTimeout, "background connection did not become ready");
  }

  bool ownsIb_ = false;
  String interface_;
};

TEST_F(TestDirectoryTable, SocketReadsCpuPublicationAndCannotWrite) {
  net::Server::Config config;
  config.set_groups_length(1);
  config.groups(0).set_network_type(net::Address::RDMA);
  config.groups(0).set_services({"MetaCacheDirectorySerde"});
  config.groups(0).listener().set_filter_list({interface_});
  config.groups(0).listener().set_listen_port(0);
  net::Server server(config);
  ASSERT_OK(server.setup());
  // Destruction order drains sockets before revoking registrations and memory.
  auto state = server::DirectoryShard::create(net::AddressList::from(server.groups().front()->addressList()), {0});
  ASSERT_OK(state);
  const auto &descriptor = (*state)->descriptor(0);
  for (const auto &device : net::IBDevice::all()) {
    auto rkey = descriptor.memory.getRkey(device->id());
    ASSERT_TRUE(rkey.has_value()) << device->name();
  }
  server::MetaCacheDirectoryService::ShardMap shards;
  shards.emplace(descriptor.shard, *state);
  ASSERT_OK(server.addSerdeService(std::make_unique<server::MetaCacheDirectoryService>(std::move(shards)), true));
  ASSERT_OK(server.start());
  net::Client::Config clientConfig;
  clientConfig.io_worker().transport_pool().set_max_connections(4);
  net::Client client(clientConfig);
  ASSERT_OK(client.start());
  client::RpcDirectory::Config directoryConfig;
  directoryConfig.set_rdma_read_timeout(1_s);
  client::RpcDirectory directory(client, directoryConfig);
  folly::coro::blockingWait([&]() -> CoTask<void> {
    CO_ASSERT_ERROR(co_await readWord(directory, descriptor, 0), RPCCode::kConnectRetryable);
    CO_ASSERT_OK(co_await awaitBackgroundConnection(client, descriptor));
    const auto prefillDeadline = SteadyClock::now() + std::chrono::seconds(10);
    size_t readyConnections = 0;
    while (SteadyClock::now() < prefillDeadline) {
      readyConnections = 0;
      for (const auto &ref : client.ioWorker().snapshotOutcomeTransports()) {
        auto transport = client.ioWorker().acquireOutcomeTransport(ref);
        if (transport && transport->endpoint() == net::AddressList::from(descriptor.addresses) && transport->isRDMA() &&
            transport->ibSocket()->ready())
          ++readyConnections;
      }
      if (readyConnections == 4) break;
      co_await folly::coro::sleep(std::chrono::milliseconds(1));
    }
    CO_ASSERT_EQ(readyConnections, 4);
    // Exercise high and low bits, LOCKED, concurrent QPs and the last word.
    constexpr std::array values{uint64_t{0}, uint64_t{0x123456789abcdef0}, kLocked, uint64_t{0x7edcba9876543210}};
    for (auto value : values) {
      std::atomic_ref((*state)->words()[0]).store(value, std::memory_order_seq_cst);
      std::vector<CoTryTask<uint64_t>> reads;
      for (size_t i = 0; i < 32; ++i) reads.push_back(readWord(directory, descriptor, 0));
      auto results = co_await folly::coro::collectAllRange(std::move(reads));
      for (const auto &result : results) {
        CO_ASSERT_OK(result);
        EXPECT_EQ(*result, value);
      }
    }
    {
      std::jthread publisher([&](std::stop_token stop) {
        size_t next = 0;
        while (!stop.stop_requested()) {
          std::atomic_ref((*state)->words()[0]).store(values[next++ % values.size()], std::memory_order_seq_cst);
        }
      });
      std::vector<CoTryTask<uint64_t>> reads;
      for (size_t i = 0; i < 2048; ++i) reads.push_back(readWord(directory, descriptor, 0));
      const auto observed = co_await folly::coro::collectAllRange(std::move(reads));
      for (const auto &value : observed) {
        CO_ASSERT_OK(value);
        EXPECT_NE(std::find(values.begin(), values.end(), *value), values.end()) << "Torn RDMA read: " << *value;
      }
    }
    const auto last = Layout::bucketsPerShard() - 1;
    std::atomic_ref((*state)->words()[last]).store(42, std::memory_order_seq_cst);
    auto end = co_await readWord(directory, descriptor, last);
    CO_ASSERT_OK(end);
    EXPECT_EQ(*end, 42);
    {
      // Reserve a loopback port without listening, so the first advertised
      // endpoint is definitely unreachable and the connection pool fails over.
      const int unavailable = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
      CO_ASSERT_GE(unavailable, 0);
      SCOPE_EXIT { ::close(unavailable); };
      sockaddr_in bound{};
      bound.sin_family = AF_INET;
      bound.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
      CO_ASSERT_EQ(::bind(unavailable, reinterpret_cast<sockaddr *>(&bound), sizeof(bound)), 0);
      socklen_t length = sizeof(bound);
      CO_ASSERT_EQ(::getsockname(unavailable, reinterpret_cast<sockaddr *>(&bound), &length), 0);
      auto redundant = descriptor;
      redundant.addresses.insert(redundant.addresses.begin(),
                                 net::Address{bound.sin_addr.s_addr, ntohs(bound.sin_port), net::Address::RDMA});
      clientConfig.io_worker().transport_pool().set_max_connections(1);
      client::RpcDirectory::Config failoverConfig;
      failoverConfig.set_rdma_read_timeout(2_s);
      client::RpcDirectory failover(client, failoverConfig);
      CO_ASSERT_ERROR(co_await readWord(failover, redundant, last), RPCCode::kConnectRetryable);
      CO_ASSERT_OK(co_await awaitBackgroundConnection(client, redundant));
      auto value = co_await readWord(failover, redundant, last);
      CO_ASSERT_OK(value);
      EXPECT_EQ(*value, 42);
      std::atomic_ref((*state)->words()[0]).store(43, std::memory_order_seq_cst);
      value = co_await readWord(failover, redundant, 0);
      CO_ASSERT_OK(value);
      EXPECT_EQ(*value, 43);
    }
    auto foreign = descriptor;
    foreign.instanceId = Uuid::random();
    CO_ASSERT_FALSE(co_await probeOne(directory, foreign));

    auto transport = co_await client.ioWorker().acquireTransport(net::AddressList::from(descriptor.addresses), 1_s);
    CO_ASSERT_OK(transport);
    auto sink = net::RDMABuf::allocate(sizeof(uint64_t));
    CO_ASSERT_TRUE(sink);
    *reinterpret_cast<uint64_t *>(sink.ptr()) = 99;
    net::IBSocket::RDMAReqBatch write((*transport)->ibSocket(), IBV_WR_RDMA_WRITE);
    CO_ASSERT_OK(write.add(descriptor.bucket(last), sink));
    CO_ASSERT_FALSE(co_await write.post(1_s)) << "Published directory MRs must reject remote writes";
    EXPECT_EQ(std::atomic_ref((*state)->words()[last]).load(), 42);
  }());
}

// Multiple buckets per shard, and several shards per server, in one transfer.
// Requests larger than one staging wave are split automatically; results stay
// aligned with the caller's order.
TEST_F(TestDirectoryTable, BatchedReadIsAlignedAndSplitsWaves) {
  net::Server::Config config;
  config.set_groups_length(1);
  config.groups(0).set_network_type(net::Address::RDMA);
  config.groups(0).set_services({"MetaCacheDirectorySerde"});
  config.groups(0).listener().set_filter_list({interface_});
  config.groups(0).listener().set_listen_port(0);
  net::Server server(config);
  ASSERT_OK(server.setup());
  // Two logical shards on one table: the descriptors differ only in `shard`, so
  // distinct local indices keep the words apart.
  auto state = server::DirectoryShard::create(net::AddressList::from(server.groups().front()->addressList()), {0, 1});
  ASSERT_OK(state);
  const auto first = (*state)->descriptor(0);
  const auto second = (*state)->descriptor(1);
  server::MetaCacheDirectoryService::ShardMap shards;
  shards.emplace(0, *state);
  shards.emplace(1, *state);
  ASSERT_OK(server.addSerdeService(std::make_unique<server::MetaCacheDirectoryService>(std::move(shards)), true));
  ASSERT_OK(server.start());
  net::Client::Config clientConfig;
  net::Client client(clientConfig);
  ASSERT_OK(client.start());
  client::RpcDirectory directory(client);
  client::RpcDirectory::Config quickConfig;
  quickConfig.set_rdma_read_timeout(1_s);
  client::RpcDirectory quick(client, quickConfig);
  const auto valueFor = [](uint64_t local) { return (0x9e3779b97f4a7c15ULL * (local + 1)) & (kVersionLimit - 1); };

  folly::coro::blockingWait([&]() -> CoTask<void> {
    CO_ASSERT_ERROR(co_await readWord(directory, first, 0), RPCCode::kConnectRetryable);
    auto ready = co_await awaitBackgroundConnection(client, first);
    CO_ASSERT_OK(ready);
    auto words = (*state)->words();
    // 2049 buckets span more than one staging wave and leave the last one
    // partial. Shuffling proves positional alignment rather than sorting.
    std::vector<uint64_t> buckets;
    buckets.reserve(2050);
    for (uint64_t index = 0; index < 2049; ++index) {
      const auto local = index * 8191;
      words[local] = valueFor(local);
      buckets.push_back(local);
    }
    buckets.push_back(buckets.front());  // duplicates stay in place too
    std::mt19937_64 random(20261025);
    std::shuffle(buckets.begin(), buckets.end(), random);
    auto values = co_await readOne(directory, first, buckets);
    CO_ASSERT_OK(values);
    CO_ASSERT_EQ(values->size(), buckets.size());
    for (size_t index = 0; index < buckets.size(); ++index)
      EXPECT_EQ((*values)[index], valueFor(Layout::localBucket(buckets[index]))) << "bucket " << buckets[index];
    {
      // A repeated bucket may land in several waves and observe several instants,
      // but every 8-byte read must be one whole published word.
      constexpr std::array published{uint64_t{7}, uint64_t{0x123456789abcdef0}, kLocked};
      const auto local = 4096;
      // Publish before any read: the slot starts at zero, which the reads
      // could otherwise observe before the publisher thread first runs.
      std::atomic_ref<uint64_t>(words[local]).store(published[0], std::memory_order_seq_cst);
      std::jthread publisher([&](std::stop_token stop) {
        size_t next = 1;
        while (!stop.stop_requested())
          std::atomic_ref<uint64_t>(words[local])
              .store(published[next++ % published.size()], std::memory_order_seq_cst);
      });
      const std::vector<uint64_t> repeated(1200, local);
      auto observed = co_await readOne(directory, first, repeated);
      CO_ASSERT_OK(observed);
      CO_ASSERT_EQ(observed->size(), repeated.size());
      for (auto word : *observed)
        EXPECT_NE(std::find(published.begin(), published.end(), word), published.end()) << "Torn RDMA read: " << word;
    }
    {
      // One transfer serves both shards of the node: the WRs carry each
      // descriptor's own rkey. Interleaved reads keep their positions.
      std::vector<client::WordRead> reads;
      for (uint64_t index = 0; index < 16; ++index) {
        const auto firstLocal = 3000 + index;
        const auto secondLocal = 7000 + index;
        words[firstLocal] = valueFor(firstLocal);
        words[secondLocal] = valueFor(secondLocal);
        reads.push_back({&first, firstLocal});
        reads.push_back({&second, Layout::bucketsPerShard() + secondLocal});
      }
      std::vector<Result<uint64_t>> batch(reads.size(), uint64_t{0});
      co_await directory.readWords(reads, batch);
      for (uint64_t index = 0; index < 16; ++index) {
        CO_ASSERT_OK(batch[2 * index]);
        CO_ASSERT_OK(batch[2 * index + 1]);
        EXPECT_EQ(*batch[2 * index], valueFor(3000 + index));
        EXPECT_EQ(*batch[2 * index + 1], valueFor(7000 + index));
      }
    }
    {
      // Batched liveness probes share one RPC per server and report per item.
      auto probed = co_await directory.probeBatch({first, second});
      CO_ASSERT_OK(probed);
      CO_ASSERT_EQ(probed->size(), 2);
      CO_ASSERT_OK((*probed)[0]);
      CO_ASSERT_OK((*probed)[1]);
      auto stale = second;
      stale.instanceId = Uuid::random();
      auto mixed = co_await directory.probeBatch({first, stale});
      CO_ASSERT_OK(mixed);
      CO_ASSERT_OK((*mixed)[0]);
      CO_ASSERT_ERROR((*mixed)[1], StatusCode::kInvalidArg);
    }
    {
      // Reserve a loopback port without listening: this group never reaches a
      // directory, while the healthy group must still return its words.
      const int unavailable = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
      CO_ASSERT_GE(unavailable, 0);
      SCOPE_EXIT { ::close(unavailable); };
      sockaddr_in bound{};
      bound.sin_family = AF_INET;
      bound.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
      CO_ASSERT_EQ(::bind(unavailable, reinterpret_cast<sockaddr *>(&bound), sizeof(bound)), 0);
      socklen_t length = sizeof(bound);
      CO_ASSERT_EQ(::getsockname(unavailable, reinterpret_cast<sockaddr *>(&bound), &length), 0);
      auto unreachable = first;
      unreachable.addresses = {net::Address{bound.sin_addr.s_addr, ntohs(bound.sin_port), net::Address::RDMA}};
      // An empty request never touches the network, even on an unreachable node.
      auto empty = co_await readOne(quick, unreachable, {});
      CO_ASSERT_OK(empty);
      EXPECT_TRUE(empty->empty());
      const std::array reads{client::WordRead{&unreachable, 3000}, client::WordRead{&first, 3000}};
      std::array<Result<uint64_t>, 2> batch{uint64_t{0}, uint64_t{0}};
      co_await quick.readWords(reads, batch);
      CO_ASSERT_FALSE(batch[0]);
      CO_ASSERT_OK(batch[1]);
      EXPECT_EQ(*batch[1], valueFor(3000));
    }
    {
      // Only two 128-byte slots: a larger request must roll back both partial
      // acquisitions, and a later request can use all 32 words on the same QP.
      client::RpcDirectory::Config limitedConfig;
      CO_ASSERT_TRUE(limitedConfig.read_buffer().set_bytes_per_shard(256_B));
      CO_ASSERT_TRUE(limitedConfig.read_buffer().set_shards(1));
      client::RpcDirectory limited(client, limitedConfig);
      CO_ASSERT_ERROR(co_await readOne(limited, first, std::vector<uint64_t>(33, 3000)), RPCCode::kRDMANoBuf);
      auto recovered = co_await readOne(limited, first, std::vector<uint64_t>(32, 3000));
      CO_ASSERT_OK(recovered);
      EXPECT_EQ(*recovered, std::vector<uint64_t>(32, valueFor(3000)));
      EXPECT_EQ(client.ioWorker().tryAcquireTransport(net::AddressList::from(first.addresses)), *ready);
    }
    // A bucket of another shard, or one outside the layout, is a caller error.
    CO_ASSERT_ERROR(co_await readOne(directory, first, {Layout::bucketsPerShard()}), StatusCode::kInvalidArg);
    CO_ASSERT_ERROR(co_await readOne(directory, first, {Layout::bucketCount()}), StatusCode::kInvalidArg);
    {
      const std::array reads{client::WordRead{&first, Layout::bucketsPerShard()}, client::WordRead{&first, 3000}};
      std::array<Result<uint64_t>, 2> batch{uint64_t{0}, uint64_t{0}};
      co_await directory.readWords(reads, batch);
      CO_ASSERT_ERROR(batch[0], StatusCode::kInvalidArg);
      CO_ASSERT_OK(batch[1]);
      EXPECT_EQ(*batch[1], valueFor(3000));
    }
    {
      // A new logical identity keeps the existing registered memory and does
      // not replace the sibling shard's identity or its published words.
      const auto next = (*state)->rearm(0);
      EXPECT_EQ(next.memory, first.memory);
      EXPECT_EQ((*state)->descriptor(1), second);
      auto probed = co_await directory.probeBatch({first, next, second});
      CO_ASSERT_OK(probed);
      CO_ASSERT_EQ(probed->size(), 3);
      CO_ASSERT_ERROR((*probed)[0], StatusCode::kInvalidArg);
      CO_ASSERT_OK((*probed)[1]);
      CO_ASSERT_OK((*probed)[2]);
      auto value = co_await readWord(directory, next, 3000);
      CO_ASSERT_OK(value);
      EXPECT_EQ(*value, valueFor(3000));
    }
  }());
}

}  // namespace hf3fs::meta_cache_directory::test
