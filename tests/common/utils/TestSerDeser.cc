#include <common/utils/SerDeser.h>
#include <gtest/gtest.h>
#include <limits>
#include <type_traits>

namespace hf3fs::tests {
namespace {
TEST(Serializer, testPutChar) {
  String s;
  Serializer ser(s);
  ser.putChar('a');
  ser.putChar('b');
  ser.putChar('c');
  ASSERT_EQ(s, "abc");
}

TEST(Serializer, testPutIntAsChar) {
  String s;
  Serializer ser(s);
  ser.putIntAsChar<int16_t>('a');
  ser.putIntAsChar<int32_t>('b');
  ser.putIntAsChar<int64_t>('c');
  ASSERT_EQ(s, "abc");
}

TEST(Serializer, testPutShortString) {
  String s;
  Serializer ser(s);
  ser.putShortString("abc");
  ASSERT_EQ(s.size(), 4);
  ASSERT_EQ(s[0], 3);
  ASSERT_EQ(s.substr(1), "abc");
}

TEST(Deserializer, testGetChar) {
  String s("abc");
  Deserializer des(s);
  String res;
  for (auto c = des.getChar(); c.hasValue(); c = des.getChar()) {
    res.push_back(c.value());
  }
  ASSERT_TRUE(des.reachEnd());
  ASSERT_TRUE(!des.getChar().hasValue());
  ASSERT_EQ(res, "abc");
}

TEST(Deserializer, testGetIntFromChar) {
  String s;
  Serializer ser(s);
  ser.putIntAsChar<int>(100);
  ser.putIntAsChar<int16_t>(-50);
  ser.putIntAsChar<uint32_t>(50);

  Deserializer des(s);
  auto c0 = des.getIntFromChar<int>();
  ASSERT_TRUE(c0.hasValue());
  ASSERT_EQ(c0.value(), 100);
  auto c1 = des.getIntFromChar<int16_t>();
  ASSERT_TRUE(c1.hasValue());
  ASSERT_EQ(c1.value(), -50);
  auto c2 = des.getIntFromChar<uint32_t>();
  ASSERT_TRUE(c2.hasValue());
  ASSERT_EQ(c2.value(), 50);

  ASSERT_TRUE(des.reachEnd());
  ASSERT_TRUE(!des.getIntFromChar<int8_t>().hasValue());
}

TEST(Deserializer, testGetShortString) {
  String s;
  Serializer ser(s);
  ser.putShortString("abc");

  Deserializer des(s);
  ASSERT_EQ(des.getShortString().value(), "abc");
  ASSERT_TRUE(des.reachEnd());

  ASSERT_TRUE(!des.getShortString().hasValue());
}

TEST(Deserializer, testGet) {
  struct T {
    int x;
    char y;
  };
  T t = {1, 2};
  String s;
  Serializer ser(s);
  ser.put(t);

  Deserializer des(s);
  auto res = des.get<T>();
  ASSERT_TRUE(res.hasValue());
  ASSERT_TRUE(des.reachEnd());
  ASSERT_EQ(res.value().x, 1);
  ASSERT_EQ(res.value().y, 2);

  ASSERT_TRUE(!des.get<T>().hasValue());
}

TEST(Deserializer, testGetRaw) {
  String s = "abcdefg";
  Deserializer des(s);
  auto res = des.getRaw(1);
  ASSERT_TRUE(res.hasValue());
  ASSERT_EQ(res.value(), "a");

  res = des.getRaw(2);
  ASSERT_TRUE(res.hasValue());
  ASSERT_EQ(res.value(), "bc");

  res = des.getRaw(5);
  ASSERT_TRUE(!res.hasValue());

  res = des.getRaw(1);
  ASSERT_TRUE(res.hasValue());
  ASSERT_EQ(res.value(), "d");

  res = des.getRawUntilEnd();
  ASSERT_TRUE(res.hasValue());
  ASSERT_EQ(res.value(), "efg");

  res = des.getRawUntilEnd();
  ASSERT_TRUE(res.hasValue());
  ASSERT_EQ(res.value(), "");

  ASSERT_TRUE(des.reachEnd());
  ASSERT_TRUE(!des.getRaw(1).hasValue());
}

TEST(Deserializer, testGetRawLengthOverflow) {
  String s(16, 'x');
  Deserializer des(s, 8);
  const auto wrapLen = std::numeric_limits<size_t>::max() - 7;
  auto res = des.getRaw(wrapLen);
  ASSERT_TRUE(res.hasError());
  ASSERT_EQ(res.error().code(), StatusCode::kDataCorruption);

  Deserializer pastEnd(s, 32);
  auto res2 = pastEnd.getRaw(1);
  ASSERT_TRUE(res2.hasError());
  ASSERT_EQ(res2.error().code(), StatusCode::kDataCorruption);

  Deserializer empty{std::string_view{}};
  auto res3 = empty.getRaw(0);
  ASSERT_TRUE(res3.hasValue());
  ASSERT_TRUE(res3.value().empty());
}

TEST(Deserializer, testGetIntFromCharOutOfRange) {
  String s;
  s.push_back(static_cast<char>(-128));

  Deserializer desSigned(s);
  auto ok = desSigned.getIntFromChar<int16_t>();
  ASSERT_TRUE(ok.hasValue());
  ASSERT_EQ(ok.value(), -128);

  if constexpr (std::is_signed_v<char>) {
    Deserializer desUnsigned(s);
    auto err = desUnsigned.getIntFromChar<size_t>();
    ASSERT_TRUE(err.hasError());
    ASSERT_EQ(err.error().code(), StatusCode::kDataCorruption);
  }
}

TEST(Deserializer, testGetShortStringNegativeLength) {
  String s(127, 'a');
  s.push_back(static_cast<char>(0x80));
  s.push_back('z');

  Deserializer des(s, 127);
  auto res = des.getShortString();
  ASSERT_TRUE(res.hasError());
  ASSERT_EQ(res.error().code(), StatusCode::kDataCorruption);
}

}  // namespace
}  // namespace hf3fs::tests
