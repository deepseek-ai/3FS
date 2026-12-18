#include <array>

#include "tests/blob_kv_e2e/BlobKvE2EFixture.h"

namespace hf3fs::testing {

using BlobKvE2ETest = BlobKvE2EFixture;

// Delete an existing key → get returns nullopt (not found), DeleteRsp.found=true
TEST_F(BlobKvE2ETest, DeleteExistingKey) {
  std::vector<uint8_t> data(256, 0xDD);
  ASSERT_OK(put("del_existing", data));

  auto delResult = del("del_existing");
  ASSERT_OK(delResult);
  EXPECT_TRUE(delResult->found);

  auto getResult = get("del_existing");
  ASSERT_OK(getResult);
  EXPECT_FALSE(getResult->has_value()) << "key should be gone after delete";

  auto raw = readRecord(blob_kv::makeMetaChunkId(table_, "del_existing"));
  ASSERT_OK(raw);
  ASSERT_TRUE(raw->found);
  auto tombstone = blob_kv::KeyRecord::unpackFrom(
      std::string_view(reinterpret_cast<const char *>(raw->data.data()), raw->data.size()));
  ASSERT_OK(tombstone);
  EXPECT_TRUE(tombstone->tombstone);
  EXPECT_GT(tombstone->createTimestampUs, 0u);
  EXPECT_TRUE(tombstone->locations.empty());
}

// Delete a non-existent key → idempotent success with found=false
TEST_F(BlobKvE2ETest, DeleteNonExistent) {
  auto delResult = del("del_never_existed_xyz");
  ASSERT_OK(delResult);
  EXPECT_FALSE(delResult->found);

  auto second = del("del_never_existed_xyz");
  ASSERT_OK(second);
  EXPECT_FALSE(second->found);

  auto meta = getMeta("del_never_existed_xyz");
  ASSERT_OK(meta);
  EXPECT_FALSE(meta->has_value()) << "delete tombstones must be hidden from meta-only reads";
}

TEST_F(BlobKvE2ETest, DuplicateDeleteInOneBatchConverges) {
  std::vector<uint8_t> data(64, 0xD1);
  ASSERT_OK(put("duplicate-delete", data));
  std::array<blob_kv::DeleteReq, 2> reqs{{{.key = "duplicate-delete"}, {.key = "duplicate-delete"}}};
  auto results = deleteAll(reqs);
  ASSERT_EQ(results.size(), 2u);
  ASSERT_OK(results[0]);
  ASSERT_OK(results[1]);
  EXPECT_EQ(results[0]->found + results[1]->found, 1);
  auto read = get("duplicate-delete");
  ASSERT_OK(read);
  EXPECT_FALSE(read->has_value());
}

TEST_F(BlobKvE2ETest, DeleteThenRecreateCanBeOverwritten) {
  const std::string key = "delete-recreate-overwrite";
  std::vector<uint8_t> before(32, 0x41);
  std::vector<uint8_t> after(48, 0x42);
  ASSERT_OK(put(key, before));
  auto deleted = del(key);
  ASSERT_OK(deleted);
  EXPECT_TRUE(deleted->found);
  ASSERT_OK(put(key, after));
  auto read = get(key);
  ASSERT_OK(read);
  ASSERT_TRUE(read->has_value());
  EXPECT_EQ((*read)->data, after);

  ASSERT_OK(put(key, before));
  auto replaced = get(key);
  ASSERT_OK(replaced);
  ASSERT_TRUE(replaced->has_value());
  EXPECT_EQ((*replaced)->data, before);
}

TEST_F(BlobKvE2ETest, DeleteEmptyValueReportsFoundAndAllowsRecreation) {
  const std::string key = "delete-empty-recreate";
  ASSERT_OK(put(key, {}));
  auto deleted = del(key);
  ASSERT_OK(deleted);
  EXPECT_TRUE(deleted->found);

  auto missing = getMeta(key);
  ASSERT_OK(missing);
  EXPECT_FALSE(missing->has_value());
  auto second = del(key);
  ASSERT_OK(second);
  EXPECT_FALSE(second->found);

  ASSERT_OK(put(key, {}));
  auto recreated = get(key);
  ASSERT_OK(recreated);
  ASSERT_TRUE(recreated->has_value());
  EXPECT_TRUE((*recreated)->data.empty());
  EXPECT_TRUE((*recreated)->meta.locations.empty());
}

// Batch delete: put 10 keys, delete 5, verify 5 gone + 5 remain
TEST_F(BlobKvE2ETest, BatchDelete) {
  constexpr size_t kTotal = 10;
  constexpr size_t kDeleteCount = 5;
  constexpr size_t kValueSize = 200;

  // Put all 10 keys
  std::vector<blob_kv::PutReq> putReqs;
  std::vector<std::vector<uint8_t>> datas;
  for (size_t i = 0; i < kTotal; i++) {
    datas.emplace_back(kValueSize, static_cast<uint8_t>(i));
    putReqs.push_back(blob_kv::PutReq{
        .key = "batch_del_" + std::to_string(i),
        .data = datas.back().data(),
        .size = datas.back().size(),
    });
  }
  auto putResults = putAll(putReqs);
  ASSERT_EQ(putResults.size(), kTotal);
  for (size_t i = 0; i < kTotal; i++) {
    ASSERT_OK(putResults[i]);
  }

  // Delete first 5
  std::vector<blob_kv::DeleteReq> delReqs;
  for (size_t i = 0; i < kDeleteCount; i++) {
    delReqs.push_back(blob_kv::DeleteReq{.key = "batch_del_" + std::to_string(i)});
  }
  auto delResults = deleteAll(delReqs);
  ASSERT_EQ(delResults.size(), kDeleteCount);
  for (size_t i = 0; i < kDeleteCount; i++) {
    ASSERT_OK(delResults[i]);
    EXPECT_TRUE(delResults[i]->found) << "batch_del_" << i << " should have existed";
  }

  // Verify: first 5 gone, last 5 remain
  for (size_t i = 0; i < kTotal; i++) {
    auto getResult = get("batch_del_" + std::to_string(i));
    ASSERT_OK(getResult);
    if (i < kDeleteCount) {
      EXPECT_FALSE(getResult->has_value()) << "batch_del_" << i << " should be deleted";
    } else {
      ASSERT_TRUE(getResult->has_value()) << "batch_del_" << i << " should still exist";
      EXPECT_EQ((*getResult)->data, datas[i]);
    }
  }
}

}  // namespace hf3fs::testing
