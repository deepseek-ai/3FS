#include <fcntl.h>
#include <gtest/gtest.h>
#include <memory>
#include <unistd.h>
#include <vector>

#define FUSE_USE_VERSION 312
#include "fuse/FuseClients.h"
#include "fuse/FusePoll.h"
#include "fuse/IoRingPoll.h"
#include "fuse_kernel.h"
#include "fuse_lowlevel.h"

namespace hf3fs::test {
namespace {
class IoRingPollProtocol : public ::testing::Test {
 protected:
  void SetUp() override {
    ASSERT_TRUE(state.attach());
    fuse_lowlevel_ops ops{};
    ops.poll = [](fuse_req_t req, fuse_ino_t ino, fuse_file_info *, fuse_pollhandle *ph) {
      auto &test = *static_cast<IoRingPollProtocol *>(fuse_req_userdata(req));
      std::shared_ptr<fuse_pollhandle> handle(ph, fuse_pollhandle_destroy);
      if (fuse::replyDefaultPoll(req, meta::InodeId(ino))) return;
      std::function<int()> notify;
      if (handle) notify = test.gate->subscribe([handle] { return fuse_lowlevel_notify_poll(handle.get()); });
      fuse_reply_poll(req, test.state.poll(std::move(notify), [&] { return test.available > 0; }));
    };
    char program[] = "test-ior-poll";
    char *argv[] = {program};
    fuse_args args = FUSE_ARGS_INIT(1, argv);
    session.reset(fuse_session_new(&args, &ops, sizeof(ops), this));
    fuse_opt_free_args(&args);
    ASSERT_NE(session, nullptr);
    int fd = open("/dev/null", O_RDWR | O_CLOEXEC);
    ASSERT_GE(fd, 0);
    fuse_custom_io io{};
    io.read = [](int, void *, size_t, void *) -> ssize_t { return -1; };
    io.writev = [](int, iovec *iov, int n, void *userdata) -> ssize_t {
      auto &test = *static_cast<IoRingPollProtocol *>(userdata);
      std::lock_guard lock(test.responseMutex);
      ++test.writes;
      if (test.failures > 0) {
        --test.failures;
        errno = test.writeError;
        return -1;
      }
      auto &out = test.response;
      size_t size = 0;
      for (int i = 0; i < n; ++i) {
        auto *p = static_cast<const char *>(iov[i].iov_base);
        out.insert(out.end(), p, p + iov[i].iov_len);
        size += iov[i].iov_len;
      }
      test.responseCv.notify_all();
      return size;
    };
    int result = fuse_session_custom_io(session.get(), &io, fd);
    if (result != 0) close(fd);
    ASSERT_EQ(result, 0);
    fuse_init_in init{};
    init.major = FUSE_KERNEL_VERSION;
    init.minor = FUSE_KERNEL_MINOR_VERSION;
    request(FUSE_INIT, init);
    ASSERT_EQ(header().error, 0);
  }

  void TearDown() override {
    state.detach();
    gate->close();
    session.reset();
  }

  template <typename Arg>
  void request(unsigned opcode, const Arg &arg) {
    struct {
      fuse_in_header header;
      Arg arg;
    } input{};
    input.header.len = sizeof(input);
    input.header.opcode = opcode;
    input.header.unique = ++unique;
    input.header.nodeid = nodeid;
    input.arg = arg;
    fuse_buf buffer{};
    buffer.mem = &input;
    buffer.size = sizeof(input);
    clearResponse();
    fuse_session_process_buf(session.get(), &buffer);
  }

  fuse_out_header header() {
    auto response = copyResponse();
    fuse_out_header result{};
    EXPECT_GE(response.size(), sizeof(result));
    if (response.size() >= sizeof(result)) memcpy(&result, response.data(), sizeof(result));
    return result;
  }

  unsigned poll(unsigned flags = FUSE_POLL_SCHEDULE_NOTIFY) {
    fuse_poll_in input{};
    input.fh = fileHandle;
    input.kh = key;
    input.events = POLLIN;
    input.flags = flags;
    request(FUSE_POLL, input);
    auto out = header();
    EXPECT_EQ(out.error, 0);
    EXPECT_EQ(out.unique, unique);
    fuse_poll_out result{};
    auto response = copyResponse();
    EXPECT_EQ(response.size(), sizeof(out) + sizeof(result));
    if (response.size() >= sizeof(out) + sizeof(result)) memcpy(&result, response.data() + sizeof(out), sizeof(result));
    return result.revents;
  }

  void expectWakeup() {
    auto out = header();
    EXPECT_EQ(out.unique, 0);
    EXPECT_EQ(out.error, FUSE_NOTIFY_POLL);
    fuse_notify_poll_wakeup_out wakeup{};
    auto response = copyResponse();
    ASSERT_EQ(response.size(), sizeof(out) + sizeof(wakeup));
    memcpy(&wakeup, response.data() + sizeof(out), sizeof(wakeup));
    EXPECT_EQ(wakeup.kh, key);
  }

