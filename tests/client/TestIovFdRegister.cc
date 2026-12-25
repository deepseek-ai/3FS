#include <chrono>
#include <fcntl.h>
#include <gtest/gtest.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>

#include "common/utils/StatusCode.h"
#include "fuse/IoRingDoorbell.h"
#include "fuse/IovFdRegister.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::test {
namespace {
folly::File makeMemfd(size_t size) {
  int fd = memfd_create("iov-fd-register-test", MFD_CLOEXEC);
  EXPECT_GE(fd, 0);
  EXPECT_EQ(ftruncate(fd, size), 0);
  return folly::File(fd, true);
}

// what the daemon does with a registering thread's fd
Result<folly::File> reopen(int fd, int flags) { return fuse::openCallerFd(getpid(), gettid(), fd, flags); }

ino_t inodeOf(int fd) {
  struct stat st {};
  EXPECT_EQ(fstat(fd, &st), 0);
  return st.st_ino;
}
}  // namespace

TEST(IovFdRegister, ParseTarget) {
  EXPECT_FALSE(fuse::parseIovFdTarget("/dev/shm/hf3fs-iov-1234").has_value());
  EXPECT_FALSE(fuse::parseIovFdTarget("fd").has_value());

  auto mem = fuse::parseIovFdTarget("fd:7");
  ASSERT_TRUE(mem.has_value());
  ASSERT_OK(*mem);
  EXPECT_EQ((*mem)->memFd, 7);
  EXPECT_EQ((*mem)->doorbellFd, -1);

  auto ring = fuse::parseIovFdTarget("fd:7,12");
  ASSERT_TRUE(ring.has_value());
  ASSERT_OK(*ring);
  EXPECT_EQ((*ring)->memFd, 7);
  EXPECT_EQ((*ring)->doorbellFd, 12);

  for (auto bad : {"fd:", "fd:x", "fd:-1", "fd:7,", "fd:7,x", "fd:7,-1", "fd:7 ", "fd:7,8,9"}) {
    auto res = fuse::parseIovFdTarget(bad);
    ASSERT_TRUE(res.has_value()) << bad;
    ASSERT_ERROR(*res, StatusCode::kInvalidArg);
  }
}

TEST(IovFdRegister, OpenCallerFd) {
  auto mem = makeMemfd(4096);
  auto opened = reopen(mem.fd(), O_RDWR);
  ASSERT_OK(opened);
  // a new open of the same memory
  EXPECT_NE(opened->fd(), mem.fd());
  EXPECT_EQ(inodeOf(opened->fd()), inodeOf(mem.fd()));

  // a closed descriptor
  int closed = dup(mem.fd());
  ASSERT_GE(closed, 0);
  close(closed);
  ASSERT_ERROR(reopen(closed, O_RDWR), StatusCode::kNotSupported);

  // the caller is outside the daemon's pid namespace
  ASSERT_ERROR(fuse::openCallerFd(0, 0, mem.fd(), O_RDWR), StatusCode::kNotSupported);
}

TEST(IovFdRegister, CheckMemory) {
  auto mem = makeMemfd(1 << 20);
  auto size = fuse::checkIovMemory(mem.fd(), getuid());
  ASSERT_OK(size);
  EXPECT_EQ(*size, 1u << 20);

  // owned by somebody else
  ASSERT_ERROR(fuse::checkIovMemory(mem.fd(), getuid() + 1), StatusCode::kNotSupported);

  // not a regular file
  int p[2];
  ASSERT_EQ(pipe2(p, O_CLOEXEC), 0);
  folly::File r(p[0], true), w(p[1], true);
  ASSERT_ERROR(fuse::checkIovMemory(r.fd(), getuid()), StatusCode::kNotSupported);

  // a regular file, but not memory
  folly::File proc(open("/proc/self/status", O_RDONLY | O_CLOEXEC), true);
  ASSERT_GE(proc.fd(), 0);
  ASSERT_ERROR(fuse::checkIovMemory(proc.fd(), getuid()), StatusCode::kNotSupported);
}

