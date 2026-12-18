#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <gtest/gtest.h>
#include <memory>
#include <unistd.h>
#include <vector>

#include "fuse/FuseCapabilities.h"
#include "fuse_kernel.h"

namespace hf3fs::test {
namespace {

class TestFuseInit : public ::testing::Test {
 protected:
  void runInit(bool enabled, bool supported) {
    enabled_ = enabled;
    fuse_lowlevel_ops operations{};
    operations.init = [](void *userdata, fuse_conn_info *conn) {
      auto &test = *static_cast<TestFuseInit *>(userdata);
      test.initialWant_ = conn->want;
      fuse::configureParallelDirops(*conn, test.enabled_);
      test.finalWant_ = conn->want;
    };

    char program[] = "test-fuse-init";
    char *arguments[] = {program};
    fuse_args args = FUSE_ARGS_INIT(1, arguments);
    std::unique_ptr<fuse_session, decltype(&fuse_session_destroy)> session(
        fuse_session_new(&args, &operations, sizeof(operations), this),
        fuse_session_destroy);
    fuse_opt_free_args(&args);
    ASSERT_NE(session, nullptr);

    int descriptor = open("/dev/null", O_RDWR | O_CLOEXEC);
    ASSERT_GE(descriptor, 0);
    fuse_custom_io io{};
    io.read = [](int, void *, size_t, void *) -> ssize_t {
      errno = ENOSYS;
      return -1;
    };
    io.writev = [](int, iovec *buffers, int count, void *userdata) -> ssize_t {
      auto &response = static_cast<TestFuseInit *>(userdata)->response_;
      size_t total = 0;
      for (int index = 0; index < count; ++index) {
        const auto *data = static_cast<const char *>(buffers[index].iov_base);
        response.insert(response.end(), data, data + buffers[index].iov_len);
        total += buffers[index].iov_len;
      }
      return static_cast<ssize_t>(total);
    };
    int result = fuse_session_custom_io(session.get(), &io, descriptor);
    if (result != 0) {
      close(descriptor);
    }
    ASSERT_EQ(result, 0);

    struct {
      fuse_in_header header;
      fuse_init_in init;
    } request{};
    request.header.len = sizeof(request);
    request.header.opcode = FUSE_INIT;
    request.header.unique = 1;
    request.init.major = FUSE_KERNEL_VERSION;
    request.init.minor = FUSE_KERNEL_MINOR_VERSION;
    request.init.flags = FUSE_ASYNC_READ | (supported ? FUSE_PARALLEL_DIROPS : 0);
    fuse_buf buffer{};
    buffer.size = sizeof(request);
    buffer.mem = &request;
    fuse_session_process_buf(session.get(), &buffer);

    ASSERT_GE(response_.size(), sizeof(fuse_out_header));
    fuse_out_header header{};
    std::memcpy(&header, response_.data(), sizeof(header));
    ASSERT_EQ(header.error, 0);
    ASSERT_EQ(header.unique, request.header.unique);
    ASSERT_EQ(header.len, response_.size());
    ASSERT_GE(response_.size(), sizeof(header) + sizeof(reply_));
    std::memcpy(&reply_, response_.data() + sizeof(header), sizeof(reply_));
    EXPECT_EQ(initialWant_ & ~FUSE_CAP_PARALLEL_DIROPS, finalWant_ & ~FUSE_CAP_PARALLEL_DIROPS);
    EXPECT_NE(reply_.flags & FUSE_ASYNC_READ, 0);
  }

  bool enabled_ = false;
  unsigned initialWant_ = 0;
  unsigned finalWant_ = 0;
  fuse_init_out reply_{};
  std::vector<char> response_;
};

TEST_F(TestFuseInit, ParallelDiropsDefaultOffClearsLibfuseDefault) {
  ASSERT_NO_FATAL_FAILURE(runInit(false, true));
#if FUSE_VERSION < FUSE_MAKE_VERSION(3, 17)
  EXPECT_NE(initialWant_ & FUSE_CAP_PARALLEL_DIROPS, 0);
#else
  EXPECT_EQ(initialWant_ & FUSE_CAP_PARALLEL_DIROPS, 0);
#endif
  EXPECT_EQ(finalWant_ & FUSE_CAP_PARALLEL_DIROPS, 0);
  EXPECT_EQ(reply_.flags & FUSE_PARALLEL_DIROPS, 0);
}

TEST_F(TestFuseInit, ParallelDiropsOptInReachesKernel) {
  ASSERT_NO_FATAL_FAILURE(runInit(true, true));
  EXPECT_NE(finalWant_ & FUSE_CAP_PARALLEL_DIROPS, 0);
  EXPECT_NE(reply_.flags & FUSE_PARALLEL_DIROPS, 0);
}

TEST_F(TestFuseInit, ParallelDiropsUnsupportedKernelStaysOff) {
  ASSERT_NO_FATAL_FAILURE(runInit(true, false));
  EXPECT_EQ(finalWant_ & FUSE_CAP_PARALLEL_DIROPS, 0);
  EXPECT_EQ(reply_.flags & FUSE_PARALLEL_DIROPS, 0);
}

// Splice capabilities are local to the session (libfuse offers splice read only on a /dev/fuse channel), so they are
// checked on the connection info directly.
TEST(TestFuseCapabilities, SpliceOffClearsEverySpliceCapability) {
  fuse_conn_info conn{};
  conn.capable = FUSE_CAP_SPLICE_READ | FUSE_CAP_SPLICE_MOVE | FUSE_CAP_SPLICE_WRITE | FUSE_CAP_ASYNC_READ;
  conn.want = conn.capable;
  EXPECT_EQ(fuse::configureSplice(conn, false), 0u);
  EXPECT_EQ(conn.want, FUSE_CAP_ASYNC_READ);
}

TEST(TestFuseCapabilities, SpliceOnRequestsOnlyWhatTheSessionOffers) {
  fuse_conn_info conn{};
  conn.capable = FUSE_CAP_SPLICE_READ | FUSE_CAP_SPLICE_MOVE | FUSE_CAP_SPLICE_WRITE;
  EXPECT_EQ(fuse::configureSplice(conn, true), conn.capable);
  EXPECT_EQ(conn.want, conn.capable);

  fuse_conn_info noSpliceRead{};
  noSpliceRead.capable = FUSE_CAP_SPLICE_MOVE | FUSE_CAP_SPLICE_WRITE;
  EXPECT_EQ(fuse::configureSplice(noSpliceRead, true), FUSE_CAP_SPLICE_MOVE | FUSE_CAP_SPLICE_WRITE);
}

TEST(TestFuseCapabilities, ParallelDiropsOffClearsPresetWant) {
  fuse_conn_info conn{};
  conn.capable = FUSE_CAP_PARALLEL_DIROPS | FUSE_CAP_ASYNC_READ;
  conn.want = conn.capable;
  EXPECT_FALSE(fuse::configureParallelDirops(conn, false));
  EXPECT_EQ(conn.want, FUSE_CAP_ASYNC_READ);
}

TEST_F(TestFuseInit, ParallelDiropsDisabledOnUnsupportedKernel) {
  ASSERT_NO_FATAL_FAILURE(runInit(false, false));
  EXPECT_EQ(finalWant_ & FUSE_CAP_PARALLEL_DIROPS, 0);
  EXPECT_EQ(reply_.flags & FUSE_PARALLEL_DIROPS, 0);
}

}  // namespace
}  // namespace hf3fs::test
