#include <fcntl.h>
#include <gtest/gtest.h>

#include "fuse/UserOpens.h"

namespace hf3fs::test {
namespace {
using fuse::UserOpens;
using meta::Uid;

TEST(TestUserOpens, AllowsTheAccessAUserHoldsOpen) {
  UserOpens opens;
  EXPECT_FALSE(opens.allows(Uid(1), true));
  EXPECT_FALSE(opens.allows(Uid(1), false));

  auto reader = opens.open(Uid(1), O_RDONLY | O_CLOEXEC);
  EXPECT_TRUE(opens.allows(Uid(1), true));
  EXPECT_FALSE(opens.allows(Uid(1), false));
  EXPECT_FALSE(opens.allows(Uid(2), true));

  auto writer = opens.open(Uid(2), O_WRONLY | O_APPEND);
  EXPECT_TRUE(opens.allows(Uid(2), false));
  EXPECT_FALSE(opens.allows(Uid(2), true));
  EXPECT_FALSE(opens.allows(Uid(1), false));

  // An open that neither reads nor writes allows nothing.
  auto neither = opens.open(Uid(3), O_ACCMODE);
  EXPECT_FALSE(opens.allows(Uid(3), true));
  EXPECT_FALSE(opens.allows(Uid(3), false));
}

TEST(TestUserOpens, AllowsUntilTheLastOpenIsReleased) {
  UserOpens opens;
  auto reader = opens.open(Uid(1), O_RDONLY);
  auto first = opens.open(Uid(1), O_RDWR);
  auto second = opens.open(Uid(1), O_RDWR);
  auto other = opens.open(Uid(2), O_RDWR);

  first.reset();
  EXPECT_TRUE(opens.allows(Uid(1), false));
  second.reset();
  EXPECT_FALSE(opens.allows(Uid(1), false));
  EXPECT_TRUE(opens.allows(Uid(1), true));
  reader.reset();
  EXPECT_FALSE(opens.allows(Uid(1), true));

  EXPECT_TRUE(opens.allows(Uid(2), true));
  EXPECT_TRUE(opens.allows(Uid(2), false));
  other.reset();
  EXPECT_FALSE(opens.allows(Uid(2), true));
}
}  // namespace
}  // namespace hf3fs::test
