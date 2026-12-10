#include <array>
#include <cstring>
#include <fcntl.h>
#include <gtest/gtest.h>
#include <memory>
#include <sys/mman.h>
#include <type_traits>
#include <unistd.h>
#include <variant>
#include <vector>

#include "client/storage/StorageClientInMem.h"
#include "common/net/ib/RDMABuf.h"
#include "fuse/IoRing.h"
#include "fuse/IovTable.h"
#include "fuse/PioV.h"
#include "tests/FakeMgmtdClient.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::fuse {
namespace {

using storage::client::IOBuffer;

// RDMABuf::Inner is private; naming it through decltype lets tests build an unregistered device-memory buffer
// (no IB devices, no MRs) so the device-buffer code paths can run without GPU hardware.
using RDMABufInner = std::remove_pointer_t<decltype(std::declval<const net::RDMABuf &>().raw())>;

std::shared_ptr<IOBuffer> makeBuf(uint8_t *mem, size_t len, bool device = false) {
  return std::make_shared<IOBuffer>(net::RDMABuf(new RDMABufInner(mem, len, device)));
}

class TestShm {
 public:
  explicit TestShm(size_t size)
      : name_("/hf3fs-iov-gdr-" + Uuid::random().toHexString()) {
    int fd = shm_open(name_.c_str(), O_CREAT | O_EXCL | O_RDWR, 0600);
    valid_ = fd >= 0 && ftruncate(fd, static_cast<off_t>(size)) == 0;
    if (fd >= 0) close(fd);
  }
  ~TestShm() { shm_unlink(name_.c_str()); }
  bool valid() const { return valid_; }
  Path path() const { return Path("/dev/shm") / name_.substr(1); }

 private:
  std::string name_;
  bool valid_ = false;
};

IoArgs makeArgs(const Uuid &id, size_t off, size_t len) {
  IoArgs args{};
  std::memcpy(args.bufId, id.data, sizeof(args.bufId));
  args.bufOff = off;
  args.ioLen = len;
  return args;
}

class TestIovTableGdr : public ::testing::Test {
 protected:
  TestIovTableGdr()
      : mgmtd_(tests::FakeMgmtdClient::create()),
        storageClient_(ClientId::random(), storageConfig_, *mgmtd_) {}

  // Chunk reads of 4 bytes each into `data`, all belonging to iov 0.
  std::vector<storage::client::ReadIO> makeReads(uint8_t *data,
                                                 IOBuffer *buffer,
                                                 std::vector<Result<uint32_t>> results) {
    std::vector<storage::client::ReadIO> reads;
    for (uint32_t i = 0; i < results.size(); ++i) {
      auto chunkId = storage::ChunkId(meta::ChunkId(meta::InodeId{90}, 0, i).pack());
      auto read = storageClient_.createReadIO({}, chunkId, 0, 4, data + 4 * i, buffer, nullptr);
      read.result.lengthInfo = std::move(results[i]);
      reads.push_back(std::move(read));
    }
    return reads;
  }

