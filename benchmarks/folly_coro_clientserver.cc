#include <boost/core/ignore_unused.hpp>
#include <common/utils/UtcTime.h>
#include <folly/Benchmark.h>
#include <folly/Portability.h>
#include <folly/executors/CPUThreadPoolExecutor.h>
#include <folly/executors/IOThreadPoolExecutor.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/BoundedQueue.h>
#include <folly/experimental/coro/Collect.h>
#include <folly/experimental/coro/CurrentExecutor.h>
#include <folly/experimental/coro/Task.h>
#include <folly/experimental/coro/UnboundedQueue.h>
#include <folly/futures/Barrier.h>
#include <folly/init/Init.h>
#include <folly/io/coro/ServerSocket.h>
#include <folly/io/coro/Transport.h>
#include <folly/logging/xlog.h>
#include <folly/net/NetworkSocket.h>
#include <folly/stats/TDigest.h>
#include <numeric>
#include <optional>

constexpr int kMsgSize = 128;
constexpr int kProcBatchSize = 8;

static folly::TDigest mergedDigest(10000);

DEFINE_bool(enable_client_start_barrier, false, "Wait until all clients start");

struct WorkItem {
  WorkItem(folly::fbstring str)
      : data(std::move(str)) {}
  folly::fbstring data;
};

using UnboundedWorkQueueMPMC = folly::coro::UnboundedQueue<WorkItem *>;
using Result = std::pair<int64_t, folly::TDigest>;

int64_t procWorkItem(const WorkItem *work, folly::TDigest &elapsedDigest, std::vector<double> &elapsedTimes) {
  int64_t value;
  int64_t timestamp;
  sscanf(work->data.c_str(), "%ld %ld", &value, &timestamp);

  int64_t now = hf3fs::UtcClock::now().toMicroseconds();
  double elapsedMicro = now - timestamp;
  elapsedTimes.push_back((elapsedMicro > 0 ? elapsedMicro : 0));

  if (elapsedTimes.size() > 100) {
    elapsedDigest = elapsedDigest.merge(elapsedTimes);
    elapsedTimes.clear();
  }

  return value;
}

folly::coro::Task<Result> procWorker(UnboundedWorkQueueMPMC &workQueue, unsigned id) {
  int64_t s = 0;
  folly::TDigest elapsedDigest(100);
  std::vector<double> elapsedTimes;

  boost::ignore_unused(id);
  XLOGF(DBG, "proc worker started {}\n", s);

  while (true) {
    auto work = co_await workQueue.dequeue();
    if (work == nullptr) break;
    s += procWorkItem(work, elapsedDigest, elapsedTimes);
    delete work;
  }

  elapsedDigest = elapsedDigest.merge(elapsedTimes);

  XLOGF(DBG, "proc {} server sum {}\n", id, s);
  co_return {s, std::move(elapsedDigest)};
}

folly::coro::Task<Result> batchProcWorker(UnboundedWorkQueueMPMC &workQueue, unsigned id) {
  int64_t s = 0;
  WorkItem *work;
  folly::TDigest elapsedDigest(100);
  std::vector<double> elapsedTimes;

  boost::ignore_unused(id);

  while (true) {
    for (int i = 0; i < kProcBatchSize; i++) {
      if (i == 0) {
        co_await workQueue.dequeue(work);
      } else if (!workQueue.try_dequeue(work)) {
        break;
      }

      if (work == nullptr) goto exit;

      s += procWorkItem(work, elapsedDigest, elapsedTimes);
      delete work;
    }
  }

exit:
  elapsedDigest = elapsedDigest.merge(elapsedTimes);

  XLOGF(DBG, "proc {} server sum {}\n", id, s);
  co_return {s, std::move(elapsedDigest)};
}

folly::coro::Task<void> doRecvMsg(UnboundedWorkQueueMPMC &workQueue, std::unique_ptr<folly::coro::Transport> &sock) {
  folly::IOBufQueue bufQueue(folly::IOBufQueue::cacheChainLength());
  constexpr size_t kNewAllocSize = 4 * 1024;

  while (true) {
    while (bufQueue.chainLength() < kMsgSize) {
      size_t readRes =
          co_await sock->read(bufQueue, kMsgSize - bufQueue.chainLength(), kNewAllocSize, std::chrono::milliseconds(0));
      if (readRes == 0) {  // disconnected
        CHECK_EQ(bufQueue.chainLength(), 0) << "error: non-empty buf queue, length " << bufQueue.chainLength();
        co_return;
      }
    }

    CHECK_GE(bufQueue.chainLength(), kMsgSize);

    /* a simple version: read into a fbstring
        folly::fbstring str(kMsgSize, '\0');
        size_t readRes = co_await sock->read(folly::MutableStringPiece(str.begin(), str.end()),
       std::chrono::milliseconds(0)); if (readRes == 0) co_return;
    */
    auto buf = bufQueue.split(kMsgSize);
    auto str = buf->moveToFbString();
    auto work = new WorkItem(std::move(str));
    XLOGF(DBG, "recv str {} work {}\n", work->data.c_str(), (void *)work);
    workQueue.enqueue(std::move(work));
  }
}