  void clearResponse() {
    std::lock_guard lock(responseMutex);
    response.clear();
  }

  std::vector<char> copyResponse() {
    std::lock_guard lock(responseMutex);
    return response;
  }

  void failWrites(int error, int count) {
    std::lock_guard lock(responseMutex);
    writeError = error;
    failures = count;
    writes = 0;
  }

  bool waitForWakeup() {
    std::unique_lock lock(responseMutex);
    return responseCv.wait_for(lock, std::chrono::seconds(2), [&] {
      return response.size() >= sizeof(fuse_out_header) + sizeof(fuse_notify_poll_wakeup_out);
    });
  }

  static constexpr uint64_t key = 0x123456789;
  fuse::IoRingPoll state;
  std::shared_ptr<fuse::IoRingPollSession> gate = std::make_shared<fuse::IoRingPollSession>();
  int available = 0;
  uint64_t nodeid = meta::InodeId::iorPoll().u64();
  uint64_t fileHandle = 1;
  std::mutex responseMutex;
  std::condition_variable responseCv;
  int failures = 0;
  int writeError = 0;
  int writes = 0;
  uint64_t unique = 0;
  std::vector<char> response;
  std::unique_ptr<fuse_session, decltype(&fuse_session_destroy)> session{nullptr, fuse_session_destroy};
};

TEST_F(IoRingPollProtocol, ReadinessAndNotificationWireFormat) {
  ASSERT_EQ(poll(), 0);
  clearResponse();
  available = 3;
  state.publish();
  expectWakeup();
  ASSERT_EQ(poll(), POLLIN | POLLRDNORM);
  --available;
  ASSERT_EQ(poll(0), POLLIN | POLLRDNORM);
  available = 0;
  ASSERT_EQ(poll(0), 0);
  clearResponse();
  available = 1;
  state.publish();
  expectWakeup();
}

TEST_F(IoRingPollProtocol, FailedWritesRetryWithoutAnotherCompletion) {
  for (int error : {EINTR, EAGAIN, EIO}) {
    ASSERT_EQ(poll(), 0);
    clearResponse();
    available = 1;
    failWrites(error, 1);
    state.publish();
    ASSERT_TRUE(waitForWakeup());
    expectWakeup();
    {
      std::lock_guard lock(responseMutex);
      EXPECT_EQ(writes, 2);
    }
    available = 0;
  }
}

TEST_F(IoRingPollProtocol, FailedRemovalWakeupRetries) {
  ASSERT_EQ(poll(), 0);
  clearResponse();
  failWrites(EAGAIN, 1);
  state.shutdown();
  ASSERT_TRUE(waitForWakeup());
  expectWakeup();
  EXPECT_EQ(poll(), POLLHUP | POLLERR);
}

TEST_F(IoRingPollProtocol, VirtualDirectoriesAndOtherFilesUseDefaultReadiness) {
  fuse::DirHandle dir{};
  dir.dirId = 1;
  dir.pid = getpid();
  dir.iovDir = true;
  dir.ino = meta::InodeId::iovDir();
  dir.virtEntries.store(std::make_shared<std::vector<fuse::VirtEntry>>(1));
  fileHandle = reinterpret_cast<uint64_t>(&dir);
  for (auto ino : {meta::InodeId::iovDir(), meta::InodeId::virt(), meta::InodeId::metaJson(), meta::InodeId(42)}) {
    nodeid = ino.u64();
    EXPECT_EQ(poll(), POLLIN | POLLOUT | POLLRDNORM | POLLWRNORM);
    clearResponse();
    state.publish();
    EXPECT_TRUE(copyResponse().empty());
  }
}

TEST_F(IoRingPollProtocol, LateCompletionAfterSessionDestruction) {
  ASSERT_EQ(poll(), 0);
  gate->close();
  session.reset();
  clearResponse();
  available = 1;
  state.publish();
  EXPECT_TRUE(copyResponse().empty());
}

TEST_F(IoRingPollProtocol, FailedNotificationDoesNotOutliveSession) {
  ASSERT_EQ(poll(), 0);
  clearResponse();
  failWrites(EAGAIN, 1000);
  state.publish();
  gate->close();
  session.reset();
  int before;
  {
    std::lock_guard lock(responseMutex);
    before = writes;
  }
  state.publish();
  EXPECT_TRUE(copyResponse().empty());
  std::lock_guard lock(responseMutex);
  EXPECT_EQ(writes, before);
}

TEST_F(IoRingPollProtocol, RepeatedSubscriptionAndRemoval) {
  ASSERT_EQ(poll(), 0);
  ASSERT_EQ(poll(), 0);
  clearResponse();
  state.shutdown();
  expectWakeup();
  EXPECT_EQ(poll(), POLLERR | POLLHUP);
}
}  // namespace
}  // namespace hf3fs::test
