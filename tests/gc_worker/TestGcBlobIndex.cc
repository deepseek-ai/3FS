#include <gtest/gtest.h>
#include <string>
#include <vector>

#include "gc_worker/service/GcBlobIndex.h"

namespace hf3fs::gc_worker::server {
namespace {

BlobEntry makeEntry(std::string table, std::string key) {
  BlobEntry entry;
  entry.table = "shared_virtual_table";
  entry.physicalTable = std::move(table);
  entry.blobKey = kvcache::KvBlobKey(std::move(key), "root", 0);
  return entry;
}

TEST(GcBlobIndex, DistinguishesPhysicalTablesAndBinaryKeys) {
  const std::string binaryKey("key\0tail\xff", 9);
  auto first = makeEntry("physical_a", binaryKey);
  auto second = makeEntry("physical_b", binaryKey);
  auto prefix = makeEntry("physical_a", "key");
  auto extended = makeEntry("physical_a", binaryKey + "more");
  auto changed = makeEntry("physical_a", std::string("key\0TAIL\xff", 9));

  GcBlobIndex index(5);
  for (auto entry : {&first, &second, &prefix, &extended, &changed}) {
    index.insert(entry);
  }

  EXPECT_EQ(index.size(), 5u);
  EXPECT_EQ(index.find({"physical_a", binaryKey}), &first);
  EXPECT_EQ(index.find({"physical_b", binaryKey}), &second);
  EXPECT_EQ(index.find({"physical_a", "key"}), &prefix);
  EXPECT_EQ(index.find({"physical_a", binaryKey + "more"}), &extended);
  EXPECT_EQ(index.find({"physical_a", std::string("key\0TAIL\xff", 9)}), &changed);
  EXPECT_EQ(index.find({"physical_c", binaryKey}), nullptr);
  EXPECT_EQ(index.find({"shared_virtual_table", binaryKey}), nullptr);
  EXPECT_EQ(index.find({"physical_a", std::string("key\0tail\xfe", 9)}), nullptr);
}

TEST(GcBlobIndex, ComparesTableAndKeySeparately) {
  auto first = makeEntry("ab", "c");
  auto second = makeEntry("a", "bc");
  auto empty = makeEntry("", "");

  GcBlobIndex index(3);
  index.insert(&first);
  index.insert(&second);
  index.insert(&empty);

  EXPECT_EQ(index.size(), 3u);
  EXPECT_EQ(index.find({"ab", "c"}), &first);
  EXPECT_EQ(index.find({"a", "bc"}), &second);
  EXPECT_EQ(index.find({"", ""}), &empty);
  EXPECT_EQ(index.find({"abc", ""}), nullptr);
}

TEST(GcBlobIndex, DuplicatePhysicalKeysKeepLastEntry) {
  auto first = makeEntry("physical", "key");
  auto second = makeEntry("physical", "key");
  second.table = "another_virtual_table";

  GcBlobIndex index(2);
  index.insert(&first);
  index.insert(&first);
  EXPECT_EQ(index.size(), 1u);
  EXPECT_EQ(index.find({"physical", "key"}), &first);

  index.insert(&second);
  EXPECT_EQ(index.size(), 1u);
  EXPECT_EQ(index.find({"physical", "key"}), &second);

  auto entry = index.find({"physical", "key"});
  ASSERT_NE(entry, nullptr);
  entry->accessCount = 42;
  EXPECT_EQ(second.accessCount, 42u);
}

TEST(GcBlobIndex, GrowthPreservesLookupAndEntryAddresses) {
  constexpr size_t count = 10000;
  std::vector<BlobEntry> entries;
  entries.reserve(count);
  GcBlobIndex index(0);

  for (size_t i = 0; i < count; ++i) {
    entries.push_back(makeEntry("physical", std::to_string(i)));
    index.insert(&entries.back());
  }

  EXPECT_EQ(index.size(), count);
  for (size_t i = 0; i < count; ++i) {
    EXPECT_EQ(index.find({"physical", std::to_string(i)}), &entries[i]);
  }
  EXPECT_EQ(index.find({"physical", std::to_string(count)}), nullptr);
}

}  // namespace
}  // namespace hf3fs::gc_worker::server