folly::coro::Task<void> netWorker(folly::EventBase *eventBase, UnboundedWorkQueueMPMC &workQueue, int fd) {
  XLOGF(DBG, "create socket from fd {}\n", fd);

  auto cs = std::make_unique<folly::coro::Transport>(
      eventBase,
      folly::AsyncSocket::newSocket(eventBase, folly::NetworkSocket::fromFd(fd)));

  XLOGF(DBG, "new socket from fd {}\n", fd);

  co_await doRecvMsg(workQueue, cs);

  XLOGF(DBG, "net worker exits, fd {}\n", fd);
}

folly::coro::Task<void> acceptWorker(folly::IOThreadPoolExecutor &acceptWorkerIoExe,
                                     folly::IOThreadPoolExecutor &netWorkerIoExe,
                                     UnboundedWorkQueueMPMC &workQueue,
                                     folly::SocketAddress &serverAddr,
                                     folly::coro::Baton &serverStarted,
                                     unsigned numClients) {
  folly::coro::ServerSocket ss(folly::AsyncServerSocket::newSocket(acceptWorkerIoExe.getEventBase()),
                               folly::SocketAddress("127.0.0.1", 0),
                               256);

  serverAddr = ss.getAsyncServerSocket()->getAddress();
  serverStarted.post();

  std::vector<folly::SemiFuture<folly::Unit>> netWorkerTasks;

  XLOGF(DBG, "numClients {}\n", numClients);

  for (unsigned i = 0; i < numClients; i++) {
    std::unique_ptr<folly::coro::Transport> cs;
    auto eventBase = netWorkerIoExe.getEventBase();
    auto tr = co_await ss.accept();
    auto fd = tr->getTransport()->getUnderlyingTransport<folly::AsyncSocket>()->detachNetworkSocket();
    cs = std::make_unique<folly::coro::Transport>(eventBase, folly::AsyncSocket::newSocket(eventBase, fd));
    netWorkerTasks.push_back(doRecvMsg(workQueue, cs).scheduleOn(eventBase).start());
  }

  co_await folly::collectAll(netWorkerTasks);
}

folly::coro::Task<int64_t> clientWorker(folly::IOThreadPoolExecutor &ioExe,
                                        const folly::SocketAddress &serverAddr,
                                        folly::coro::Baton &serverStarted,
                                        folly::futures::Barrier &clientStarted,
                                        int64_t iters,
                                        unsigned id) {
  co_await serverStarted;
  auto cs = co_await folly::coro::Transport::newConnectedSocket(ioExe.getEventBase(),
                                                                serverAddr,
                                                                std::chrono::milliseconds(0));

  if (FLAGS_enable_client_start_barrier) co_await clientStarted.wait();

  int64_t s = 0;
  unsigned r = id;

  for (int64_t i = 1; i <= iters; i++) {
    int64_t value = (unsigned)rand_r(&r) % 10007;
    int64_t timestamp = hf3fs::UtcClock::now().toMicroseconds();
    s += value;
    folly::fbstring buffer(kMsgSize, '\0');
    snprintf((char *)&buffer[0], kMsgSize, "%ld %ld", value, timestamp);
    co_await cs.write(folly::StringPiece(buffer.begin(), buffer.end()));
    XLOGF(DBG, "client send {}\n", value);
  }

  cs.close();

  XLOGF(DBG, "client sum {}\n", s);
  co_return s;
}

