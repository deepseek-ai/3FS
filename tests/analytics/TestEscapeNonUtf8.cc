#include <arrow/util/utf8.h>
#include <fmt/format.h>
#include <string>

#include "analytics/EscapeNonUtf8.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::analytics {
namespace {

std::string hex(const std::string &str) {
  std::string out;
  for (unsigned char c : str) out += fmt::format("{:02x} ", c);
  return out;
}

TEST(EscapeNonUtf8, ValidStringsUnchanged) {
  ASSERT_EQ(escapeNonUtf8(""), "");
  ASSERT_EQ(escapeNonUtf8("hello.txt"), "hello.txt");
  ASSERT_EQ(escapeNonUtf8("中文文件名.log"), "中文文件名.log");
  ASSERT_EQ(escapeNonUtf8("emoji-\xf0\x9f\x98\x80"), "emoji-\xf0\x9f\x98\x80");  // U+1F600
  // valid names with backslashes or \xNN-looking text stay verbatim
  ASSERT_EQ(escapeNonUtf8("back\\slash.txt"), "back\\slash.txt");
  ASSERT_EQ(escapeNonUtf8("looks\\xffescaped"), "looks\\xffescaped");
  // NUL is valid utf8, embedded NULs pass through
  ASSERT_EQ(escapeNonUtf8(std::string("nul\0inside", 10)), std::string("nul\0inside", 10));
  // boundary code points: U+007F, U+0080, U+07FF, U+0800, U+FFFF, U+10000, U+10FFFF
  const std::string boundaries = "\x7f\xc2\x80\xdf\xbf\xe0\xa0\x80\xef\xbf\xbf\xf0\x90\x80\x80\xf4\x8f\xbf\xbf";
  ASSERT_EQ(escapeNonUtf8(boundaries), boundaries);
}

TEST(EscapeNonUtf8, InvalidStringsPrefixedAndEscaped) {
  ASSERT_EQ(escapeNonUtf8("a\xffz"), "<nonutf8>a\\xffz");                                       // invalid lead
  ASSERT_EQ(escapeNonUtf8("a\x80z"), "<nonutf8>a\\x80z");                                       // dangling continuation
  ASSERT_EQ(escapeNonUtf8("gbk\xd6\xd0\xce\xc4.log"), "<nonutf8>gbk\\xd6\\xd0\\xce\\xc4.log");  // gbk 中文
  ASSERT_EQ(escapeNonUtf8("\xe4\xb8"), "<nonutf8>\\xe4\\xb8");                                  // truncated 3-byte
  ASSERT_EQ(escapeNonUtf8("a\xc3()"), "<nonutf8>a\\xc3()");  // 2-byte lead + non-continuation
  // valid sequences inside an invalid name are kept readable
  ASSERT_EQ(escapeNonUtf8("中文\xff.log"), "<nonutf8>中文\\xff.log");
  // literal backslashes are doubled inside escaped output to keep the mapping injective
  ASSERT_EQ(escapeNonUtf8("a\\x\xff"), "<nonutf8>a\\\\x\\xff");
}

TEST(EscapeNonUtf8, RejectsSequencesParquetRejects) {
  ASSERT_EQ(escapeNonUtf8("\xc0\x80"), "<nonutf8>\\xc0\\x80");                    // overlong NUL (modified utf-8)
  ASSERT_EQ(escapeNonUtf8("\xe0\x80\xaf"), "<nonutf8>\\xe0\\x80\\xaf");           // overlong '/'
  ASSERT_EQ(escapeNonUtf8("\xed\xa0\x80"), "<nonutf8>\\xed\\xa0\\x80");           // utf-16 surrogate U+D800
  ASSERT_EQ(escapeNonUtf8("\xf4\x90\x80\x80"), "<nonutf8>\\xf4\\x90\\x80\\x80");  // U+110000, beyond unicode
  ASSERT_EQ(escapeNonUtf8("\xf5\x80\x80\x80"), "<nonutf8>\\xf5\\x80\\x80\\x80");  // lead beyond unicode
}

TEST(EscapeNonUtf8, ValidStringStartingWithPrefixRewritten) {
  // a valid name that collides with the marker gets prefixed too, so decoding stays unambiguous
  ASSERT_EQ(escapeNonUtf8("<nonutf8>fake"), "<nonutf8><nonutf8>fake");
  ASSERT_EQ(unescapeNonUtf8("<nonutf8><nonutf8>fake"), "<nonutf8>fake");
  // and it never collides with the escape of an actually-invalid name
  ASSERT_NE(escapeNonUtf8("<nonutf8>fake"), escapeNonUtf8("fake"));
}

TEST(EscapeNonUtf8, RoundTrip) {
  auto roundTrip = [](const std::string &str) {
    auto escaped = escapeNonUtf8(str);
    ASSERT_TRUE(arrow::util::ValidateUTF8(escaped)) << "input: " << hex(str) << "escaped: " << hex(escaped);
    ASSERT_EQ(unescapeNonUtf8(escaped), str) << "input: " << hex(str) << "escaped: " << hex(escaped);
  };

  roundTrip("");
  roundTrip("hello.txt");
  roundTrip("back\\slash\\x41.txt");
  roundTrip("<nonutf8>fake");
  roundTrip("gbk\xd6\xd0\xce\xc4.log");
  roundTrip("a\\x\xff");

  // small exhaustive sweep: escaping is always parquet-safe and lossless
  for (int a = 0; a < 256; a += 3) {
    for (int b = 0; b < 256; b += 7) {
      roundTrip(fmt::format("x{}{}{}{}y", char(a), char(b), char(a ^ b), char(255 - a)));
    }
  }
}

}  // namespace
}  // namespace hf3fs::analytics
