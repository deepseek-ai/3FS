#include <gtest/gtest.h>
#include <vector>

#include "common/utils/SimpleRingBuffer.h"

namespace hf3fs::test {
namespace {

TEST(TestSimpleRingBuffer, PushPop) {
  SimpleRingBuffer<int> rb(4);
  ASSERT_TRUE(rb.empty());
  ASSERT_FALSE(rb.full());
  ASSERT_FALSE(rb.pop());

  for (int i = 0; i < 4; ++i) {
    ASSERT_TRUE(rb.push(i));
  }
  ASSERT_TRUE(rb.full());
  ASSERT_FALSE(rb.push(4));

  int v = -1;
  ASSERT_TRUE(rb.pop(v));
  ASSERT_EQ(v, 0);
  ASSERT_TRUE(rb.push(4));

  std::vector<int> got(rb.begin(), rb.end());
  EXPECT_EQ(got, (std::vector<int>{1, 2, 3, 4}));
}

// Regression: head_/tail_ are monotonic and end() uses the raw head_ value.
// The old operator++ wrapped pos_ % cap_, so once the cumulative push count
// reached capacity, iteration never terminated (mgmtd NodeInfoWrapper hits
// this on the 100th status change).
TEST(TestSimpleRingBuffer, IterateAfterWrapAround) {
  constexpr int kCap = 4;
  SimpleRingBuffer<int> rb(kCap);

  for (int i = 0; i < kCap; ++i) {
    ASSERT_TRUE(rb.push(i));
  }
  // head_ == cap_: the first arming point of the old bug.
  std::vector<int> got(rb.begin(), rb.end());
  EXPECT_EQ(got, (std::vector<int>{0, 1, 2, 3}));

  // Mimic NodeInfoWrapper::recordStatusChange across many wraps.
  for (int i = kCap; i < 100; ++i) {
    if (rb.full()) {
      ASSERT_TRUE(rb.pop());
    }
    ASSERT_TRUE(rb.push(i));

    std::vector<int> all(rb.begin(), rb.end());
    std::vector<int> expected;
    for (int j = i - kCap + 1; j <= i; ++j) {
      expected.push_back(j);
    }
    ASSERT_EQ(all, expected);
  }
}

TEST(TestSimpleRingBuffer, ConstIteration) {
  SimpleRingBuffer<int> rb(3);
  for (int i = 0; i < 5; ++i) {
    if (rb.full()) {
      ASSERT_TRUE(rb.pop());
    }
    ASSERT_TRUE(rb.push(i));
  }

  const auto &crb = rb;
  std::vector<int> got(crb.begin(), crb.end());
  EXPECT_EQ(got, (std::vector<int>{2, 3, 4}));
  got.assign(crb.cbegin(), crb.cend());
  EXPECT_EQ(got, (std::vector<int>{2, 3, 4}));
}

// The old postfix operator++ returned a reference to a local variable.
TEST(TestSimpleRingBuffer, PostfixIncrement) {
  SimpleRingBuffer<int> rb(2);
  ASSERT_TRUE(rb.push(10));
  ASSERT_TRUE(rb.push(20));

  auto it = rb.begin();
  auto old = it++;
  EXPECT_EQ(*old, 10);
  EXPECT_EQ(*it, 20);
  ++it;
  EXPECT_TRUE(it == rb.end());
}

}  // namespace
}  // namespace hf3fs::test
