#include <array>
#include <fcntl.h>
#include <folly/FileUtil.h>
#include <folly/experimental/TestUtil.h>
#include <gtest/gtest.h>
#include <limits>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "common/net/NodeSharedRDMABandwidth.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::net {
namespace {

class TestNodeSharedRDMABandwidth : public ::testing::Test {
 protected:
  auto open(std::string_view deviceName = "nic@local",
            uint8_t portNum = 1,
            double ratio = 1,
            double burst = 0,
            bool participate = true) {
    return NodeSharedRDMABandwidth::open(directory_.path().string(),
                                         deviceName,
                                         portNum,
                                         1000,
                                         ratio,
                                         burst,
                                         participate);
  }

  // Child opens its own mapping. _exit also exercises kernel cleanup without C++ destructors.
  void runChild(auto test) {
    auto pid = fork();
    ASSERT_GE(pid, 0);
    if (pid == 0) {
      _exit(test() ? 0 : 1);
    }
    int status = 0;
    ASSERT_EQ(waitpid(pid, &status, 0), pid);
    ASSERT_TRUE(WIFEXITED(status));
    ASSERT_EQ(WEXITSTATUS(status), 0);
  }

  folly::test::TemporaryDirectory directory_;
};

TEST_F(TestNodeSharedRDMABandwidth, IndependentClientsChargeOneBucketAndRespectDeadline) {
  auto bucket = open();
  ASSERT_TRUE(bucket);
  // Each batch costs one minute at this rate. An idle bucket admits one oversized batch.
  ASSERT_EQ((*bucket)->reserve(60'000, 0_ms), 0_ms);
  runChild([&] {
    auto child = open();
    if (!child || (*child)->reserve(60'000, 1_s)) {
      return false;
    }
    auto wait = (*child)->reserve(60'000, 65_s);
    return wait && *wait > 40_s;
  });
  // The child's rejected attempt was free and its successful reservation survived exit.
  auto wait = (*bucket)->reserve(60'000, 125_s);
  ASSERT_TRUE(wait);
  EXPECT_GT(*wait, 100_s);
  auto secondPort = open("nic@local", 2);
  ASSERT_TRUE(secondPort);
  EXPECT_EQ((*secondPort)->reserve(60'000, 0_ms), 0_ms);
  auto secondDevice = open("nic@other", 1);
  ASSERT_TRUE(secondDevice);
  EXPECT_EQ((*secondDevice)->reserve(60'000, 0_ms), 0_ms);
}

TEST_F(TestNodeSharedRDMABandwidth, CreatesPortFileDirectlyInSharedDirectory) {
  ASSERT_OK(open("mlx5_0", 1));
  auto path = directory_.path() / "hf3fs_rdma_bandwidth_mlx5_0_1";
  ASSERT_TRUE(folly::fs::is_regular_file(path));
  ASSERT_EQ(0, symlink(path.c_str(), (directory_.path() / "hf3fs_rdma_bandwidth_mlx5_0_2").c_str()));
  ASSERT_ERROR(open("mlx5_0", 2), StatusCode::kIOError);
}

TEST_F(TestNodeSharedRDMABandwidth, CreatesWithSharedPermissionsDespiteUmask) {
  runChild([&] {
    umask(0077);
    return open().hasValue();
  });
  auto path = directory_.path() / "hf3fs_rdma_bandwidth_nic@local_1";
  struct stat info {};
  ASSERT_EQ(0, stat(path.c_str(), &info));
  EXPECT_EQ(0666, info.st_mode & 0777);
}

TEST_F(TestNodeSharedRDMABandwidth, ReopeningLegacyPermissionsPreservesReservations) {
  auto bucket = open();
  ASSERT_OK(bucket);
  ASSERT_EQ(0_ms, (*bucket)->reserve(60'000, 0_ms));
  auto path = directory_.path() / "hf3fs_rdma_bandwidth_nic@local_1";
  auto alias = directory_.path() / "alias";
  ASSERT_EQ(0, link(path.c_str(), alias.c_str()));
  for (mode_t mode : {0600, 0640, 0660, 0644}) {
    SCOPED_TRACE(mode);
    ASSERT_EQ(0, chmod(path.c_str(), mode));
    auto reopened = open();
    ASSERT_OK(reopened);
    for (const auto &name : {path, alias}) {
      struct stat info {};
      ASSERT_EQ(0, stat(name.c_str(), &info));
      EXPECT_EQ(geteuid() == 0 && mode != 0644 ? 0666 : mode, info.st_mode & 0777) << name;
    }
    EXPECT_FALSE((*reopened)->reserve(60'000, 0_ms));
  }
}

TEST_F(TestNodeSharedRDMABandwidth, PreservesPermissionsOnUnknownFormat) {
  ASSERT_OK(open());
  auto path = directory_.path() / "hf3fs_rdma_bandwidth_nic@local_1";
  FdWrapper file(::open(path.c_str(), O_RDWR | O_CLOEXEC));
  ASSERT_TRUE(file.valid());
  ASSERT_EQ(0, fchmod(file, 0600));
  uint64_t unknownMagic = 1;
  ASSERT_EQ(sizeof(unknownMagic), pwrite(file, &unknownMagic, sizeof(unknownMagic), 0));
  ASSERT_ERROR(open(), StatusCode::kInvalidConfig);
  struct stat info {};
  ASSERT_EQ(0, fstat(file, &info));
  EXPECT_EQ(0600, info.st_mode & 0777);
}

TEST_F(TestNodeSharedRDMABandwidth, ReopensEmptyLegacyFile) {
  auto path = directory_.path() / "hf3fs_rdma_bandwidth_nic@local_1";
  FdWrapper file(::open(path.c_str(), O_CREAT | O_EXCL | O_RDWR, 0600));
  ASSERT_TRUE(file.valid());
  ASSERT_OK(open());
  struct stat info {};
  ASSERT_EQ(0, fstat(file, &info));
  EXPECT_EQ(geteuid() == 0 ? 0666 : 0600, info.st_mode & 0777);
}

TEST_F(TestNodeSharedRDMABandwidth, ConcurrentAdmissionGrantsExactlyOneIdleBurst) {
  int ready[2], start[2];
  ASSERT_EQ(pipe(ready), 0);
  FdWrapper readyRead(ready[0]), readyWrite(ready[1]);
  ASSERT_EQ(pipe(start), 0);
  FdWrapper startRead(start[0]), startWrite(start[1]);
  std::array<pid_t, 4> children{};
  for (auto &child : children) {
    child = fork();
    if (child < 0) {
      ADD_FAILURE() << "fork errno " << errno;
      break;
    }
    if (child == 0) {
      readyRead.close();
      startWrite.close();
      auto bucket = open();
      if (!bucket || folly::writeNoInt(readyWrite, "R", 1) != 1) {
        _exit(2);
      }
      readyWrite.close();
      char dummy;
      if (folly::readNoInt(startRead, &dummy, 1) != 0) {
        _exit(2);
      }
      _exit((*bucket)->reserve(60'000, 0_ms) ? 1 : 0);
    }
  }
  // Closing start's writer releases every independently attached child together.
  readyWrite.close();
  startRead.close();
  std::array<char, children.size()> marks;
  EXPECT_EQ(folly::readFull(readyRead, marks.data(), marks.size()), static_cast<ssize_t>(marks.size()));
  startWrite.close();
  int admitted = 0;
  for (auto pid : children) {
    if (pid <= 0) {
      break;
    }
    int status = 0;
    EXPECT_EQ(waitpid(pid, &status, 0), pid);
    EXPECT_TRUE(WIFEXITED(status));
    EXPECT_LE(WEXITSTATUS(status), 1);
    admitted += WEXITSTATUS(status) == 1;
  }
  EXPECT_EQ(admitted, 1);
}

TEST_F(TestNodeSharedRDMABandwidth, LivePolicyChangesAndReattachmentPreserveDebt) {
  auto bucket = open();
  ASSERT_TRUE(bucket);
  ASSERT_EQ((*bucket)->reserve(60'000, 0_ms), 0_ms);
  runChild([&] {
    auto child = open();
    return child && (*child)->updatePolicy(1, 0, 0, 0);
  });
  ASSERT_ERROR(open(), StatusCode::kInvalidConfig);
  ASSERT_EQ((*bucket)->reserve(60'000, 0_ms), 0_ms);
  ASSERT_OK((*bucket)->updatePolicy(1, 0, 0, 0));  // same hot update delivered later
  ASSERT_ERROR((*bucket)->updatePolicy(1, 0, 0.5, 0), StatusCode::kInvalidConfig);

  auto second = open("nic@local", 1, 0);
  ASSERT_TRUE(second);
  ASSERT_OK((*second)->updatePolicy(0, 0, 0.5, 0));
  EXPECT_FALSE((*bucket)->reserve(60'000, 0_ms));
  EXPECT_FALSE((*second)->reserve(60'000, 0_ms));
  bucket->reset();
  ASSERT_ERROR(open(), StatusCode::kInvalidConfig);
  second->reset();

  // A new launch can set policy once all holders exit. It retains prior reservations.
  auto reopened = open();
  ASSERT_TRUE(reopened);
  EXPECT_FALSE((*reopened)->reserve(60'000, 0_ms));
}

TEST_F(TestNodeSharedRDMABandwidth, DormantMappingsCanJoinAndLeaveWithoutResettingDebt) {
  auto dormant = open("nic@local", 1, 0, 0, false);
  ASSERT_OK(dormant);
  runChild([&] {
    auto child = open();
    return child && (*child)->reserve(60'000, 0_ms) == 0_ms;
  });

  auto active = open();
  ASSERT_OK(active);
  auto other = open("nic@local", 1, 0.5, 0, false);
  ASSERT_OK(other);
  ASSERT_ERROR((*other)->updatePolicy(1, 0, 0.5, 0), StatusCode::kInvalidConfig);
  ASSERT_RESULT_EQ(false, (*dormant)->setParticipating(true, 0, 0));
  ASSERT_FALSE((*dormant)->reserve(1, 0_ms));
  ASSERT_OK((*active)->setParticipating(false, 1, 0));

  // The follower is now the sole participant. Neither a stale retry nor a newly
  // started client can replace the policy it pinned when joining.
  ASSERT_RESULT_EQ(false, (*dormant)->setParticipating(true, 0, 0));
  runChild([&] {
    auto newcomer = open("nic@local", 1, 0);
    return newcomer.hasError() && newcomer.error().code() == StatusCode::kInvalidConfig;
  });
  ASSERT_RESULT_EQ(true, (*dormant)->setParticipating(true, 1, 0));
  ASSERT_ERROR((*dormant)->setParticipating(true, -1, 0), StatusCode::kInvalidConfig);
  ASSERT_ERROR(open("nic@local", 1, 0), StatusCode::kInvalidConfig);
  ASSERT_OK((*dormant)->setParticipating(false, 1, 0));
  ASSERT_RESULT_EQ(true, (*other)->setParticipating(true, 0.5, 0));
  EXPECT_FALSE((*other)->reserve(1, 0_ms));

  // A request already routed through the now-dormant handle still uses the new
  // participant's policy, and shares its reservation with that participant.
  auto wait = (*active)->reserve(60'000, 65_s);
  ASSERT_TRUE(wait);
  EXPECT_GT(*wait, 40_s);
  EXPECT_FALSE((*other)->reserve(1, 125_s));
}

TEST_F(TestNodeSharedRDMABandwidth, InvalidPolicyAndPortIdentity) {
  ASSERT_ERROR(open("nic@local", 1, -1, 0, false), StatusCode::kInvalidConfig);
  ASSERT_ERROR(open("../two"), StatusCode::kInvalidConfig);
  ASSERT_ERROR(open(""), StatusCode::kInvalidConfig);
  ASSERT_ERROR(open(std::string_view("bad\0name", 8)), StatusCode::kInvalidConfig);
  ASSERT_ERROR(open("nic@local", 0), StatusCode::kInvalidConfig);
  ASSERT_ERROR(open("nic@local", 1, -1), StatusCode::kInvalidConfig);
  ASSERT_ERROR(open("nic@local", 1, std::numeric_limits<double>::quiet_NaN()), StatusCode::kInvalidConfig);
  ASSERT_ERROR(open("nic@local", 1, 1, -1), StatusCode::kInvalidConfig);
  ASSERT_ERROR(NodeSharedRDMABandwidth::open(directory_.path().string(), "nic@local", 1, 0, 1, 0),
               StatusCode::kInvalidConfig);
  auto tinyRate = NodeSharedRDMABandwidth::open(directory_.path().string(), "nic@local", 1, 1, 1, 0);
  ASSERT_TRUE(tinyRate);
  EXPECT_FALSE((*tinyRate)->reserve(std::numeric_limits<uint64_t>::max(), 1_s));
  EXPECT_EQ((*tinyRate)->reserve(1, 0_ms), 0_ms);
}

}  // namespace
}  // namespace hf3fs::net
