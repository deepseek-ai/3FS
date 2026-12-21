#include <folly/executors/CPUThreadPoolExecutor.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/Timeout.h>
#include <gtest/gtest.h>
#include <unistd.h>

#include "client/storage/StorageClientInMem.h"
#include "lib/common/Shm.h"
#include "tests/FakeMgmtdClient.h"

namespace hf3fs::test {
namespace {

TEST(TestShmBuf, FileBackedBufferIsRemovedByItsOwner) {
  const Path path = fmt::format("/tmp/hf3fs-shm-test-{}", getpid());
  ::unlink(path.c_str());
  { lib::ShmBuf buf(path, 4096, 4096, -1, meta::Uid(getuid()), getpid(), getppid(), false); }
  EXPECT_NE(::access(path.c_str(), F_OK), 0);
  ::unlink(path.c_str());
}

TEST(TestShmBuf, ZeroSizeIsReportedAsRuntimeError) {
  const Path path = fmt::format("/tmp/hf3fs-shm-zero-{}", getpid());
  EXPECT_THROW(lib::ShmBuf(path, 0, 0, -1, meta::Uid(getuid()), getpid(), getppid(), false), std::runtime_error);
  ::unlink(path.c_str());
}

class NoRegisterStorage : public storage::client::StorageClientInMem {
 public:
  using StorageClientInMem::StorageClientInMem;
  Result<storage::client::IOBuffer> registerIOBuffer(uint8_t *, size_t) override {
    return makeError(StorageClientCode::kMemoryError);
  }
};

TEST(TestShmBuf, FailedRegistrationDoesNotHangWaiters) {
  storage::client::StorageClient::Config config;
  config.set_implementation_type(storage::client::StorageClient::ImplementationType::InMem);
  auto mgmtd = hf3fs::tests::FakeMgmtdClient::create({{flat::ChainTableId(1), 128, 1}}, 1, 1);
  NoRegisterStorage storage(ClientId::random(), config, *mgmtd);
  folly::CPUThreadPoolExecutor exec(2);
  const Path path = fmt::format("/tmp/hf3fs-shm-hang-{}", getpid());
  lib::ShmBuf buf(path, 4096, 4096, -1, meta::Uid(getuid()), getpid(), getppid(), false);
  folly::coro::blockingWait([&]() -> CoTask<void> {
    co_await buf.registerForIO(folly::getKeepAliveToken(exec), storage, [] {});
    exec.join();  // let the registration job finish
    auto waited = co_await folly::coro::co_awaitTry(folly::coro::timeout(buf.memh(0), std::chrono::seconds(5)));
    EXPECT_FALSE(waited.hasException()) << "memh() is still waiting for a registration that failed";
  }());
  ::unlink(path.c_str());
}

}  // namespace
}  // namespace hf3fs::test