  storage::client::StorageClient::Config storageConfig_;
  std::shared_ptr<tests::FakeMgmtdClient> mgmtd_;
  storage::client::StorageClientInMem storageClient_;
};

TEST_F(TestIovTableGdr, NegativeIoDepthIsBoundedAndRejectsIntMin) {
  constexpr int kEntries = 32;
  TestShm shm(IoRing::bytesRequired(kEntries));
  if (!shm.valid()) GTEST_SKIP() << "POSIX shared memory is unavailable";

  meta::UserInfo owner{meta::Uid(11), meta::Gid(12)};
  IovTable table;
  table.init(Path("/mnt/3fs"), 8);
  auto add = [&](const char *suffix) {
    auto key = Uuid::random().toHexString() + suffix;
    auto res = table.addIov(key.c_str(), shm.path(), 2001, owner, folly::Executor::KeepAlive<>{}, storageClient_);
    if (res) {
      EXPECT_TRUE(res->second && res->second->isIoRing);
      EXPECT_FALSE(table.rmIov(key.c_str(), owner).hasError());
    }
    return res;
  };

  ASSERT_OK(add(".r-16"));
  ASSERT_OK(add(".w-32"));
  ASSERT_OK(add(".r0"));
  ASSERT_ERROR(add(".r-2147483648"), StatusCode::kInvalidArg);
  ASSERT_ERROR(add(".w-33"), StatusCode::kInvalidArg);

  IovTable uninit;  // null-table guard
  auto key = Uuid::random().toHexString() + ".r1";
  ASSERT_ERROR(uninit.addIov(key.c_str(), shm.path(), 1, owner, folly::Executor::KeepAlive<>{}, storageClient_),
               StatusCode::kInvalidArg);
}

TEST_F(TestIovTableGdr, GpuIovAddRemoveAndUidAuth) {
  std::array<uint8_t, 4096> mem{};
  IovTable table;
  table.init(Path("/mnt/3fs"), 8);
  const meta::Uid owner(100), other(200);
  const auto id = Uuid::random();

  ASSERT_ERROR(table.addGpuIov(id, owner, nullptr), StatusCode::kInvalidArg);
  auto buf = makeBuf(mem.data(), mem.size());
  std::weak_ptr<IOBuffer> weak = buf;
  ASSERT_OK(table.addGpuIov(id, owner, buf));
  ASSERT_ERROR(table.addGpuIov(id, owner, buf), MetaCode::kExists);
  buf.reset();
  EXPECT_FALSE(weak.expired());  // the table holds a reference

  auto args = makeArgs(id, 16, 64);
  IoSqe sqe{0, nullptr};
  std::vector<Result<IoBufForIO>> out;
  table.lookupBufs(out, &args, &sqe, 1, 1, other);  // GPU IOVs are invisible to other uids
  table.lookupBufs(out, &args, &sqe, 1, 1, owner);
  ASSERT_EQ(out.size(), 2u);
  EXPECT_TRUE(out[0].hasError());
  ASSERT_OK(out[1]);
  auto *gpu = std::get_if<GpuBufForIO>(&*out[1]);
  ASSERT_NE(gpu, nullptr);
  EXPECT_EQ(gpu->ptr(), mem.data() + 16);
  ASSERT_OK(gpu->memh(64));
  EXPECT_EQ(*gpu->memh(64), weak.lock().get());
  ASSERT_ERROR(gpu->memh(mem.size()), StatusCode::kInvalidArg);

  ASSERT_ERROR(table.rmGpuIov(id, other), MetaCode::kNoPermission);
  ASSERT_OK(table.rmGpuIov(id, owner));
  ASSERT_ERROR(table.rmGpuIov(id, owner), MetaCode::kNotFound);
  EXPECT_FALSE(weak.expired());  // an in-flight IO view keeps the buffer (and its MR) alive
  out.clear();
  EXPECT_TRUE(weak.expired());

  ASSERT_OK(table.addGpuIov(id, owner, makeBuf(mem.data(), mem.size())));
  table.clearGpuIovs();
  ASSERT_ERROR(table.rmGpuIov(id, owner), MetaCode::kNotFound);
}

TEST_F(TestIovTableGdr, LookupBufsValidatesSqeIndexAndBounds) {
  std::array<uint8_t, 4096> mem{};
  IovTable table;
  table.init(Path("/mnt/3fs"), 8);
  const meta::Uid uid(7);
  const auto id = Uuid::random();
  ASSERT_OK(table.addGpuIov(id, uid, makeBuf(mem.data(), mem.size())));

  std::array<IoArgs, 3> args{makeArgs(id, 0, 4096), makeArgs(id, 4000, 97), makeArgs(Uuid::random(), 0, 1)};
  std::array<IoSqe, 6> sqes{IoSqe{0, nullptr},
                            IoSqe{-1, nullptr},
                            IoSqe{3, nullptr},
                            IoSqe{INT32_MIN, nullptr},
                            IoSqe{1, nullptr},
                            IoSqe{2, nullptr}};
  std::vector<Result<IoBufForIO>> out;
  table.lookupBufs(out, args.data(), sqes.data(), sqes.size(), args.size(), uid);
  ASSERT_EQ(out.size(), sqes.size());
  EXPECT_FALSE(out[0].hasError());
  for (size_t i = 1; i < out.size(); ++i) {
    EXPECT_TRUE(out[i].hasError()) << i;
  }

  out.clear();
  table.lookupBufs(out, nullptr, sqes.data(), 1, 1, uid);  // null args
  IovTable uninit;
  uninit.lookupBufs(out, args.data(), sqes.data(), 1, 1, uid);  // null table
  ASSERT_EQ(out.size(), 2u);
  EXPECT_TRUE(out[0].hasError());
  EXPECT_TRUE(out[1].hasError());
}

TEST_F(TestIovTableGdr, ConcatIoResErrorAfterHoleStaysNegativeWithoutZeroFill) {
  for (auto first : {Result<uint32_t>(makeError(StorageClientCode::kChunkNotFound)), Result<uint32_t>(2u)}) {
    std::array<uint8_t, 12> data;
    data.fill(0xCC);
    auto reads = makeReads(data.data(),
                           nullptr,
                           {first, makeError(StorageClientCode::kRemoteIOError, "injected"), Result<uint32_t>(4u)});
    std::vector<ssize_t> res{0};
    lib::agent::detail::finishReadResults(res, reads, true);
    EXPECT_EQ(res[0], -static_cast<ssize_t>(StorageClientCode::kRemoteIOError));
    for (auto b : data) EXPECT_EQ(b, 0xCC);
  }
}

TEST_F(TestIovTableGdr, ReadHoleZeroFillsHostButReportsHoleForDeviceBuffer) {
  for (bool device : {false, true}) {
    std::array<uint8_t, 8> data;
    data.fill(0xCC);
    auto buf = makeBuf(data.data(), data.size(), device);
    auto reads = makeReads(data.data(), buf.get(), {Result<uint32_t>(2u), Result<uint32_t>(4u)});
    std::vector<ssize_t> res{0};
    lib::agent::detail::finishReadResults(res, reads, /*allowHoles=*/true);
    if (device) {
      EXPECT_EQ(res[0], -static_cast<ssize_t>(ClientAgentCode::kHoleInIoOutcome));
      for (auto b : data) EXPECT_EQ(b, 0xCC);  // FUSE never writes device memory
    } else {
      EXPECT_EQ(res[0], 8);
      EXPECT_EQ(data[2], 0);
      EXPECT_EQ(data[3], 0);
      EXPECT_EQ(data[0], 0xCC);
    }
  }
}

}  // namespace
}  // namespace hf3fs::fuse
