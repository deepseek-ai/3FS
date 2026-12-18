#include <map>
#include <string>
#include <utility>
#include <vector>

#include "common/serde/Serde.h"
#include "common/utils/TagsMap.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::test {
namespace {

struct Foo {
  SERDE_STRUCT_FIELD(userAttrs, TagsMap{});
};

struct Bar {
  SERDE_STRUCT_FIELD(userAttrs, (std::map<std::string, std::string>{}));
};

TEST(TestSerdeTagsMap, MapApi) {
  TagsMap tags(std::vector<TagsMap::value_type>{{"k1", "v1"}, {"k2", "v2"}});
  ASSERT_EQ(tags.size(), 2u);
  ASSERT_TRUE(tags.contains("k1"));
  ASSERT_EQ(tags.at("k1"), "v1");
  ASSERT_NE(tags.find("k2"), tags.end());
  ASSERT_EQ(tags.find("missing"), tags.end());

  // Emplace on an existing key keeps the original value and does not grow.
  auto [it, inserted] = tags.emplace("k1", "other");
  ASSERT_FALSE(inserted);
  ASSERT_EQ(tags.size(), 2u);
  ASSERT_EQ(tags.at("k1"), "v1");

  // operator[] creates missing keys.
  tags["k3"] = "v3";
  ASSERT_EQ(tags.size(), 3u);
  ASSERT_EQ(tags.at("k3"), "v3");

  ASSERT_THROW(tags.at("k-missing"), std::out_of_range);

  // Equality is map-like: same keys/values regardless of insertion order.
  TagsMap shuffled(std::vector<TagsMap::value_type>{{"k3", "v3"}, {"k1", "v1"}, {"k2", "v2"}});
  ASSERT_EQ(tags, shuffled);

  // The backing vector is publicly exposed for direct linear scans.
  ASSERT_EQ(shuffled.items.size(), 3u);
  ASSERT_EQ(shuffled.items[0].first, "k3");
  ASSERT_EQ(shuffled.items[0].second, "v3");
}

TEST(TestSerdeTagsMap, BinaryFormatCompatibleWithStdMap) {
  std::vector<std::pair<std::string, std::string>> kvs = {{"author", "example"}, {"layer", "42"}, {"model", "v3"}};

  Foo foo;
  Bar bar;
  for (const auto &[k, v] : kvs) {
    foo.userAttrs.emplace(k, v);
    bar.userAttrs.emplace(k, v);
  }

  // Identical on-disk bytes for the same content (std::map iterates ascending == our insertion
  // order here), so blobs written with the old std::map field keep round-tripping.
  auto fooBytes = serde::serialize(foo);
  auto barBytes = serde::serialize(bar);
  ASSERT_EQ(fooBytes, barBytes);

  // new bytes -> old type still parses.
  Bar desBar;
  ASSERT_OK(serde::deserialize(desBar, fooBytes));
  ASSERT_EQ(desBar.userAttrs.size(), 3u);
  ASSERT_EQ(desBar.userAttrs.at("model"), "v3");

  // old bytes -> new type parses, preserving element order.
  Foo desFoo;
  ASSERT_OK(serde::deserialize(desFoo, barBytes));
  ASSERT_EQ(desFoo.userAttrs, foo.userAttrs);
  ASSERT_EQ(desFoo.userAttrs.items, foo.userAttrs.items);
  ASSERT_EQ(desFoo.userAttrs.at("layer"), "42");
}

TEST(TestSerdeTagsMap, ReadableIsMapSemantics) {
  std::vector<std::pair<std::string, std::string>> kvs = {{"a", "1"}, {"b", "2"}};

  Foo foo;
  Bar bar;
  for (const auto &[k, v] : kvs) {
    foo.userAttrs.emplace(k, v);
    bar.userAttrs.emplace(k, v);
  }

  // is_map_v semantics: readable serialization is a key->value table, same as std::map.
  auto fooTagsJson = serde::toJsonString(foo.userAttrs);
  auto barTagsJson = serde::toJsonString(bar.userAttrs);
  ASSERT_EQ(fooTagsJson, barTagsJson);

  Foo parsed;
  ASSERT_OK(serde::fromJsonString(parsed, serde::toJsonString(foo)));
  ASSERT_EQ(parsed.userAttrs, foo.userAttrs);
  ASSERT_EQ(parsed.userAttrs.at("a"), "1");
  ASSERT_EQ(parsed.userAttrs.at("b"), "2");

  // Direct parse of a tag table object into a TagsMap also works.
  TagsMap direct;
  ASSERT_OK(serde::fromJsonString(direct, fooTagsJson));
  ASSERT_EQ(direct, foo.userAttrs);
}

}  // namespace
}  // namespace hf3fs::test
