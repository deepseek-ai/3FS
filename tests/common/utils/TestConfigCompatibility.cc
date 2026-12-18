#include <folly/ScopeGuard.h>
#include <gtest/gtest.h>

#include "common/app/Utils.h"
#include "common/utils/ConfigBase.h"

namespace hf3fs::test {
namespace {
using namespace std::literals;

class CompatibilityConfig : public ConfigBase<CompatibilityConfig> {
  CONFIG_HOT_UPDATED_ITEM(timeout, 100, [](int v) { return v > 0; });
  CONFIG_ITEM(fixed, 1);
  CONFIG_DEPRECATED(removed, old_object, old_array);
  CONFIG_SECT(nested, {
    CONFIG_HOT_UPDATED_ITEM(value, 1);
    CONFIG_DEPRECATED(removed);
  });
};

TEST(TestConfigCompatibility, DeprecatedWholeNodes) {
  CompatibilityConfig cfg;
  for (auto value : {"1", "'anything'", "false", "[1, 'mixed', {}]", "{nested = {whatever = [1, 2]}}"}) {
    ASSERT_TRUE(cfg.update(toml::parse(fmt::format("removed = {}", value)), true));
  }
  ASSERT_TRUE(cfg.update(R"(
    [old_object.deep.nested]
    arbitrary = [1, 2]
    [[old_array]]
    anything = true
    [[old_array]]
    anything = {nested = 'ignored'}
    [nested]
    removed = [{deep = [1, 2]}]
    value = 9
  )"sv,
                         false));
  EXPECT_EQ(cfg.nested().value(), 9);
  auto dump = cfg.toString();
  EXPECT_EQ(dump.find("removed"), std::string::npos);
  EXPECT_EQ(dump.find("old_object"), std::string::npos);
  EXPECT_EQ(dump.find("old_array"), std::string::npos);
  EXPECT_FALSE(cfg.find("removed"));
  EXPECT_FALSE(cfg.update("[nested]\nunknown = 1"sv, true));
  EXPECT_FALSE(cfg.update("timeout = -1"sv, true));
  EXPECT_FALSE(cfg.update("fixed = 2"sv, true));
  ASSERT_TRUE(cfg.atomicallyUpdate("removed = 1\ntimeout = 20"sv, true));
  EXPECT_EQ(cfg.timeout(), 20);
  auto copy = cfg.clone();
  ASSERT_TRUE(copy.update("removed = 5"sv, true));
  config::IConfig::ItemDiff diffs[4];
  EXPECT_EQ(cfg.diffWith(copy, std::span(diffs)), 0);
  CompatibilityConfig restored;
  ASSERT_TRUE(restored.update(std::string_view(cfg.toString()), false));
  EXPECT_EQ(restored, cfg);
}

TEST(TestConfigCompatibility, OverrideCompatibility) {
  CompatibilityConfig cfg;
  ASSERT_TRUE(cfg.update(std::vector<config::KeyValue>{{"old_object.deep.key", "not even TOML"},
                                                       {"nested.removed", "anything"},
                                                       {"timeout", "20"}},
                         true));
  EXPECT_EQ(cfg.timeout(), 20);
  EXPECT_FALSE(cfg.update(std::vector<config::KeyValue>{{"unknown", "1"}}, true));
  std::vector<std::string> args{"test",
                                "--config.timeout=12",
                                "--config.old_object.deep=not TOML",
                                "--config.nested.removed=ignored"};
  std::vector<char *> argv;
  for (auto &arg : args) argv.push_back(arg.data());
  argv.push_back(nullptr);
  int argc = args.size();
  auto *data = argv.data();
  ASSERT_TRUE(cfg.init(&argc, &data, false));
  EXPECT_EQ(cfg.timeout(), 12);
  EXPECT_EQ(argc, 1);
}

TEST(TestConfigCompatibility, EnvironmentCompatibility) {
  auto previous = std::getenv("HF_3FS_CONF_OVERRIDES");
  std::optional<std::string> saved = previous ? std::optional<std::string>(previous) : std::nullopt;
  SCOPE_EXIT {
    if (saved)
      ::setenv("HF_3FS_CONF_OVERRIDES", saved->c_str(), 1);
    else
      ::unsetenv("HF_3FS_CONF_OVERRIDES");
  };
  ::setenv("HF_3FS_CONF_OVERRIDES", "timeout:25,nested.value:8,old_object.deep.key:ignored,nested.removed:ignored", 1);
  CompatibilityConfig cfg;
  ASSERT_TRUE(app_detail::applyEnvConfigOverrides(cfg, true));
  EXPECT_EQ(cfg.timeout(), 25);
  EXPECT_EQ(cfg.nested().value(), 8);
}

class ArrayConfig : public ConfigBase<ArrayConfig> {
  CONFIG_OBJ_ARRAY(objects, CompatibilityConfig, 3);
  CONFIG_ITEM(values, std::vector<CompatibilityConfig>{});
};

TEST(TestConfigCompatibility, ConfigArrays) {
  ArrayConfig cfg;
  ASSERT_TRUE(cfg.update(R"(
    [[objects]]
    timeout = 42
    removed = {arbitrary = [1, 2]}
    [[values]]
    timeout = 43
    old_array = [1, 2]
  )"sv,
                         false));
  EXPECT_EQ(cfg.objects(0).timeout(), 42);
  EXPECT_EQ(cfg.values()[0].timeout(), 43);
  auto dump = cfg.toString();
  EXPECT_EQ(dump.find("removed"), std::string::npos);
  EXPECT_EQ(dump.find("old_array"), std::string::npos);
  ArrayConfig restored;
  ASSERT_TRUE(restored.update(std::string_view(dump), false));
  EXPECT_EQ(restored.objects(0).timeout(), 42);
  EXPECT_EQ(restored.values()[0].timeout(), 43);
}

class ConflictingArrayConfig : public ConfigBase<ConflictingArrayConfig> {
  CONFIG_OBJ_ARRAY(objects, CompatibilityConfig, 2);
  CONFIG_DEPRECATED(objects);
};

TEST(TestConfigCompatibility, RejectConflictingNames) {
  class Item : public ConfigBase<Item> {
    CONFIG_ITEM(value, 1);
    CONFIG_DEPRECATED(value);
  } item;
  EXPECT_FALSE(item.validate());
  EXPECT_FALSE(item.update("value = 2"sv, false));
  class Section : public ConfigBase<Section> {
    CONFIG_SECT(nested, {});
    CONFIG_DEPRECATED(nested);
  } section;
  EXPECT_FALSE(section.validate());
  ConflictingArrayConfig array;
  EXPECT_FALSE(array.validate());
}

}  // namespace
}  // namespace hf3fs::test
