#include <atomic>
#include <chrono>
#include <fcntl.h>
#include <folly/experimental/coro/Baton.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/Collect.h>
#include <future>
#include <gtest/gtest.h>
#include <stdexcept>

#include "fbs/meta/Service.h"
#include "fuse/virt/MetaJsonNode.h"
#include "lib/api/fuse.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::fuse {
namespace {
using folly::coro::blockingWait;
using meta::InodeId;

class TestMetaJsonNode : public ::testing::Test {
 protected:
  size_t calls = 0;
  std::string submitted;
  meta::UserInfo caller;
  std::optional<status_code_t> failure;
  bool throwOnExecute = false;
  MetaJsonNode node{[this](const meta::UserInfo &user, std::string payload) -> CoTryTask<std::string> {
                      ++calls;
                      submitted = payload;
                      caller = user;
                      if (throwOnExecute) throw std::runtime_error("dispatch interrupted");
                      if (failure) co_return makeError(*failure);
                      co_return payload;
                    },
                    2};
  std::unique_ptr<VirtFileHandle> handle;

  void SetUp() override {
    meta::UserInfo user(flat::Uid(123), flat::Gid(456));
    user.readonly = true;
    auto result = blockingWait(node.open(InodeId::metaJson(), O_RDWR, user));
    ASSERT_OK(result);
    handle = std::move(*result);
  }
  Result<uint64_t> write(std::string_view input, uint64_t offset) {
    return blockingWait(
        node.write(*handle, offset, reinterpret_cast<const uint8_t *>(input.data()), input.size(), nullptr, 0));
  }
  Result<std::string> read(uint64_t offset, size_t len) {
    std::string output(len, '\0');
    auto result = blockingWait(node.read(*handle, offset, reinterpret_cast<uint8_t *>(output.data()), len, nullptr));
    RETURN_ON_ERROR(result);
    output.resize(*result);
    return output;
  }
  Result<Void> sync(bool fsync) { return blockingWait(node.sync(*handle, fsync, 0)); }
  Result<Void> submit() { return blockingWait(node.ioctl(*handle, lib::fuse::HF3FS_IOC_META_JSON, {})); }
};

TEST_F(TestMetaJsonNode, ChunkedRequestAndResponseArePrivateToTheOpen) {
  ASSERT_TRUE(handle->directIo);
  ASSERT_FALSE(handle->keepCache);
  ASSERT_FALSE(handle->parallelDirectWrites);
  auto attrs = blockingWait(node.getattr(InodeId::metaJson(), {}));
  ASSERT_OK(attrs);
  EXPECT_TRUE(attrs->isFile());
  EXPECT_EQ(attrs->length, 0);
  ASSERT_OK(write("hello", 0));
  ASSERT_OK(write(" world", 5));
  ASSERT_OK(sync(false));
  EXPECT_EQ(calls, 0);
  ASSERT_ERROR(read(0, 100), StatusCode::kInvalidArg);
  ASSERT_OK(submit());
  ASSERT_OK(submit());
  EXPECT_EQ(calls, 1);
  EXPECT_EQ(submitted, "hello world");
  EXPECT_EQ(caller.uid, flat::Uid(123));
  EXPECT_EQ(caller.gid, flat::Gid(456));
  EXPECT_TRUE(caller.readonly);
  auto first = read(0, 5);
  auto second = read(5, 100);
  ASSERT_OK(first);
  ASSERT_OK(second);
  EXPECT_EQ(*first, "hello");
  EXPECT_EQ(*second, " world");
  EXPECT_EQ(*read(11, 10), "");
  EXPECT_EQ(*read(UINT64_MAX, 10), "");
  ASSERT_ERROR(write("again", 0), MetaCode::kNoPermission);
  auto other = blockingWait(node.open(InodeId::metaJson(), O_RDWR, {}));
  ASSERT_OK(other);
  uint8_t data;
  ASSERT_ERROR(blockingWait(node.read(**other, 0, &data, 1, nullptr)), StatusCode::kInvalidArg);
}

TEST_F(TestMetaJsonNode, AcceptsExactly16MiBWithoutExecutingDuringWrites) {
  std::string chunk(64 * 1024, 'x');
  for (size_t offset = 0; offset < meta::JsonReq::kMaxRequestSize; offset += chunk.size()) {
    ASSERT_OK(write(chunk, offset));
  }
  EXPECT_EQ(calls, 0);
  ASSERT_OK(submit());
  EXPECT_EQ(calls, 1);
  EXPECT_EQ(submitted.size(), 16 * 1024 * 1024);
  auto tail = read(meta::JsonReq::kMaxRequestSize - 3, 100);
  ASSERT_OK(tail);
  EXPECT_EQ(*tail, "xxx");
}

TEST_F(TestMetaJsonNode, OverflowPoisonsThePartialCommand) {
  std::string maximum(meta::JsonReq::kMaxRequestSize, 'x');
  ASSERT_OK(write(maximum, 0));
  ASSERT_ERROR(write("x", maximum.size()), MetaCode::kFileTooLarge);
  ASSERT_ERROR(submit(), MetaCode::kFileTooLarge);
  ASSERT_ERROR(read(0, 1), MetaCode::kFileTooLarge);
  EXPECT_EQ(calls, 0);
}

TEST_F(TestMetaJsonNode, InvalidOffsetsAndEmptyCommitCannotDispatch) {
  ASSERT_OK(write("abc", 0));
  ASSERT_ERROR(write("d", 1), StatusCode::kInvalidArg);
  ASSERT_ERROR(submit(), StatusCode::kInvalidArg);
  EXPECT_EQ(calls, 0);
  auto empty = blockingWait(node.open(InodeId::metaJson(), O_RDWR, {}));
  ASSERT_OK(empty);
  ASSERT_ERROR(blockingWait(node.ioctl(**empty, lib::fuse::HF3FS_IOC_META_JSON, {})), StatusCode::kInvalidArg);
  EXPECT_EQ(calls, 0);
}

TEST_F(TestMetaJsonNode, FailuresAndExceptionsAreNeverRetried) {
  failure = RPCCode::kTimeout;
  ASSERT_OK(write("command", 0));
  ASSERT_ERROR(submit(), RPCCode::kTimeout);
  ASSERT_ERROR(submit(), RPCCode::kTimeout);
  ASSERT_ERROR(read(0, 1), RPCCode::kTimeout);
  EXPECT_EQ(calls, 1);
  handle.reset();
  auto next = blockingWait(node.open(InodeId::metaJson(), O_RDWR, {}));
  ASSERT_OK(next);
  handle = std::move(*next);
  failure.reset();
  throwOnExecute = true;
  ASSERT_OK(write("command", 0));
  ASSERT_ERROR(submit(), StatusCode::kIOError);
  ASSERT_ERROR(submit(), StatusCode::kIOError);
  EXPECT_EQ(calls, 2);
}

TEST_F(TestMetaJsonNode, OpenLimitIsReleasedWithoutSubmitting) {
  auto second = blockingWait(node.open(InodeId::metaJson(), O_RDWR, {}));
  ASSERT_OK(second);
  auto third = blockingWait(node.open(InodeId::metaJson(), O_RDWR, {}));
  ASSERT_OK(third);
  // Slots are acquired lazily on first write, so long-lived inline handles do not consume them.
  ASSERT_OK(write("abandoned", 0));
  const uint8_t b = 'x';
  ASSERT_OK(blockingWait(node.write(**second, 0, &b, 1, nullptr, 0)));
  ASSERT_ERROR(blockingWait(node.write(**third, 0, &b, 1, nullptr, 0)), ClientAgentCode::kTooManyOpenFiles);
  ASSERT_OK(sync(false));
  blockingWait(node.release(InodeId::metaJson(), *handle));
  handle.reset();
  ASSERT_OK(blockingWait(node.write(**third, 0, &b, 1, nullptr, 0)));
  EXPECT_EQ(calls, 0);
}

TEST_F(TestMetaJsonNode, FsyncNeverDispatchesOrReplaysAnEnosysResult) {
  ASSERT_ERROR(sync(true), StatusCode::kNotSupported);
  ASSERT_OK(write("command", 0));
  ASSERT_ERROR(sync(true), StatusCode::kNotSupported);
  ASSERT_EQ(calls, 0);
  failure = StatusCode::kNotImplemented;
  ASSERT_ERROR(submit(), StatusCode::kNotImplemented);
  ASSERT_EQ(calls, 1);
  ASSERT_ERROR(sync(true), StatusCode::kNotSupported);
  ASSERT_OK(sync(false));
  ASSERT_ERROR(submit(), StatusCode::kNotImplemented);
  EXPECT_EQ(calls, 1);
}

TEST_F(TestMetaJsonNode, InvalidIoctlCannotSubmitOrPoisonTheStagedRequest) {
  ASSERT_OK(write("command", 0));
  ASSERT_ERROR(blockingWait(node.ioctl(*handle, 0, {})), StatusCode::kNotSupported);
  ASSERT_ERROR(blockingWait(node.ioctl(*handle, lib::fuse::hf3fsIocMetaJsonCmd(64), {})), StatusCode::kInvalidArg);
  const std::string inlinePayload = "{}";
  ASSERT_ERROR(blockingWait(node.ioctl(*handle, lib::fuse::HF3FS_IOC_META_JSON, inlinePayload)),
               StatusCode::kInvalidArg);
  ASSERT_EQ(calls, 0);
  ASSERT_OK(submit());
  EXPECT_EQ(calls, 1);
  EXPECT_EQ(submitted, "command");
}

TEST_F(TestMetaJsonNode, RejectsNonSessionOpenModes) {
  for (int flags : {O_WRONLY,
                    O_RDWR | O_APPEND,
                    O_RDWR | O_TRUNC,
                    O_RDWR | O_SYNC,
                    O_RDWR | O_DSYNC,
                    O_RDWR | O_CREAT,
                    O_RDONLY | O_TRUNC}) {
    ASSERT_ERROR(blockingWait(node.open(InodeId::metaJson(), flags, {})), StatusCode::kInvalidArg);
  }
  ASSERT_ERROR(blockingWait(node.open(InodeId::virt(), O_RDWR, {})), MetaCode::kNotFound);
}

TEST_F(TestMetaJsonNode, ReadOnlyAndInlineModeAreMutuallyExclusiveWithSession) {
  // O_RDONLY opens directly in inline mode without consuming a session slot.
  auto ro = blockingWait(node.open(InodeId::metaJson(), O_RDONLY, {}));
  ASSERT_OK(ro);
  ASSERT_OK(node.enterInline(**ro));
  ASSERT_OK(node.enterInline(**ro));
  uint8_t b = 'x';
  ASSERT_ERROR(blockingWait(node.write(**ro, 0, &b, 1, nullptr, 0)), MetaCode::kNoPermission);
  ASSERT_ERROR(blockingWait(node.ioctl(**ro, lib::fuse::HF3FS_IOC_META_JSON, {})), StatusCode::kInvalidArg);
  ASSERT_ERROR(blockingWait(node.read(**ro, 0, &b, 1, nullptr)), StatusCode::kInvalidArg);

  // O_RDWR handle that enters inline mode cannot switch to write/read session mode.
  auto rwInline = blockingWait(node.open(InodeId::metaJson(), O_RDWR, {}));
  ASSERT_OK(rwInline);
  ASSERT_OK(node.enterInline(**rwInline));
  ASSERT_ERROR(blockingWait(node.write(**rwInline, 0, &b, 1, nullptr, 0)), StatusCode::kInvalidArg);
  ASSERT_ERROR(blockingWait(node.ioctl(**rwInline, lib::fuse::HF3FS_IOC_META_JSON, {})), StatusCode::kInvalidArg);
  ASSERT_ERROR(blockingWait(node.read(**rwInline, 0, &b, 1, nullptr)), StatusCode::kInvalidArg);

  // O_RDWR handle that wrote data cannot switch to inline mode.
  ASSERT_OK(write("session", 0));
  ASSERT_ERROR(node.enterInline(*handle), StatusCode::kInvalidArg);
}

TEST(MetaJsonNode, EnforcesGlobalByteBudgetAcrossSessions) {
  std::string reply = "ok";
  MetaJsonNode node([&](const meta::UserInfo &, std::string) -> CoTryTask<std::string> { co_return reply; },
                    /*maxSessions=*/2,
                    /*maxTotalBytes=*/10);
  auto first = blockingWait(node.open(InodeId::metaJson(), O_RDWR, {}));
  auto second = blockingWait(node.open(InodeId::metaJson(), O_RDWR, {}));
  ASSERT_OK(first);
  ASSERT_OK(second);
  const std::string six(6, 'a');
  ASSERT_OK(
      blockingWait(node.write(**first, 0, reinterpret_cast<const uint8_t *>(six.data()), six.size(), nullptr, 0)));
  // 6 + 6 > 10: second write exceeds global budget and releases both its byte reservation and session slot.
  ASSERT_ERROR(
      blockingWait(node.write(**second, 0, reinterpret_cast<const uint8_t *>(six.data()), six.size(), nullptr, 0)),
      StatusCode::kNotEnoughMemory);
  // With second still open (failed), a third handle can acquire the released slot and write within remaining budget.
  auto third = blockingWait(node.open(InodeId::metaJson(), O_RDWR, {}));
  ASSERT_OK(third);
  const std::string four(4, 'b');
  ASSERT_OK(
      blockingWait(node.write(**third, 0, reinterpret_cast<const uint8_t *>(four.data()), four.size(), nullptr, 0)));
  // Sealed failed handle cannot re-acquire a slot or write again.
  ASSERT_ERROR(
      blockingWait(node.write(**second, 0, reinterpret_cast<const uint8_t *>(four.data()), four.size(), nullptr, 0)),
      MetaCode::kNoPermission);
  // Oversized response also respects global byte budget.
  reply = std::string(11, 'r');
  ASSERT_ERROR(blockingWait(node.ioctl(**first, lib::fuse::HF3FS_IOC_META_JSON, {})), StatusCode::kNotEnoughMemory);
  // After first fails and releases its bytes and slot, a fourth session can use up to 6 bytes (4 still held by third).
  auto fourth = blockingWait(node.open(InodeId::metaJson(), O_RDWR, {}));
  ASSERT_OK(fourth);
  reply = "ok";
  ASSERT_OK(
      blockingWait(node.write(**fourth, 0, reinterpret_cast<const uint8_t *>(six.data()), six.size(), nullptr, 0)));
  ASSERT_OK(blockingWait(node.ioctl(**fourth, lib::fuse::HF3FS_IOC_META_JSON, {})));
}

TEST(MetaJsonNode, ConcurrentCommitsShareOneResult) {
  folly::coro::Baton entered, finish;
  size_t calls = 0;
  MetaJsonNode node([&](const meta::UserInfo &, std::string payload) -> CoTryTask<std::string> {
    ++calls;
    entered.post();
    co_await finish;
    co_return payload;
  });
  auto opened = blockingWait(node.open(InodeId::metaJson(), O_RDWR, {}));
  ASSERT_OK(opened);
  auto &fh = **opened;
  const std::string command = "one command";
  ASSERT_OK(
      blockingWait(node.write(fh, 0, reinterpret_cast<const uint8_t *>(command.data()), command.size(), nullptr, 0)));
  auto unblock = [&]() -> CoTask<void> {
    co_await entered;
    finish.post();
  };
  auto [first, second, ignored] =
      blockingWait(folly::coro::collectAll(node.ioctl(fh, lib::fuse::HF3FS_IOC_META_JSON, {}),
                                           node.ioctl(fh, lib::fuse::HF3FS_IOC_META_JSON, {}),
                                           unblock()));
  ASSERT_OK(first);
  ASSERT_OK(second);
  EXPECT_EQ(calls, 1);
}

TEST(MetaJsonNode, IndependentSessionsCanDispatchTogether) {
  std::atomic<size_t> calls{0};
  std::promise<void> bothStarted;
  folly::coro::Baton release;
  MetaJsonNode node([&](const meta::UserInfo &, std::string payload) -> CoTryTask<std::string> {
    if (++calls == 2) bothStarted.set_value();
    co_await release;
    co_return payload;
  });
  auto first = blockingWait(node.open(InodeId::metaJson(), O_RDWR, {}));
  auto second = blockingWait(node.open(InodeId::metaJson(), O_RDWR, {}));
  ASSERT_OK(first);
  ASSERT_OK(second);
  const uint8_t request = 'x';
  ASSERT_OK(blockingWait(node.write(**first, 0, &request, 1, nullptr, 0)));
  ASSERT_OK(blockingWait(node.write(**second, 0, &request, 1, nullptr, 0)));
  auto one = std::async(std::launch::async,
                        [&] { return blockingWait(node.ioctl(**first, lib::fuse::HF3FS_IOC_META_JSON, {})); });
  auto two = std::async(std::launch::async,
                        [&] { return blockingWait(node.ioctl(**second, lib::fuse::HF3FS_IOC_META_JSON, {})); });
  auto ready = bothStarted.get_future().wait_for(std::chrono::seconds(5));
  // Always release waiters, including on failure, so a serialization regression
  // reports a failed assertion instead of hanging the test process.
  release.post();
  ASSERT_OK(one.get());
  ASSERT_OK(two.get());
  EXPECT_EQ(ready, std::future_status::ready);
  EXPECT_EQ(calls, 2);
}

TEST(MetaJsonNode, OversizedResponseIsSavedAsFailure) {
  size_t calls = 0;
  MetaJsonNode node([&](const meta::UserInfo &, std::string) -> CoTryTask<std::string> {
    ++calls;
    co_return std::string(meta::JsonReq::kMaxResponseSize + 1, 'x');
  });
  auto opened = blockingWait(node.open(InodeId::metaJson(), O_RDWR, {}));
  ASSERT_OK(opened);
  uint8_t byte = 'x';
  ASSERT_OK(blockingWait(node.write(**opened, 0, &byte, 1, nullptr, 0)));
  ASSERT_ERROR(blockingWait(node.ioctl(**opened, lib::fuse::HF3FS_IOC_META_JSON, {})), MetaCode::kFileTooLarge);
  ASSERT_ERROR(blockingWait(node.ioctl(**opened, lib::fuse::HF3FS_IOC_META_JSON, {})), MetaCode::kFileTooLarge);
  EXPECT_EQ(calls, 1);
}
}  // namespace
}  // namespace hf3fs::fuse
