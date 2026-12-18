#include <csignal>
#include <gtest/gtest.h>
#include <type_traits>

#include "common/monitor/Sample.h"

namespace hf3fs::monitor::test {
namespace {

template <typename Key>
concept CanAddTag = requires(TagSet &tags, Key key) { tags.addTag(key, "value"); };
template <typename Key>
concept CanExtendTags = requires(TagSet &tags, Key key) { tags.newTagSet(key, "value"); };
template <typename Key>
concept CanCreateTags = requires(Key key) { TagSet::create(key, "value"); };
template <typename Key>
concept CanIndexTags = requires(TagSet &tags, Key key) { tags[key]; };

template <typename Key>
constexpr bool anyStringEntryPoint = CanAddTag<Key> || CanExtendTags<Key> || CanCreateTags<Key> || CanIndexTags<Key>;

static_assert(CanAddTag<TagKey> && CanExtendTags<TagKey> && CanCreateTags<TagKey> && CanIndexTags<TagKey>);
static_assert(!anyStringEntryPoint<const char *>);
static_assert(!anyStringEntryPoint<std::string>);
static_assert(!anyStringEntryPoint<std::string_view>);
static_assert(!std::is_constructible_v<TagSet, std::initializer_list<std::pair<std::string, std::string>>>);
static_assert(std::is_const_v<std::remove_reference_t<decltype(*std::declval<TagSet &>().begin())>>);

static_assert(std::is_same_v<decltype(tagName(TagKey::kHost)), std::string_view>);
static_assert(tagName(TagKey::kHost) == "host");
static_assert(tagName(TagKey::kStatusCode) == "statusCode");

TEST(TestMetricTags, InvalidEnumValue) {
  auto invalid = static_cast<TagKey>(-1);
  if constexpr (folly::kIsDebug) {
    // CI routes DFATAL messages to per-suite log files, not stderr.
    EXPECT_EXIT((void)tagName(invalid), ::testing::KilledBySignal(SIGABRT), "");
  } else {
    EXPECT_TRUE(tagName(invalid).empty());
  }
}

TEST(TestMetricTags, InvalidEnumCannotEnterTagSet) {
  auto invalid = static_cast<TagKey>(-1);
  auto construct = [invalid] { return TagSet{{invalid, "value"}}; };
  auto tags = TagSet::create(TagKey::kUid, "42");
  if constexpr (folly::kIsDebug) {
    EXPECT_EXIT((void)construct(), ::testing::KilledBySignal(SIGABRT), "");
    EXPECT_EXIT(tags.addTag(invalid, "value"), ::testing::KilledBySignal(SIGABRT), "");
    EXPECT_EXIT((void)TagSet::create(invalid, "value"), ::testing::KilledBySignal(SIGABRT), "");
    EXPECT_EXIT((void)tags.newTagSet(invalid, "value"), ::testing::KilledBySignal(SIGABRT), "");
    EXPECT_EXIT(tags[invalid] = "value", ::testing::KilledBySignal(SIGABRT), "");
  } else {
    EXPECT_THROW((void)construct(), std::invalid_argument);
    EXPECT_THROW(tags.addTag(invalid, "value"), std::invalid_argument);
    EXPECT_THROW((void)TagSet::create(invalid, "value"), std::invalid_argument);
    EXPECT_THROW((void)tags.newTagSet(invalid, "value"), std::invalid_argument);
    EXPECT_THROW(tags[invalid] = "value", std::invalid_argument);
  }
  EXPECT_EQ(tags, TagSet::create(TagKey::kUid, "42"));
}

// The old wire representation, intentionally independent of the enum API.
struct LegacyTagSet {
  SERDE_CLASS_FIELD(tag_set, TagSet::Map{});
};

TEST(TestMetricTags, NamesAndConstruction) {
  TagSet tags{{TagKey::kHost, "h"},
              {TagKey::kPod, "p"},
              {TagKey::kInstance, "read"},
              {TagKey::kTag, "data"},
              {TagKey::kThread, "worker"},
              {TagKey::kUid, "42"},
              {TagKey::kStatusCode, "OK"},
              {TagKey::kMountName, "/mnt"},
              {TagKey::kIo, "read"}};
  const std::map<std::string, std::string> expected = {{"host", "h"},
                                                       {"pod", "p"},
                                                       {"instance", "read"},
                                                       {"tag", "data"},
                                                       {"thread", "worker"},
                                                       {"uid", "42"},
                                                       {"statusCode", "OK"},
                                                       {"mount_name", "/mnt"},
                                                       {"io", "read"}};
  EXPECT_EQ(tags.asMap(), expected);
}

TEST(TestMetricTags, MergeAndHashInvalidation) {
  auto tags = instanceTagSet("read");
  auto original = tags;
  (void)tags.hash();
  tags.merge({{TagKey::kInstance, "write"}, {TagKey::kTag, "data"}});
  TagSet expected{{TagKey::kInstance, "read"}, {TagKey::kTag, "data"}};
  EXPECT_EQ(tags, expected);
  EXPECT_EQ(tags.hash(), expected.hash());
  EXPECT_EQ(original, instanceTagSet("read"));
  tags[TagKey::kTag] = "meta";
  expected = {{TagKey::kInstance, "read"}, {TagKey::kTag, "meta"}};
  EXPECT_EQ(tags.hash(), expected.hash());
  tags.merge(tags);
  EXPECT_EQ(tags, expected);
}

TEST(TestMetricTags, WireFormatUnchanged) {
  auto tags = instanceTagSet("read", "data").newTagSet(TagKey::kUid, "42");
  LegacyTagSet legacy;
  legacy.tag_set() = {{"instance", "read"}, {"tag", "data"}, {"uid", "42"}};
  EXPECT_EQ(serde::serialize(tags), serde::serialize(legacy));
  EXPECT_EQ(serde::toJsonString(tags), serde::toJsonString(legacy));
  TagSet decoded;
  ASSERT_TRUE(serde::deserialize(decoded, serde::serialize(legacy)));
  EXPECT_EQ(decoded, tags);
  LegacyTagSet oldReader;
  ASSERT_TRUE(serde::deserialize(oldReader, serde::serialize(tags)));
  EXPECT_EQ(oldReader.tag_set(), legacy.tag_set());
}

}  // namespace
}  // namespace hf3fs::monitor::test
