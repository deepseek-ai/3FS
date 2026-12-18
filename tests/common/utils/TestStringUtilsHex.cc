#include <boost/algorithm/hex.hpp>
#include <random>
#include <string>
#include <vector>

#include "common/utils/StringUtils.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::test {
namespace {

TEST(TestHex, Bytes) {
  std::mt19937_64 rng(1);
  for (size_t len : {0, 1, 2, 16, 33}) {
    std::string bytes(len, '\0');
    for (auto &c : bytes) c = char(rng());
    // same output as the boost::algorithm::hex encoder it replaced
    std::string expected;
    boost::algorithm::hex(bytes.begin(), bytes.end(), std::back_inserter(expected));
    ASSERT_EQ(toHexString(bytes), expected);
    ASSERT_EQ(toHexString(std::string_view(bytes)), expected);
    ASSERT_EQ(toHexString(std::vector<uint8_t>(bytes.begin(), bytes.end())), expected);
    ASSERT_EQ(fromHexString(expected), bytes);
  }
  ASSERT_EQ(toHexString(std::string("\x00\xab\x7f", 3)), "00AB7F");
  ASSERT_EQ(toHexString(std::string("\x00\xab\x7f", 3), HexCase::kLower), "00ab7f");

  std::string out = "x=";
  appendHexString(out, std::string_view("\x01\xfe", 2));
  ASSERT_EQ(out, "x=01FE");
}

TEST(TestHex, Integers) {
  ASSERT_EQ(toHexString(uint64_t{0}), "0000000000000000");
  ASSERT_EQ(toHexString(uint64_t{0x346}), "0000000000000346");
  ASSERT_EQ(toHexString(~uint64_t{0}), "FFFFFFFFFFFFFFFF");
  ASSERT_EQ(toHexString(uint64_t{0xabcdef}, HexCase::kLower), "0000000000abcdef");
  ASSERT_EQ(toHexString(uint32_t{0xbeef}), "0000BEEF");
  ASSERT_EQ(toHexString(uint16_t{0xbeef}), "BEEF");
  ASSERT_EQ(toHexString(uint8_t{0x5}), "05");

  std::mt19937_64 rng(2);
  for (int i = 0; i < 100; i++) {
    auto value = rng();
    ASSERT_EQ(toHexString(value), fmt::format("{:016X}", value));
    ASSERT_EQ(toHexString(value, HexCase::kLower), fmt::format("{:016x}", value));
  }
}

}  // namespace
}  // namespace hf3fs::test
