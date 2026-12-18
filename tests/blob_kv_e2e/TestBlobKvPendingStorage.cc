#include <fmt/core.h>

#include "tests/blob_kv_e2e/BlobKvE2EFixture.h"

namespace hf3fs::testing {
using namespace hf3fs::blob_kv;

class BlobKvPendingStorageTest : public BlobKvE2EFixture {
 protected:
  // Allocations grow with chunk UUIDs, RemoveRefs with hinted keys.
  static PendingRecord pendingWithCount(PendingKind kind, uint32_t count) {
    constexpr size_t kKeyLengthBytes = 32;
    PendingRecord record;
    record.kind = kind;
    record.checkMode = kind == PendingKind::kAllocation ? PendingCheckMode::kAllKeys : PendingCheckMode::kHintKeysFirst;
    record.chunkChainTableId = kHddTableId.toUnderType();
    record.chunkChainTableVersion = 1;
    for (uint32_t i = 0; i < (kind == PendingKind::kAllocation ? count : 1); ++i) {
      record.chunkUuids.push_back(Uuid::from(i + 1, 0).asString());
    }
    if (kind == PendingKind::kRemoveRef) {
      for (uint32_t i = 0; i < count; ++i) record.keys.push_back(fmt::format("{:0{}}", i, kKeyLengthBytes));
    }
    return record;
  }

  // Smallest count whose encoding exceeds `bytes`; derived so appended tail fields do not stale the boundaries.
  static uint32_t firstCountAbove(PendingKind kind, size_t bytes) {
    uint32_t count = 1;
    while (serde::serialize(pendingWithCount(kind, count)).size() <= bytes) ++count;
    return count;
  }
};

TEST_F(BlobKvPendingStorageTest, EncodedBoundariesRoundTripOnReplicatedStorage) {
  for (const auto kind : {PendingKind::kAllocation, PendingKind::kRemoveRef}) {
    // Last inline, first external, and first record beyond key_max_meta_chunk_size.
    const auto firstExternal = firstCountAbove(kind, kInlineValueMaxSize);
    const auto firstRejected = firstCountAbove(kind, bkvConfig_.key_max_meta_chunk_size());
    for (const auto count : {firstExternal - 1, firstExternal, firstRejected}) {
      SCOPED_TRACE(fmt::format("kind={} count={}", static_cast<int>(kind), count));
      const auto bytes = serde::serialize(pendingWithCount(kind, count));
      const bool accepted = count != firstRejected;
      const auto id = makePendingChunkId(table_, Uuid::random());
      auto written = casRecord(id, bytes, {});
      if (accepted) {
        ASSERT_OK(written);
      } else {
        ASSERT_ERROR(written, StorageClientCode::kInvalidArg);
      }
      const auto read = readRecord(id);
      ASSERT_OK(read);
      EXPECT_EQ(read->found, accepted);
      if (accepted) EXPECT_EQ(read->data, std::vector<uint8_t>(bytes.begin(), bytes.end()));
    }
  }
}

}  // namespace hf3fs::testing
