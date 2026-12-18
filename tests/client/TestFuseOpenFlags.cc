#include <fcntl.h>
#include <gtest/gtest.h>

#include "fuse/FuseOpenFlags.h"

namespace hf3fs::test {

TEST(TestFuseOpenFlags, DisablesFlushForPureReadOnlyOpen) {
  EXPECT_TRUE(fuse::shouldDisableFlushOnClose(O_RDONLY));
  EXPECT_TRUE(fuse::shouldDisableFlushOnClose(O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_DIRECT));
}

TEST(TestFuseOpenFlags, KeepsFlushForMutatingOrWritableOpen) {
  EXPECT_FALSE(fuse::shouldDisableFlushOnClose(O_WRONLY));
  EXPECT_FALSE(fuse::shouldDisableFlushOnClose(O_RDWR));
  EXPECT_FALSE(fuse::shouldDisableFlushOnClose(O_RDONLY | O_CREAT));
  EXPECT_FALSE(fuse::shouldDisableFlushOnClose(O_RDONLY | O_EXCL));
  EXPECT_FALSE(fuse::shouldDisableFlushOnClose(O_RDONLY | O_TRUNC));
  EXPECT_FALSE(fuse::shouldDisableFlushOnClose(O_RDONLY | O_APPEND));
}

}  // namespace hf3fs::test
