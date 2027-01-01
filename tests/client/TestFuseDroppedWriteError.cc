#include <gtest/gtest.h>

#include "fuse/FuseClients.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::test {
namespace {

std::shared_ptr<fuse::RcInode> file() {
  meta::Inode inode(meta::InodeId(100), meta::InodeData{meta::File{}});
  return std::make_shared<fuse::RcInode>(inode, 1, SteadyClock::now());
}

// What fsync and close of the open file return.
status_code_t close(fuse::FileHandle &file) {
  auto error = file.rcinode->droppedWriteError.check(file.droppedWriteErrorSeen);
  return error ? error->code() : StatusCode::kOK;
}

status_code_t fsync(fuse::FileHandle &file) {
  auto code = close(file);
  file.droppedWriteErrorSeen = file.rcinode->droppedWriteError.count();
  return code;
}

TEST(TestFuseDroppedWriteError, EveryOpenFileGetsItOnceFromFsync) {
  auto inode = file();
  fuse::FileHandle writer{inode, false}, other{inode, false};
  EXPECT_EQ(fsync(writer), StatusCode::kOK);

  inode->droppedWriteError.record(Status(StorageClientCode::kTimeout));
  EXPECT_EQ(fsync(writer), StorageClientCode::kTimeout);
  EXPECT_EQ(fsync(writer), StatusCode::kOK);
  EXPECT_EQ(close(writer), StatusCode::kOK);
  EXPECT_EQ(fsync(other), StorageClientCode::kTimeout);

  inode->droppedWriteError.record(Status(StorageClientCode::kChecksumMismatch));
  EXPECT_EQ(fsync(writer), StorageClientCode::kChecksumMismatch);
}

TEST(TestFuseDroppedWriteError, CloseInChildDoesNotHideItFromWriter) {
  auto inode = file();
  fuse::FileHandle writer{inode, false};
  inode->droppedWriteError.record(Status(StorageClientCode::kTimeout));
  // A forked child closes its fd of the same open file.
  EXPECT_EQ(close(writer), StorageClientCode::kTimeout);
  EXPECT_EQ(close(writer), StorageClientCode::kTimeout);
  EXPECT_EQ(fsync(writer), StorageClientCode::kTimeout);
  EXPECT_EQ(close(writer), StatusCode::kOK);
}

TEST(TestFuseDroppedWriteError, LaterOpenDoesNotGetIt) {
  auto inode = file();
  inode->droppedWriteError.record(Status(StorageClientCode::kTimeout));
  fuse::FileHandle later{inode, false};
  EXPECT_EQ(close(later), StatusCode::kOK);
  EXPECT_EQ(fsync(later), StatusCode::kOK);
}

TEST(TestFuseDroppedWriteError, OtherRequestsErrnoIsNotReturned) {
  auto err = [](status_code_t code) { return fuse::DroppedWriteError::toErrno(Status(code)); };
  EXPECT_EQ(err(StorageClientCode::kRequestCanceled), EIO);  // EINTR
  EXPECT_EQ(err(MetaCode::kNoPermission), EIO);              // EPERM
  EXPECT_EQ(err(StorageClientCode::kNoSpace), ENOSPC);
}

}  // namespace
}  // namespace hf3fs::test