void RunServerAndClients(unsigned iters,
                         unsigned numNetWorkers,
                         unsigned numProcWorkers,
                         unsigned numClients,
                         unsigned numCoroutinesPerThread = 8) {
  auto procWorkerThreads = std::max(1U, numProcWorkers / numCoroutinesPerThread);
  auto clientIoThreads =
      std::min(std::max(1U, numClients / numCoroutinesPerThread), std::thread::hardware_concurrency());
  folly::IOThreadPoolExecutor acceptWorkerIoExe(1);
  folly::IOThreadPoolExecutor netWorkerIoExe(numNetWorkers);
  folly::CPUThreadPoolExecutor procWorkerExe(numProcWorkers);
  folly::IOThreadPoolExecutor clientIoExe(clientIoThreads);
  folly::coro::Baton serverStarted;
  folly::futures::Barrier clientStarted(numClients + 1);
  folly::SocketAddress serverAddr;

  boost::ignore_unused(numCoroutinesPerThread, procWorkerThreads, clientIoThreads);

  unsigned itersPerClient = std::max(iters, 2 * numClients) / numClients;
  UnboundedWorkQueueMPMC workQueue;

  int64_t serverTotal = 0;
  int64_t clientTotal = 0;

  XLOGF(DBG,
        "RunServerAndClients: {} iters, {} procWorkerThreads, {} clientIoThreads, {} numNetWorkers, {} numProcWorkers, "
        "{} numClients, {} numCoroutinesPerThread\n",
        iters,
        procWorkerThreads,
        clientIoThreads,
        numNetWorkers,
        numProcWorkers,
        numClients,
        numCoroutinesPerThread);

  std::thread serverIoWaitThread([&]() {
    folly::coro::blockingWait(
        acceptWorker(acceptWorkerIoExe, netWorkerIoExe, workQueue, serverAddr, serverStarted, numClients)
            .scheduleOn(folly::Executor::getKeepAliveToken(acceptWorkerIoExe)));
  });

  std::thread serverProcWaitThread([&]() {
    std::vector<folly::SemiFuture<Result>> procWorkers;
    for (unsigned i = 0; i < numProcWorkers; i++) {
      procWorkers.push_back(
          procWorker(workQueue, i + 1).scheduleOn(folly::Executor::getKeepAliveToken(procWorkerExe)).start());
    }

    serverTotal = folly::coro::blockingWait(folly::coro::co_invoke([&]() -> folly::coro::Task<int64_t> {
      auto collectTask = folly::coro::collectAllRange(std::move(procWorkers));
      std::vector<Result> results = co_await std::move(collectTask);
      XLOGF(DBG, "server result size {}\n", results.size());

      std::vector<int64_t> values;
      std::vector<folly::TDigest> digests;
      std::transform(results.begin(), results.end(), std::back_inserter(values), [](const Result &r) {
        return r.first;
      });
      std::transform(results.begin(), results.end(), std::back_inserter(digests), [](const Result &r) {
        return r.second;
      });

      digests.push_back(std::move(mergedDigest));
      mergedDigest = folly::TDigest::merge(digests);

      int64_t total = std::accumulate(values.begin(), values.end(), (int64_t)0);
      co_return total;
    }));
  });

  std::thread clientWaitThread([&]() {
    std::vector<folly::SemiFuture<int64_t>> clients;

    for (unsigned i = 0; i < numClients; i++) {
      clients.push_back(clientWorker(clientIoExe,
                                     serverAddr,
                                     serverStarted,
                                     clientStarted,
                                     std::min(iters - itersPerClient * i, itersPerClient),
                                     i + 1)
                            .scheduleOn(folly::Executor::getKeepAliveToken(clientIoExe))
                            .start());
    }

    clientTotal = folly::coro::blockingWait(folly::coro::co_invoke([&]() -> folly::coro::Task<int64_t> {
      auto collectTask = folly::coro::collectAllRange(std::move(clients));
      std::vector<int64_t> results = co_await std::move(collectTask);
      XLOGF(DBG, "client result size {}\n", results.size());
      co_return std::accumulate(results.begin(), results.end(), (int64_t)0);
    }));
  });

  BENCHMARK_SUSPEND {
    if (FLAGS_enable_client_start_barrier) clientStarted.wait().wait();
  }

  clientWaitThread.join();
  serverIoWaitThread.join();

  for (unsigned i = 0; i < numProcWorkers; i++) workQueue.enqueue(nullptr);

  serverProcWaitThread.join();

  CHECK_EQ(serverTotal, clientTotal) << iters << " iters, " << itersPerClient << " itersPerClient, " << numClients
                                     << " clients ";
}

BENCHMARK_NAMED_PARAM(RunServerAndClients, 1N1P1C, 1, 1, 1)
BENCHMARK_NAMED_PARAM(RunServerAndClients, 1N1P8C, 1, 1, 8)
BENCHMARK_NAMED_PARAM(RunServerAndClients, 1N1P16C, 1, 1, 16)
BENCHMARK_NAMED_PARAM(RunServerAndClients, 1N1P64C, 1, 1, 64)
BENCHMARK_NAMED_PARAM(RunServerAndClients, 1N1P256C, 1, 1, 256)
BENCHMARK_NAMED_PARAM(RunServerAndClients, 2N2P64C, 2, 2, 64)
BENCHMARK_NAMED_PARAM(RunServerAndClients, 2N2P256C, 2, 2, 256)
BENCHMARK_NAMED_PARAM(RunServerAndClients, 4N4P64C, 4, 4, 64)
BENCHMARK_NAMED_PARAM(RunServerAndClients, 4N4P256C, 4, 4, 256)
BENCHMARK_NAMED_PARAM(RunServerAndClients, 4N4P512C, 4, 4, 512)
BENCHMARK_NAMED_PARAM(RunServerAndClients, 8N8P64C, 8, 8, 64)
BENCHMARK_NAMED_PARAM(RunServerAndClients, 8N8P256C, 8, 8, 256)
BENCHMARK_NAMED_PARAM(RunServerAndClients, 8N8P512C, 8, 8, 512)

int main(int argc, char **argv) {
  folly::init(&argc, &argv, true);
  folly::runBenchmarks();

  XLOGF(INFO, "client to server latency ({} samples)", mergedDigest.count());
  XLOGF(INFO, "min: {:10.1f}us", mergedDigest.min());
  XLOGF(INFO, "max: {:10.1f}us", mergedDigest.max());
  XLOGF(INFO, "avg: {:10.1f}us", mergedDigest.mean());
  for (double p : {0.1, 0.2, 0.5, 0.9, 0.95, 0.99}) {
    XLOGF(INFO, "{}%: {:10.1f}us", p * 100.0, mergedDigest.estimateQuantile(p));
  }

  return 0;
}
