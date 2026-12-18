#include "common/utils/CopyablePtr.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::net::test {
namespace {

TEST(TestCopyablePtr, Normal) {
  CopyablePtr<int> a;
  ASSERT_EQ(a, nullptr);
  a = std::make_unique<int>(12);
  ASSERT_NE(a, nullptr);
  ASSERT_EQ(*a, 12);

  auto b = a;
  ASSERT_NE(b, nullptr);
  ASSERT_NE(a.get(), b.get());

  auto c = std::move(b);
  ASSERT_EQ(b, nullptr);
  ASSERT_NE(c, nullptr);
  ASSERT_NE(a.get(), c.get());

  c = std::move(a);
  ASSERT_EQ(a, nullptr);
  ASSERT_NE(c, nullptr);

  auto d = std::make_unique<int>(13);
  c = std::move(d);
  ASSERT_EQ(d, nullptr);
  ASSERT_EQ(*c, 13);
}

}  // namespace
}  // namespace hf3fs::net::test
