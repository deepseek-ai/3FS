#include <gtest/gtest.h>

#include "meta/base/Config.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::meta::server {

TEST(TestMetaLegacyFDBOptions, DeprecatedOptionsAreAcceptedAndOmitted) {
  for (bool enabled : {false, true}) {
    Config config;
    const auto input = toml::parse(fmt::format("grv_cache = {}\n[gc]\ntxn_low_priority = {}\n", enabled, enabled));
    ASSERT_OK(config.update(input, false));
    const auto dumped = config.toToml();
    EXPECT_EQ(dumped.get("grv_cache"), nullptr);
    const auto *gc = dumped.get_as<toml::table>("gc");
    ASSERT_NE(gc, nullptr);
    EXPECT_EQ(gc->get("txn_low_priority"), nullptr);
  }
}

}  // namespace hf3fs::meta::server
