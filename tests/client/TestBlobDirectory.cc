#include <algorithm>
#include <cstring>
#include <folly/lang/Bits.h>
#include <gtest/gtest.h>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "client/blobdir/BlobDirectory.h"
#include "common/utils/StatusCode.h"
#include "common/utils/Uuid.h"
#include "fbs/meta/Schema.h"
#include "tests/GtestHelpers.h"

// Pure chunk-id encoding unit tests for BlobDirectory — no storage backend. The
// blob-granular IO / protocol tests (put/get/list/delete, CAS replace, guarded delete,
// the combined commit) run on a real storage cluster in tests/blobdir, where the index
// etag actually carries the generation uuid.

namespace hf3fs::blobdir {
namespace {

using storage::ChunkId;

const meta::InodeId kDir(0x1122334455667788);

std::string_view idData(const ChunkId &id) { return id.data(); }

bool inRange(const std::pair<ChunkId, ChunkId> &range, const ChunkId &id) {
  return range.first <= id && id < range.second;
}

// Receipt range is needed only for encoding assertions, not by the client.
auto commitMarkerRange(meta::InodeId dirId) {
  auto begin = storage::ChunkId(BlobDirectory::indexRange(dirId).first.data() + std::string(1, '\0'));
  return std::pair(begin, begin.incrementedAsBigEndian());
}

/* Chunk id encoding */

TEST(TestBlobDirChunkId, IndexEncoding) {
  for (auto name : std::vector<std::string>{"a",
                                            "model.bin",
                                            "名字 with spaces\t\xff\x01",
                                            std::string(BlobDirectory::kMaxNameLength, 'x')}) {
    auto id = BlobDirectory::indexChunkId(kDir, name);
    ASSERT_OK(id);
    ASSERT_EQ(idData(*id).size(), BlobDirectory::kIndexIdOverhead + name.size());
    ASSERT_EQ(idData(*id)[0], 0x04);                   // index namespace, outside kvcache ChunkTypes
    ASSERT_EQ(idData(*id)[1], 0x01);                   // blob-dir sub-namespace
    ASSERT_EQ(uint8_t(idData(*id)[10]), name.size());  // nameLen pins the total length

    ASSERT_EQ(folly::Endian::big(folly::loadUnaligned<uint64_t>(id->data().data() + 2)), kDir.u64());
    ASSERT_EQ(std::string_view(id->data()).substr(11), name);
  }
}

TEST(TestBlobDirChunkId, DataEncoding) {
  auto uuid = Uuid::random();
  for (uint32_t index : {0u, 1u, 2u, 0x7fffu, 0xffffu}) {
    auto id = BlobDirectory::dataChunkId(kDir, uuid, index);
    ASSERT_OK(id);
    ASSERT_EQ(idData(*id).size(), BlobDirectory::kDataIdLength);  // fixed 28 bytes, no name
    ASSERT_EQ(idData(*id)[0], 0x00);                              // DataChunk (blob backend compatible)
    ASSERT_EQ(idData(*id)[1], 0x01);                              // blob-dir sub-namespace

    ASSERT_EQ(folly::Endian::big(folly::loadUnaligned<uint64_t>(id->data().data() + 2)), kDir.u64());
    ASSERT_EQ(std::string_view(id->data()).substr(10, 16), uuid.asStringView());
    ASSERT_EQ(folly::Endian::big(folly::loadUnaligned<uint16_t>(id->data().data() + 26)), index);
  }
  // the 16-bit chunk index space is a protocol bound
  ASSERT_ERROR(BlobDirectory::dataChunkId(kDir, uuid, BlobDirectory::kMaxDataChunks), StatusCode::kInvalidArg);
}

TEST(TestBlobDirChunkId, InvalidNames) {
  for (auto name : std::vector<std::string>{"",
                                            std::string(BlobDirectory::kMaxNameLength + 1, 'x'),
                                            "a/b",
                                            std::string("a\0b", 3),
                                            ".",
                                            "..",
                                            ".hf3fs_reserved",
                                            std::string(1, '\xff'),
                                            std::string(255, '\xff')}) {
    ASSERT_ERROR(BlobDirectory::indexChunkId(kDir, name), StatusCode::kInvalidArg);
    ASSERT_ERROR(BlobDirectory::indexChain(meta::Layout{}, name), StatusCode::kInvalidArg);
  }
}

TEST(TestBlobDirChunkId, CommitMarkerEncodingAndRanges) {
  const auto uuid = Uuid::random();
  const auto id = BlobDirectory::commitMarkerChunkId(kDir, uuid);
  ASSERT_EQ(id.data().size(), 27);
  ASSERT_EQ(id.data()[0], 0x04);
  ASSERT_EQ(id.data()[1], 0x01);
  ASSERT_EQ(id.data()[10], 0);  // reserved nameLen, never a legal user name
  ASSERT_EQ(folly::Endian::big(folly::loadUnaligned<uint64_t>(id.data().data() + 2)), kDir.u64());
  ASSERT_EQ(std::string_view(id.data()).substr(11), uuid.asStringView());
  ASSERT_TRUE(inRange(commitMarkerRange(kDir), id));
  ASSERT_TRUE(inRange(BlobDirectory::indexRange(kDir), id));
  ASSERT_FALSE(inRange(BlobDirectory::indexNameRange(kDir), id));
  ASSERT_FALSE(inRange(BlobDirectory::dataRange(kDir), id));
  ASSERT_FALSE(inRange(BlobDirectory::generationRange(kDir, uuid), id));
  ASSERT_FALSE(inRange(commitMarkerRange(meta::InodeId(kDir.u64() + 1)), id));
  const auto ranges = BlobDirectory::dirRanges(kDir);
  ASSERT_EQ(ranges.size(), 2);  // names and receipts share the same GC sweep
  ASSERT_TRUE(inRange(ranges[0], id));
  ASSERT_EQ(std::count_if(ranges.begin(), ranges.end(), [&](const auto &range) { return inRange(range, id); }), 1);
}

TEST(TestBlobDirChunkId, Ranges) {
  const meta::InodeId otherDir(kDir.u64() + 1);
  auto uuidA = Uuid::from(/*low=*/1, /*high=*/2);
  auto uuidB = Uuid::from(/*low=*/3, /*high=*/4);
  auto uuidMax = Uuid::max();

  auto index = *BlobDirectory::indexChunkId(kDir, "name");
  auto dataA = *BlobDirectory::dataChunkId(kDir, uuidA, 0);
  auto dataMax = *BlobDirectory::dataChunkId(kDir, uuidMax, 0xffff);

  auto indexRange = BlobDirectory::indexRange(kDir);
  auto nameRange = BlobDirectory::indexNameRange(kDir);
  auto dataRange = BlobDirectory::dataRange(kDir);
  auto genA = BlobDirectory::generationRange(kDir, uuidA);
  auto genB = BlobDirectory::generationRange(kDir, uuidB);
  auto genMax = BlobDirectory::generationRange(kDir, uuidMax);
  auto dirRanges = BlobDirectory::dirRanges(kDir);

  ASSERT_TRUE(inRange(indexRange, index));
  ASSERT_TRUE(inRange(nameRange, index));
  ASSERT_TRUE(inRange(nameRange, *BlobDirectory::indexChunkId(kDir, std::string(1, '\x01'))));
  ASSERT_TRUE(inRange(nameRange, *BlobDirectory::indexChunkId(kDir, std::string(255, 'z'))));
  ASSERT_EQ(commitMarkerRange(kDir).second, nameRange.first);
  ASSERT_EQ(nameRange.second, indexRange.second);
  ASSERT_FALSE(inRange(dataRange, index));
  ASSERT_TRUE(inRange(dataRange, dataA));
  ASSERT_FALSE(inRange(indexRange, dataA));
  ASSERT_TRUE(inRange(genA, dataA));
  ASSERT_FALSE(inRange(genB, dataA));
  ASSERT_TRUE(inRange(genMax, dataMax));  // carry propagation at the uuid upper bound
  ASSERT_TRUE(inRange(dataRange, dataMax));

  // the two dir sweep ranges cover both namespaces; other directories are outside
  ASSERT_TRUE(inRange(dirRanges[0], index));
  ASSERT_TRUE(inRange(dirRanges[1], dataA));
  ASSERT_TRUE(inRange(dirRanges[1], dataMax));
  ASSERT_FALSE(inRange(dirRanges[0], dataA));
  ASSERT_FALSE(inRange(dirRanges[1], index));
  for (const auto &range : BlobDirectory::dirRanges(otherDir)) {
    ASSERT_FALSE(inRange(range, index));
    ASSERT_FALSE(inRange(range, dataA));
  }
  ASSERT_FALSE(inRange(dirRanges[0], *BlobDirectory::indexChunkId(otherDir, "name")));
  ASSERT_FALSE(inRange(dirRanges[1], *BlobDirectory::dataChunkId(otherDir, uuidA, 0)));
}

TEST(TestBlobDirChunkId, PrefixFreeEncoding) {
  // Data ids are fixed length (trivially prefix free among themselves), and the nameLen
  // byte makes the variable-length index namespace prefix free. Stress the
  // combined id set with mutual-prefix names and carry corners: names extending each
  // other, names with all-0xFF tails of several depths (the increment carry runs deep
  // into the name but can never escape it — all-0xFF names themselves are rejected by
  // validateName, so nameLen and the header bytes before it are never rewritten),
  // max-length names, plus data ids whose uuid/index bytes hit the same corners.
  auto uuid = Uuid::from(/*low=*/0x1111, /*high=*/0x2222);
  auto uuidFF = Uuid::max();
  std::vector<std::string> names{std::string(1, '\x01'),
                                 "a",
                                 "ab",
                                 "abc",
                                 "b",
                                 std::string("a\xff"),
                                 "a" + std::string(2, '\xff'),
                                 "a" + std::string(3, '\xff'),
                                 "a" + std::string(254, '\xff'),
                                 std::string(255, 'x')};
  std::vector<ChunkId> ids;
  for (const auto &name : names) {
    ids.push_back(*BlobDirectory::indexChunkId(kDir, name));
  }
  for (uint32_t index : {0u, 1u, 0x01ffu, 0x6201u, 0xffffu}) {
    ids.push_back(*BlobDirectory::dataChunkId(kDir, uuid, index));
    ids.push_back(*BlobDirectory::dataChunkId(kDir, uuidFF, index));
  }
  for (const auto &generation : {Uuid::zero(), uuid, uuidFF}) {
    ids.push_back(BlobDirectory::commitMarkerChunkId(kDir, generation));
  }

  // (a) no valid id is a prefix of another
  for (const auto &x : ids) {
    for (const auto &y : ids) {
      if (x == y) continue;
      ASSERT_FALSE(idData(y).starts_with(idData(x))) << fmt::format("{} is a prefix of {}", x, y);
    }
  }

  // (b) [id, id+1) contains exactly id in both plain lexicographic order and a model
  // of the byte-inverted metadata encoding. The model scans stored keys in ascending
  // order from a zero-padded Seek target and filters decoded ids to [begin, end).
  // If one id is a prefix of another, the scan can skip the target or stop too early.
  auto stored = [](const ChunkId &id) {
    std::string s(id.data());
    for (auto &c : s) c = char(~uint8_t(c));
    return s;
  };
  std::vector<ChunkId> byStored = ids;
  std::sort(byStored.begin(), byStored.end(), [&](const ChunkId &l, const ChunkId &r) {
    return stored(l) < stored(r);
  });
  auto legacyPointList = [&](const ChunkId &begin, const ChunkId &end) {
    std::vector<ChunkId> out;
    auto seek = stored(end) + std::string(16, '\0');  // the legacy engine pads its Seek target
    for (const auto &id : byStored) {
      if (stored(id) < seek) continue;  // The seek can skip prefixes of end.
      if (id >= end) continue;          // plain filter (present in the legacy engine)
      if (id < begin) break;            // The scan can stop before reaching begin.
      out.push_back(id);
    }
    return out;
  };
  for (const auto &range :
       {BlobDirectory::indexRange(kDir), BlobDirectory::indexNameRange(kDir), commitMarkerRange(kDir)}) {
    std::vector<ChunkId> expected;
    for (const auto &id : byStored) {
      if (inRange(range, id)) expected.push_back(id);
    }
    ASSERT_EQ(legacyPointList(range.first, range.second), expected);
  }
  for (const auto &x : ids) {
    auto end = x.incrementedAsBigEndian();
    for (const auto &y : ids) {
      ASSERT_EQ(x <= y && y < end, x == y) << fmt::format("{} inside the point range of {}", y, x);
    }
    auto listed = legacyPointList(x, end);
    ASSERT_EQ(listed.size(), 1) << fmt::format("legacy engine point list of {}", x);
    ASSERT_EQ(listed.front(), x);
  }
}

TEST(TestBlobDirChunkId, ChainSelection) {
  const uint32_t stripe = 16;
  std::vector<uint32_t> chainIndexes;
  for (uint32_t i = 0; i < stripe; i++) {
    chainIndexes.push_back(100 + i);
  }
  auto layout = meta::Layout::newChainList(flat::ChainTableId(1), flat::ChainTableVersion(1), 512 << 10, chainIndexes);

  // deterministic, in range, and actually spreading over slots
  std::set<uint64_t> slots;
  for (int i = 0; i < 256; i++) {
    auto name = fmt::format("blob-{}", i);
    auto ref = BlobDirectory::indexChain(layout, name);
    ASSERT_OK(ref);
    ASSERT_EQ(ref->tableId(), flat::ChainTableId(1));
    ASSERT_EQ(ref->index(), BlobDirectory::indexChain(layout, name)->index());
    ASSERT_GE(ref->index(), 100);
    ASSERT_LT(ref->index(), 100 + stripe);
    slots.insert(ref->index());
  }
  ASSERT_GT(slots.size(), 1);

  // data chunk 0 is co-located with the index chunk (the atomic-commit prerequisite),
  // for any generation of the name
  auto uuid = Uuid::random();
  for (auto name : {"a", "model.bin", "blob-42"}) {
    auto chunk0 = BlobDirectory::dataChain(layout, std::nullopt, name, uuid, 0);
    ASSERT_OK(chunk0);
    ASSERT_EQ(chunk0->index(), BlobDirectory::indexChain(layout, name)->index());
    ASSERT_EQ(chunk0->index(), BlobDirectory::dataChain(layout, std::nullopt, name, Uuid::random(), 0)->index());
  }
  ASSERT_ERROR(BlobDirectory::dataChain(layout, std::nullopt, "bad/name", uuid, 0), StatusCode::kInvalidArg);

  // data chunks >= 1 walk the stripe round-robin from the uuid's low 64 bits
  for (uint32_t i = 1; i < 40; i++) {
    auto cur = BlobDirectory::dataChain(layout, std::nullopt, "n", uuid, i);
    ASSERT_OK(cur);
    auto wrapped = BlobDirectory::dataChain(layout, std::nullopt, "n", uuid, i + stripe);
    ASSERT_OK(wrapped);
    ASSERT_EQ(cur->index(), wrapped->index());
    auto next = BlobDirectory::dataChain(layout, std::nullopt, "n", uuid, i + 1);
    ASSERT_OK(next);
    ASSERT_NE(cur->index(), next->index());
  }
  ASSERT_ERROR(BlobDirectory::dataChain(layout, std::nullopt, "n", uuid, BlobDirectory::kMaxDataChunks),
               StatusCode::kInvalidArg);

  // layouts unusable for blob dirs are rejected
  auto empty = meta::Layout::newEmpty(flat::ChainTableId(1), 512 << 10, stripe);
  ASSERT_ERROR(BlobDirectory::indexChain(empty, "a"), StatusCode::kInvalidArg);
  ASSERT_ERROR(BlobDirectory::indexChain(layout, "bad/name"), StatusCode::kInvalidArg);
}

}  // namespace
}  // namespace hf3fs::blobdir