TEST(IovFdRegister, CheckPathFile) {
  auto mem = makeMemfd(1 << 20);
  auto size = fuse::checkPathIovFile(mem.fd(), getuid(), false);
  ASSERT_OK(size);
  EXPECT_EQ(*size, 1u << 20);

  // owned by somebody else: only a shared registration may name it
  ASSERT_ERROR(fuse::checkPathIovFile(mem.fd(), getuid() + 1, false), StatusCode::kInvalidArg);
  ASSERT_OK(fuse::checkPathIovFile(mem.fd(), getuid() + 1, true));

  // a regular file, but not memory: rejected even when shared
  folly::File proc(open("/proc/self/status", O_RDONLY | O_CLOEXEC), true);
  ASSERT_GE(proc.fd(), 0);
  ASSERT_ERROR(fuse::checkPathIovFile(proc.fd(), getuid(), false), StatusCode::kInvalidArg);
  ASSERT_ERROR(fuse::checkPathIovFile(proc.fd(), getuid(), true), StatusCode::kInvalidArg);

  // not a regular file
  int p[2];
  ASSERT_EQ(pipe2(p, O_CLOEXEC), 0);
  folly::File r(p[0], true), w(p[1], true);
  ASSERT_ERROR(fuse::checkPathIovFile(r.fd(), getuid(), false), StatusCode::kInvalidArg);
}

TEST(IovFdRegister, RemoveRegisteredShmFile) {
  if (::access("/dev/shm", D_OK) != 0) {
    GTEST_SKIP() << "/dev/shm is not available";
  }
  char dir[] = "/dev/shm/iov-path-register-XXXXXX";
  ASSERT_NE(mkdtemp(dir), nullptr);
  const std::string path = std::string(dir) + "/shm";
  {
    folly::File f(open(path.c_str(), O_CREAT | O_WRONLY | O_CLOEXEC, 0600), true);
    ASSERT_GE(f.fd(), 0);
    ASSERT_EQ(ftruncate(f.fd(), 4096), 0);
  }

  // not the owner's file: left alone
  EXPECT_FALSE(fuse::removeRegisteredShmFile(Path(path), getuid() + 1));
  EXPECT_EQ(::access(path.c_str(), F_OK), 0);

  // the owner's file: removed
  EXPECT_TRUE(fuse::removeRegisteredShmFile(Path(path), getuid()));
  EXPECT_EQ(::access(path.c_str(), F_OK), -1);

  // a symlink naming a file outside the shm filesystems: the target survives
  const std::string link = std::string(dir) + "/link";
  ASSERT_EQ(symlink("/proc/self/status", link.c_str()), 0);
  EXPECT_FALSE(fuse::removeRegisteredShmFile(Path(link), getuid()));
  EXPECT_EQ(::access("/proc/self/status", F_OK), 0);
  unlink(link.c_str());

  // not memory-backed, and missing files are not removed either
  EXPECT_FALSE(fuse::removeRegisteredShmFile(Path("/proc/self/status"), getuid()));
  EXPECT_FALSE(fuse::removeRegisteredShmFile(Path(std::string(dir) + "/missing"), getuid()));

  rmdir(dir);
}

TEST(IovFdRegister, CheckDoorbell) {
  int p[2];
  ASSERT_EQ(pipe2(p, O_CLOEXEC | O_NONBLOCK), 0);
  folly::File r(p[0], true), w(p[1], true);
  auto pipe = fuse::checkIovDoorbell(r.fd(), getuid());
  ASSERT_OK(pipe);
  EXPECT_EQ(pipe->second, inodeOf(r.fd()));

  ASSERT_ERROR(fuse::checkIovDoorbell(r.fd(), getuid() + 1), StatusCode::kNotSupported);

  auto mem = makeMemfd(4096);
  ASSERT_ERROR(fuse::checkIovDoorbell(mem.fd(), getuid()), StatusCode::kNotSupported);

  // a named fifo: draining it could steal another reader's data
  char dir[] = "/tmp/iov-fd-register-XXXXXX";
  ASSERT_NE(mkdtemp(dir), nullptr);
  auto fifo = std::string(dir) + "/fifo";
  ASSERT_EQ(mkfifo(fifo.c_str(), 0600), 0);
  folly::File named(open(fifo.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC), true);
  ASSERT_GE(named.fd(), 0);
  auto res = fuse::checkIovDoorbell(named.fd(), getuid());
  unlink(fifo.c_str());
  rmdir(dir);
  ASSERT_ERROR(res, StatusCode::kNotSupported);
}

