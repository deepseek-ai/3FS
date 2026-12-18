#include <algorithm>
#include <array>
#include <gtest/gtest.h>

#include "fbs/storage/Common.h"
#include "fuse/IoResult.h"

namespace hf3fs::test {
namespace {

struct Io {
  uint8_t *data;
  uint32_t length;
  void *userCtx;
  storage::IOResult result;
  storage::ChunkId chunkId;
  struct {
    storage::ChainId chainId;
  } routingTarget;
};

Io io(uint8_t *data, uint32_t requested, Result<uint32_t> returned, size_t iov = 0) {
  storage::IOResult result;
  result.lengthInfo = std::move(returned);
  return {data,
          requested,
          reinterpret_cast<void *>(iov),
          std::move(result),
          storage::ChunkId(meta::ChunkId(meta::InodeId(100), meta::LayoutVersion(0), 0).pack()),
          {storage::ChainId(1)}};
}

TEST(TestPioVResult, StableHoleAndEof) {
  for (bool hole : {false, true}) {
    std::array<uint8_t, 8> buf{'A', 'B', 0xcc, 0xcc, 'E', 'F', 'G', '\n'};
    std::vector<Io> ios{io(buf.data(), 4, 2), io(buf.data() + 4, 4, hole ? Result<uint32_t>(4) : Result<uint32_t>(0))};
    std::vector<ssize_t> res(1);
    lib::agent::detail::concatIoRes(true, res, ios, true, nullptr);
    EXPECT_EQ(res[0], hole ? 8 : 2);
    EXPECT_EQ(buf[2], hole ? 0 : 0xcc);
    EXPECT_EQ(buf[3], hole ? 0 : 0xcc);
  }
}

TEST(TestPioVResult, MissingChunksCannotCarryHoleStateAcrossIovs) {
  std::array<uint8_t, 8> a{'A', 'A', 'A', 'A', 0xcc, 0xcc, 0xcc, 0xcc};
  std::array<uint8_t, 8> b{0xcc, 0xcc, 0xcc, 0xcc, 'B', 'B', 'B', 'B'};
  std::vector<Io> ios{io(a.data(), 4, 4, 0),
                      io(a.data() + 4, 4, makeError(StorageClientCode::kChunkNotFound), 0),
                      io(b.data(), 4, makeError(StorageClientCode::kChunkNotFound), 1),
                      io(b.data() + 4, 4, 4, 1)};
  std::vector<ssize_t> res(2);
  std::vector<bool> missing(2);
  lib::agent::detail::concatIoRes(true, res, ios, true, &missing);
  EXPECT_EQ(res, (std::vector<ssize_t>{4, 8}));
  EXPECT_TRUE(missing[0]);
  EXPECT_TRUE(missing[1]);
  for (size_t i = 0; i < 4; ++i) {
    EXPECT_EQ(a[i + 4], 0xcc);
    EXPECT_EQ(b[i], 0);
  }
}

TEST(TestPioVResult, LeadingMissingChunkDoesNotEraseFollowingData) {
  std::array<uint8_t, 8> buf{0xcc, 0xcc, 0xcc, 0xcc, 'B', 'C', 'D', 'E'};
  std::vector<Io> ios{io(buf.data(), 4, makeError(StorageClientCode::kChunkNotFound)), io(buf.data() + 4, 4, 4)};
  std::vector<ssize_t> res(1);
  lib::agent::detail::concatIoRes(true, res, ios, true, nullptr);
  EXPECT_EQ(res[0], 8);
  EXPECT_EQ(buf, (std::array<uint8_t, 8>{0, 0, 0, 0, 'B', 'C', 'D', 'E'}));
}

TEST(TestPioVResult, ForbidHolesAndStorageErrorsRemainErrors) {
  for (bool forbid : {false, true}) {
    std::array<uint8_t, 8> buf{0xcc, 0xcc, 0xcc, 0xcc, 'B', 'C', 'D', 'E'};
    auto error = forbid ? StorageClientCode::kChunkNotFound : StorageClientCode::kInvalidArg;
    std::vector<Io> ios{io(buf.data(), 4, makeError(error)), io(buf.data() + 4, 4, 4)};
    std::vector<ssize_t> res(1);
    lib::agent::detail::concatIoRes(true, res, ios, !forbid, nullptr);
    auto expected = forbid ? ClientAgentCode::kHoleInIoOutcome : StorageClientCode::kInvalidArg;
    EXPECT_EQ(res[0], -static_cast<ssize_t>(expected));
    EXPECT_EQ(buf[0], 0xcc);
  }
}

TEST(TestPioVResult, SparseBatchResultsDoNotDependOnRequestPosition) {
  constexpr size_t kRequests = 8;
  constexpr uint32_t kReadSize = 100 * 1024;
  constexpr uint32_t kChunkSize = 32 * 1024;
  constexpr uint8_t kUnfilled = 0xcc;
  for (size_t dataIov = 0; dataIov < kRequests; ++dataIov) {
    SCOPED_TRACE(dataIov);
    std::vector<std::vector<uint8_t>> buffers(kRequests, std::vector<uint8_t>(kReadSize, kUnfilled));
    std::fill(buffers[dataIov].begin() + kChunkSize, buffers[dataIov].end(), 'D');
    std::vector<Io> ios;
    for (size_t iov = 0; iov < kRequests; ++iov) {
      for (uint32_t off = 0; off < kReadSize; off += kChunkSize) {
        auto len = std::min(kChunkSize, kReadSize - off);
        auto returned = iov == dataIov && off >= kChunkSize
                            ? Result<uint32_t>(len)
                            : Result<uint32_t>(makeError(StorageClientCode::kChunkNotFound));
        ios.push_back(io(buffers[iov].data() + off, len, std::move(returned), iov));
      }
    }
    std::vector<ssize_t> res(kRequests);
    std::vector<bool> missing(kRequests);
    lib::agent::detail::concatIoRes(true, res, ios, true, &missing);
    for (size_t iov = 0; iov < kRequests; ++iov) {
      EXPECT_TRUE(missing[iov]);
      EXPECT_EQ(res[iov], iov == dataIov ? kReadSize : 0);
      if (iov == dataIov) {
        EXPECT_TRUE(
            std::all_of(buffers[iov].begin(), buffers[iov].begin() + kChunkSize, [](auto b) { return b == 0; }));
        EXPECT_TRUE(
            std::all_of(buffers[iov].begin() + kChunkSize, buffers[iov].end(), [](auto b) { return b == 'D'; }));
      } else {
        EXPECT_TRUE(std::all_of(buffers[iov].begin(), buffers[iov].end(), [](auto b) { return b == kUnfilled; }));
      }
    }
  }
}

TEST(TestPioVResult, NonconsecutiveIovIndicesKeepIndependentHoleState) {
  std::array<uint8_t, 4> a{0xcc, 0xcc, 0xcc, 0xcc};
  std::array<uint8_t, 8> b{0xcc, 0xcc, 0xcc, 0xcc, 'B', 'C', 'D', 'E'};
  std::vector<Io> ios{io(a.data(), 4, makeError(StorageClientCode::kChunkNotFound), 2),
                      io(b.data(), 4, makeError(StorageClientCode::kChunkNotFound), 5),
                      io(b.data() + 4, 4, 4, 5)};
  std::vector<ssize_t> res(7);
  res[0] = -static_cast<ssize_t>(StorageClientCode::kInvalidArg);
  auto expected = res;
  expected[5] = 8;
  std::vector<bool> missing(7);
  lib::agent::detail::concatIoRes(true, res, ios, true, &missing);
  EXPECT_EQ(res, expected);
  EXPECT_EQ(missing, (std::vector<bool>{false, false, true, false, false, true, false}));
  EXPECT_EQ(a, (std::array<uint8_t, 4>{0xcc, 0xcc, 0xcc, 0xcc}));
  EXPECT_EQ(b, (std::array<uint8_t, 8>{0, 0, 0, 0, 'B', 'C', 'D', 'E'}));
}

TEST(TestPioVResult, PartialAndMissingChunksFillOnlyBeforeLastData) {
  std::array<uint8_t, 16> buf{'A', 'B', 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 'C', 'D', 'E', 'F', 0xcc, 0xcc, 0xcc, 0xcc};
  std::vector<Io> ios{io(buf.data(), 4, 2),
                      io(buf.data() + 4, 4, makeError(StorageClientCode::kChunkNotFound)),
                      io(buf.data() + 8, 4, 4),
                      io(buf.data() + 12, 4, makeError(StorageClientCode::kChunkNotFound))};
  std::vector<ssize_t> res(1);
  lib::agent::detail::concatIoRes(true, res, ios, true, nullptr);
  EXPECT_EQ(res[0], 12);
  EXPECT_EQ(buf, (std::array<uint8_t, 16>{'A', 'B', 0, 0, 0, 0, 0, 0, 'C', 'D', 'E', 'F', 0xcc, 0xcc, 0xcc, 0xcc}));
}

TEST(TestPioVResult, DataAfterHoleAndErrorDoesNotRecoverOrReplaceError) {
  for (bool allowHoles : {false, true}) {
    SCOPED_TRACE(allowHoles);
    std::array<uint8_t, 12> buf{0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 'A', 'B', 'C', 'D'};
    auto before = buf;
    std::vector<Io> ios{io(buf.data(), 4, makeError(StorageClientCode::kChunkNotFound)),
                        io(buf.data() + 4, 4, makeError(StorageClientCode::kRemoteIOError)),
                        io(buf.data() + 8, 4, 4)};
    std::vector<ssize_t> res(1);
    std::vector<bool> missing(1);
    lib::agent::detail::concatIoRes(true, res, ios, allowHoles, &missing);
    EXPECT_EQ(res[0], -static_cast<ssize_t>(StorageClientCode::kRemoteIOError));
    EXPECT_EQ(buf, before);
    EXPECT_TRUE(missing[0]);
  }
}

TEST(TestPioVResult, PreexistingErrorPreservesBufferAndRecordsMissingChunks) {
  std::array<uint8_t, 8> buf{0xcc, 0xcc, 0xcc, 0xcc, 'A', 'B', 'C', 'D'};
  auto before = buf;
  std::vector<Io> ios{io(buf.data(), 4, makeError(StorageClientCode::kChunkNotFound)), io(buf.data() + 4, 4, 4)};
  auto error = -static_cast<ssize_t>(StorageClientCode::kInvalidArg);
  std::vector<ssize_t> res{error};
  std::vector<bool> missing(1);
  lib::agent::detail::concatIoRes(true, res, ios, true, &missing);
  EXPECT_EQ(res[0], error);
  EXPECT_EQ(buf, before);
  EXPECT_TRUE(missing[0]);
}

}  // namespace
}  // namespace hf3fs::test
