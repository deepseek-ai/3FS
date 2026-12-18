#include "common/serde/Lazy.h"
#include "common/serde/Serde.h"
#include "common/utils/Duration.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::serde::test {
namespace {

TEST(TestSerde, Lazy) {
  struct Big {
    SERDE_STRUCT_FIELD(data, std::vector<std::string>{});
  };

  struct Data {
    SERDE_STRUCT_FIELD(big, Lazy<Big>{});
  };

  constexpr size_t n = 100000;
  Big big{std::vector<std::string>(n, "hello")};

  Data ser;
  ser.big.inner = std::move(big);
  ASSERT_TRUE(ser.big.deserialized());

  auto bytes = serialize(ser);

  Data der;
  auto start = RelativeTime::now();
  ASSERT_OK(deserialize(der, bytes));
  auto elapsed = RelativeTime::now() - start;
  XLOGF(INFO, "lazy deserialize time: {}", elapsed);

  ASSERT_FALSE(der.big.deserialized());
  ASSERT_EQ(der.big->data.size(), 0);

  auto start2 = RelativeTime::now();
  ASSERT_OK(der.big.deserialize());
  auto elapsed2 = RelativeTime::now() - start2;
  XLOGF(INFO, "real deserialize time: {}", elapsed2);
  ASSERT_EQ(der.big->data.size(), n);
}

}  // namespace
}  // namespace hf3fs::serde::test