TEST(IoRingDoorbells, RingAndShare) {
  fuse::IoRingDoorbells doorbells;
  ASSERT_OK(doorbells.init());

  int p[2];
  ASSERT_EQ(pipe2(p, O_CLOEXEC | O_NONBLOCK), 0);
  folly::File r(p[0], true), w(p[1], true);

  // as the daemon does at every ring registration
  auto attach = [&](bool &shared) -> Result<std::shared_ptr<fuse::IoRingDoorbells::Doorbell>> {
    auto opened = reopen(r.fd(), O_RDONLY | O_NONBLOCK);
    RETURN_ON_ERROR(opened);
    auto pipe = fuse::checkIovDoorbell(opened->fd(), getuid());
    RETURN_ON_ERROR(pipe);
    return doorbells.attach(std::move(*opened), pipe->first, pipe->second, shared);
  };

  bool shared = true;
  auto first = attach(shared);
  ASSERT_OK(first);
  EXPECT_FALSE(shared);
  // a second ring of the same process and mount names the same pipe
  auto second = attach(shared);
  ASSERT_OK(second);
  EXPECT_TRUE(shared);
  EXPECT_EQ(first->get(), second->get());
  EXPECT_EQ(doorbells.attached(), 1u);

  EXPECT_EQ(doorbells.wait(0), 0u);
  // several rings in a burst drain in one wait, which counts every one of them
  for (int i = 0; i < 1000; ++i) {
    ASSERT_EQ(write(w.fd(), "x", 1), 1);
  }
  EXPECT_EQ(doorbells.wait(1000), 1000u);
  EXPECT_EQ(doorbells.wait(0), 0u);

  // a doorbell stays while a ring holds it
  first->reset();
  ASSERT_EQ(write(w.fd(), "x", 1), 1);
  EXPECT_EQ(doorbells.wait(1000), 1u);
  second->reset();
  EXPECT_EQ(doorbells.attached(), 0u);
  ASSERT_EQ(write(w.fd(), "x", 1), 1);
  EXPECT_EQ(doorbells.wait(0), 0u);

  // attaching the pipe again starts over
  auto again = attach(shared);
  ASSERT_OK(again);
  EXPECT_FALSE(shared);
  EXPECT_EQ(doorbells.wait(1000), 1u);  // the byte left above
}

TEST(IoRingDoorbells, WakeAndHangup) {
  fuse::IoRingDoorbells doorbells;
  ASSERT_OK(doorbells.init());

  auto start = std::chrono::steady_clock::now();
  std::thread waker([&] {
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    doorbells.wake();
  });
  EXPECT_EQ(doorbells.wait(10000), 0u);
  waker.join();
  EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::seconds(5));

  int p[2];
  ASSERT_EQ(pipe2(p, O_CLOEXEC | O_NONBLOCK), 0);
  folly::File r(p[0], true), w(p[1], true);
  auto opened = reopen(r.fd(), O_RDONLY | O_NONBLOCK);
  ASSERT_OK(opened);
  auto pipe = fuse::checkIovDoorbell(opened->fd(), getuid());
  ASSERT_OK(pipe);
  bool shared = true;
  auto doorbell = doorbells.attach(std::move(*opened), pipe->first, pipe->second, shared);
  ASSERT_OK(doorbell);

  // the client is gone: a last ring still counts, then the hangup is dropped
  // from the set instead of keeping it ready
  ASSERT_EQ(write(w.fd(), "x", 1), 1);
  w.close();
  EXPECT_EQ(doorbells.wait(1000), 1u);
  start = std::chrono::steady_clock::now();
  EXPECT_EQ(doorbells.wait(200), 0u);
  EXPECT_GE(std::chrono::steady_clock::now() - start, std::chrono::milliseconds(100));
  EXPECT_EQ(doorbells.attached(), 1u);  // until its rings are swept
  doorbell->reset();
  EXPECT_EQ(doorbells.attached(), 0u);
}
}  // namespace hf3fs::test
