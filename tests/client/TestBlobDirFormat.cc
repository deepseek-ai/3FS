#include <fmt/format.h>
#include <gtest/gtest.h>
#include <string>
#include <string_view>
#include <vector>

#include "client/blobdir/BlobDirectory.h"
#include "client/blobdir/Internal.h"
#include "common/serde/Serde.h"
#include "common/utils/StatusCode.h"
#include "common/utils/Uuid.h"
#include "fbs/meta/Schema.h"
#include "fbs/meta/Service.h"
#include "tests/GtestHelpers.h"

// Blob directory storage format guard.
//
// The golden tests below pin every byte and hash a released client relies on to address and
// interpret blob directory objects. If one fails, the change alters the persistent format:
//   - compatible (e.g. a new serde field appended at the end of BlobIndex / BlobDirInfo,
//     safe for older clients to skip): update the golden value, keep the version, and add a
//     decode case below proving old records and newer records both still work;
//   - incompatible (anything an older client would misread or miswrite: id layout, routing
//     hash, the meaning of an existing field, a new field it must understand, ...): bump
//     meta::BlobDirInfo::kCurrentFormatVersion (directory-wide addressing) or
//     BlobDirectory::kMaxBlobFormatVersion (one generation's record/data), keep the old format
//     readable, and roll the bump out only after every client understands it.
// Existing serde fields keep their position and wire type forever, so every client decodes a
// newer record far enough to see its version; incompatible data goes into new fields.
// Never "fix" a failure by updating the golden value alone without deciding which case applies.

namespace hf3fs::blobdir {
namespace {

using meta::BlobDirInfo;

template <class Bytes>
std::string_view view(const Bytes &bytes) {
  return std::string_view(reinterpret_cast<const char *>(bytes.data()), bytes.size());
}

template <class Bytes>
std::string hex(const Bytes &bytes) {
  std::string out;
  for (auto c : view(bytes)) out += fmt::format("{:02x}", uint8_t(c));
  return out;
}

const meta::InodeId kDir(0x1122334455667788);
const Uuid kUuid = Uuid::from(/*low=*/0x0102030405060708, /*high=*/0x1112131415161718);

/* Pinned formats */

TEST(TestBlobDirFormat, CurrentVersions) {
  ASSERT_EQ(BlobDirInfo::kCurrentFormatVersion, 0);
  ASSERT_EQ(BlobDirectory::kBlobFormatBase, 0);
  ASSERT_EQ(BlobDirectory::kBlobFormatDataLayout, 1);
  ASSERT_EQ(BlobDirectory::kBlobFormatVersionedETag, 2);
  ASSERT_EQ(BlobDirectory::kMaxBlobFormatVersion, 2);
}

TEST(TestBlobDirFormat, AdvertisesVersionedETagRead) {
  EXPECT_NE(meta::kSupportedClientFeatures & uint8_t(meta::ClientFeature::BlobDirVersionedETagRead), 0);
}

meta::Layout dataLayout() {
  return meta::Layout::newChainList(flat::ChainTableId(1), flat::ChainTableVersion(1), 1 << 20, {7, 9});
}

TEST(TestBlobDirFormat, GoldenDirInfo) {
  EXPECT_EQ(hex(serde::serializeBytes(BlobDirInfo{})), "020000");
  BlobDirInfo info;
  info.dataLayouts.push_back(dataLayout());
  EXPECT_EQ(hex(serde::serializeBytes(info)),
            "2b0001280100000001000000000010000200000009436861696e4c6973740902070000000900000000000000");
}

TEST(TestBlobDirFormat, GoldenIndexRecord) {
  EXPECT_EQ(hex(detail::encodeIndex(detail::makeIndex(0))), "0b0000000000000000000000");
  EXPECT_EQ(hex(detail::encodeIndex(detail::makeIndex(300, std::nullopt, 0x01020304050607ULL))),
            "0cac0200000706050403020100");
  EXPECT_EQ(hex(detail::encodeIndex(detail::makeIndex(uint64_t(5) << 40))), "118080808080a00100000000000000000000");
  EXPECT_EQ(
      hex(detail::encodeIndex(detail::makeIndex(300, dataLayout()))),
      "35ac020101280100000001000000000010000200000009436861696e4c69737409020700000009000000000000000000000000000000");
  EXPECT_EQ(hex(detail::generationTag(kUuid)), "08070605040302011817161514131211");
}

TEST(TestBlobDirFormat, GoldenChunkIds) {
  EXPECT_EQ(hex(BlobDirectory::indexChunkId(kDir, "model.bin")->data()), "04011122334455667788096d6f64656c2e62696e");
  EXPECT_EQ(hex(BlobDirectory::dataChunkId(kDir, kUuid, 0x1234)->data()),
            "00011122334455667788080706050403020118171615141312111234");
  EXPECT_EQ(hex(BlobDirectory::commitMarkerChunkId(kDir, kUuid).data()),
            "040111223344556677880008070605040302011817161514131211");
}

TEST(TestBlobDirFormat, GoldenChainRouting) {
  std::vector<uint32_t> chains;
  for (uint32_t i = 0; i < 16; i++) chains.push_back(100 + i);
  auto layout = meta::Layout::newChainList(flat::ChainTableId(1), flat::ChainTableVersion(1), 512 << 10, chains);

  std::vector<uint32_t> indexChains;
  for (auto name : {"a", "model.bin", "blob-42", "名字"}) {
    auto ref = BlobDirectory::indexChain(layout, name);
    ASSERT_OK(ref);
    indexChains.push_back(ref->index());
  }
  EXPECT_EQ(fmt::format("{}", fmt::join(indexChains, ",")), "104,101,105,108");

  std::vector<uint32_t> dataChains;
  for (uint32_t i : {0u, 1u, 2u, 17u, 0xffffu}) {
    auto ref = BlobDirectory::dataChain(layout, std::nullopt, "model.bin", kUuid, i);
    ASSERT_OK(ref);
    dataChains.push_back(ref->index());
  }
  EXPECT_EQ(fmt::format("{}", fmt::join(dataChains, ",")), "101,109,110,109,107");

  // a recorded data layout places every chunk, chunk 0 included, by the uuid over its stripe
  dataChains.clear();
  for (uint32_t i : {0u, 1u, 2u}) {
    auto ref = BlobDirectory::dataChain(layout, dataLayout(), "model.bin", kUuid, i);
    ASSERT_OK(ref);
    dataChains.push_back(ref->index());
  }
  EXPECT_EQ(fmt::format("{}", fmt::join(dataChains, ",")), "7,9,7");
}

/* Directory format check */

meta::Inode blobDir(std::optional<uint8_t> formatVersion) {
  meta::Directory dir;
  if (formatVersion) {
    dir.blobDir = BlobDirInfo{};
    dir.blobDir->formatVersion = *formatVersion;
  }
  return meta::Inode(kDir, meta::InodeData{dir});
}

TEST(TestBlobDirFormat, DirFormatCheck) {
  ASSERT_OK(BlobDirectory::checkDirFormat(blobDir(0)));
  ASSERT_OK(BlobDirectory::checkDirFormat(blobDir(BlobDirInfo::kCurrentFormatVersion)));
  ASSERT_ERROR(BlobDirectory::checkDirFormat(blobDir(BlobDirInfo::kCurrentFormatVersion + 1)),
               StatusCode::kNotSupported);
  ASSERT_ERROR(BlobDirectory::checkDirFormat(blobDir(255)), StatusCode::kNotSupported);
  ASSERT_ERROR(BlobDirectory::checkDirFormat(blobDir(std::nullopt)), StatusCode::kInvalidArg);
}

// A newer meta stamping a newer version survives the inode round trip, so the check sees it.
TEST(TestBlobDirFormat, DirFormatSurvivesInodeSerde) {
  auto inode = blobDir(BlobDirInfo::kCurrentFormatVersion + 1);
  meta::Inode decoded;
  ASSERT_OK(serde::deserialize(decoded, serde::serialize(inode)));
  ASSERT_TRUE(decoded.isBlobDir());
  ASSERT_EQ(decoded.asDirectory().blobDir->formatVersion, BlobDirInfo::kCurrentFormatVersion + 1);
  ASSERT_ERROR(BlobDirectory::checkDirFormat(decoded), StatusCode::kNotSupported);
}

// BlobDirInfo as released before dataLayouts existed: both directions must decode.
struct LegacyDirInfo {
  SERDE_STRUCT_FIELD(formatVersion, uint8_t(BlobDirInfo::kCurrentFormatVersion));
};

TEST(TestBlobDirFormat, LegacyDirInfoCompatible) {
  LegacyDirInfo legacy;
  BlobDirInfo decoded;
  ASSERT_OK(serde::deserialize(decoded, view(serde::serializeBytes(legacy))));
  ASSERT_EQ(decoded, BlobDirInfo{});

  BlobDirInfo current;
  current.dataLayouts.push_back(dataLayout());
  LegacyDirInfo old;
  old.formatVersion = 7;
  ASSERT_OK(serde::deserialize(old, view(serde::serializeBytes(current))));
  ASSERT_EQ(old.formatVersion, BlobDirInfo::kCurrentFormatVersion);
}

/* Index record compatibility */

// the record as released before formatVersion existed
struct LegacyIndex {
  SERDE_STRUCT_FIELD(blobLength, Varint64(0));
};

// The complete released schema immediately before mtimeUs was added.
struct IndexWithoutMtime {
  SERDE_STRUCT_FIELD(blobLength, Varint64(0));
  SERDE_STRUCT_FIELD(formatVersion, uint8_t(0));
  SERDE_STRUCT_FIELD(dataLayout, std::optional<meta::Layout>());
};

// a hypothetical newer writer: every current field, then one this client does not know
struct FutureIndex {
  SERDE_STRUCT_FIELD(blobLength, Varint64(0));
  SERDE_STRUCT_FIELD(formatVersion, uint8_t(0));
  SERDE_STRUCT_FIELD(dataLayout, std::optional<meta::Layout>());
  SERDE_STRUCT_FIELD(mtimeUs, uint64_t(0));
  SERDE_STRUCT_FIELD(extra, std::string());
};

TEST(TestBlobDirFormat, LegacyRecordDecodesAsVersionZero) {
  LegacyIndex legacy;
  legacy.blobLength = Varint64(12345);
  auto bytes = serde::serializeBytes(legacy);
  auto decoded = detail::decodeIndex(view(bytes));
  ASSERT_OK(decoded);
  ASSERT_EQ(uint64_t(decoded->blobLength), 12345);
  ASSERT_EQ(decoded->formatVersion, 0);
  ASSERT_EQ(decoded->mtimeUs, 0u);

  // and a current record stays readable by the legacy reader (it skips formatVersion)
  auto current = detail::encodeIndex(detail::makeIndex(777));
  LegacyIndex old;
  ASSERT_OK(serde::deserialize(old, view(current)));
  ASSERT_EQ(uint64_t(old.blobLength), 777);
}

TEST(TestBlobDirFormat, ReleasedReaderAndWriterInteroperateWithPersistedMtime) {
  const auto id = BlobDirectory::indexChunkId(kDir, "blob");
  ASSERT_OK(id);
  const auto replicaTime = UtcTime::fromMicroseconds(999);
  for (uint8_t format : {BlobDirectory::kBlobFormatBase,
                         BlobDirectory::kBlobFormatDataLayout,
                         BlobDirectory::kBlobFormatVersionedETag}) {
    auto index = detail::makeIndex(300, format ? std::optional(dataLayout()) : std::nullopt, 123);
    index.formatVersion = format;
    auto tag = kUuid.asString();
    if (format == BlobDirectory::kBlobFormatVersionedETag) tag.append("\0\0\0\0\0\0\0\1", 8);
    const auto bytes = detail::encodeIndex(index);
    auto attr = detail::decodeBlobAttr(view(bytes), tag, *id, replicaTime);
    ASSERT_OK(attr);
    EXPECT_TRUE(attr->hasPersistedMtime);
    EXPECT_EQ(attr->timestamp, UtcTime::fromMicroseconds(123));

    IndexWithoutMtime old;
    ASSERT_OK(serde::deserialize(old, view(bytes)));
    EXPECT_EQ(uint64_t(old.blobLength), 300u);
    EXPECT_EQ(old.formatVersion, format);
    EXPECT_EQ(old.dataLayout, index.dataLayout);

    // A released writer overwrites the complete record, dropping its unknown trailing field.
    old.blobLength = Varint64(400);
    auto rewritten = detail::decodeBlobAttr(view(serde::serializeBytes(old)), tag, *id, replicaTime);
    ASSERT_OK(rewritten);
    EXPECT_EQ(rewritten->length, 400u);
    EXPECT_EQ(rewritten->dataLayout, index.dataLayout);
    EXPECT_FALSE(rewritten->hasPersistedMtime);
    EXPECT_EQ(rewritten->timestamp, replicaTime);
  }
}

TEST(TestBlobDirFormat, CompatibleExtensionDecodes) {
  FutureIndex future;
  future.blobLength = Varint64(42);
  future.formatVersion = BlobDirectory::kMaxBlobFormatVersion;
  future.extra = std::string(100, 'x');
  auto bytes = serde::serializeBytes(future);
  auto decoded = detail::decodeIndex(view(bytes));
  ASSERT_OK(decoded);
  ASSERT_EQ(uint64_t(decoded->blobLength), 42);
}

TEST(TestBlobDirFormat, UnrepresentableMtimeIsCorruption) {
  const auto id = BlobDirectory::indexChunkId(kDir, "blob");
  ASSERT_OK(id);
  auto bytes = detail::encodeIndex(detail::makeIndex(0, std::nullopt, uint64_t{1} << 63));
  ASSERT_ERROR(detail::decodeBlobAttr(view(bytes), kUuid.asString(), *id, UtcTime{}), StatusCode::kDataCorruption);
}

TEST(TestBlobDirFormat, IncompatibleVersionRejected) {
  for (uint8_t version : {uint8_t(BlobDirectory::kMaxBlobFormatVersion + 1), uint8_t(255)}) {
    FutureIndex future;
    future.blobLength = Varint64(42);
    future.formatVersion = version;
    future.extra = "x";
    auto bytes = serde::serializeBytes(future);
    ASSERT_ERROR(detail::decodeIndex(view(bytes)), StatusCode::kNotSupported);
  }
  // corruption keeps its own code
  ASSERT_ERROR(detail::decodeIndex(std::string_view("\x05\x01", 2)), StatusCode::kDataCorruption);
}

TEST(TestBlobDirFormat, ETagMustMatchRecordFormat) {
  const auto id = BlobDirectory::indexChunkId(kDir, "model.bin");
  ASSERT_OK(id);
  const auto timestamp = UtcTime::fromSeconds(123);
  auto decode = [&](const detail::BlobIndex &record, const storage::ETag &etag) {
    return detail::decodeBlobAttr(view(detail::encodeIndex(record)), etag, *id, timestamp);
  };
  const storage::ETag legacyTag = kUuid.asString();
  const storage::ETag versionedTag = kUuid.asString() + "\xf1\x23\x45\x67\x89\xab\xcd\xef";
  const auto plain = detail::makeIndex(300);
  const auto striped = detail::makeIndex(300, dataLayout());
  auto versioned = striped;
  versioned.formatVersion = BlobDirectory::kBlobFormatVersionedETag;

  auto attr = decode(versioned, versionedTag);
  ASSERT_OK(attr);
  EXPECT_EQ(attr->putUuid, kUuid);
  EXPECT_EQ(attr->seq, 0xf123456789abcdefULL);
  EXPECT_EQ(attr->length, 300);
  EXPECT_EQ(attr->dataLayout, dataLayout());
  EXPECT_EQ(attr->timestamp, timestamp);
  auto legacy = decode(plain, legacyTag);
  ASSERT_OK(legacy);
  EXPECT_EQ(legacy->version(), BlobVersion{kUuid});

  // A newer format is rejected by its record before its etag is inspected.
  versioned.formatVersion = BlobDirectory::kMaxBlobFormatVersion + 1;
  ASSERT_ERROR(decode(versioned, {}), StatusCode::kNotSupported);
}

// A mismatched etag is corruption: DFATAL in debug builds, kDataCorruption in
// release builds. Do not match DFATAL text: CI only forwards FATAL logs to stderr.
TEST(TestBlobDirFormat, MalformedETagIsCorruption) {
  GTEST_FLAG_SET(death_test_style, "threadsafe");
  const auto id = BlobDirectory::indexChunkId(kDir, "model.bin");
  ASSERT_OK(id);
  auto decode = [&](const detail::BlobIndex &record, const storage::ETag &etag) {
    return detail::decodeBlobAttr(view(detail::encodeIndex(record)), etag, *id, UtcTime{});
  };
  const auto plain = detail::makeIndex(300);
  const auto striped = detail::makeIndex(300, dataLayout());
  auto versioned = striped;
  versioned.formatVersion = BlobDirectory::kBlobFormatVersionedETag;
  auto expectCorrupt = [&](const detail::BlobIndex &record, const storage::ETag &etag) {
    EXPECT_DEBUG_DEATH(ASSERT_ERROR(decode(record, etag), StatusCode::kDataCorruption), "");
  };

  const storage::ETag versionedTag = kUuid.asString() + std::string(7, '\0') + "\x01";
  for (const auto &record : {plain, striped}) expectCorrupt(record, versionedTag);
  expectCorrupt(versioned, kUuid.asString());
  expectCorrupt(versioned, kUuid.asString() + std::string(8, '\0'));  // sequence zero is never written
  for (size_t size : {0, 15, 17, 23, 25}) {
    SCOPED_TRACE(size);
    for (const auto &record : {plain, striped, versioned}) expectCorrupt(record, std::string(size, 'x'));
  }
}

/* Data layouts */

TEST(TestBlobDirFormat, DataLayoutRecord) {
  // without a data layout the record stays at the base version
  auto plain = detail::decodeIndex(view(detail::encodeIndex(detail::makeIndex(5))));
  ASSERT_OK(plain);
  ASSERT_EQ(plain->formatVersion, BlobDirectory::kBlobFormatBase);
  ASSERT_FALSE(plain->dataLayout.has_value());

  auto recorded = detail::decodeIndex(view(detail::encodeIndex(detail::makeIndex(5, dataLayout()))));
  ASSERT_OK(recorded);
  ASSERT_EQ(recorded->formatVersion, BlobDirectory::kBlobFormatDataLayout);
  ASSERT_EQ(recorded->dataLayout, dataLayout());

  // a data layout under the base version, or an unusable data layout, is corruption
  auto mislabeled = detail::makeIndex(5, dataLayout());
  mislabeled.formatVersion = BlobDirectory::kBlobFormatBase;
  ASSERT_ERROR(detail::decodeIndex(view(serde::serializeBytes(mislabeled))), StatusCode::kDataCorruption);
  auto empty = detail::makeIndex(5, meta::Layout());
  ASSERT_ERROR(detail::decodeIndex(view(serde::serializeBytes(empty))), StatusCode::kDataCorruption);
  auto progressive = dataLayout();
  progressive.stripeQuotaChunks = 8;
  progressive.stripeGrowthFactor = 4;
  ASSERT_ERROR(detail::decodeIndex(view(serde::serializeBytes(detail::makeIndex(5, progressive)))),
               StatusCode::kDataCorruption);
}

meta::Directory blobDirectory(std::vector<meta::Layout> dataLayouts) {
  meta::Directory dir;
  dir.layout = meta::Layout::newChainList(flat::ChainTableId(1), flat::ChainTableVersion(1), 512 << 10, {1, 2});
  dir.blobDir = BlobDirInfo{};
  dir.blobDir->dataLayouts = std::move(dataLayouts);
  return dir;
}

TEST(TestBlobDirFormat, PutDataLayout) {
  ASSERT_FALSE(BlobDirectory::putDataLayout(blobDirectory({})).has_value());
  auto dir = blobDirectory({dataLayout()});
  ASSERT_EQ(BlobDirectory::putDataLayout(dir), dataLayout());
  meta::Directory plain;
  ASSERT_FALSE(BlobDirectory::putDataLayout(plain).has_value());
}

TEST(TestBlobDirFormat, DirectoryValidatesDataLayouts) {
  ASSERT_OK(blobDirectory({dataLayout()}).valid());
  ASSERT_TRUE(blobDirectory({meta::Layout()}).valid().hasError());
  auto progressive = dataLayout();
  progressive.stripeQuotaChunks = 8;
  progressive.stripeGrowthFactor = 4;
  ASSERT_TRUE(blobDirectory({progressive}).valid().hasError());
}

// Meta refuses to hand a blob directory with data layouts to clients that would address
// its data by the index layout.
TEST(TestBlobDirFormat, DataLayoutsRequireClientFeature) {
  auto withLayouts = meta::Inode(kDir, meta::InodeData{blobDirectory({dataLayout()})});
  auto withoutLayouts = meta::Inode(kDir, meta::InodeData{blobDirectory({})});
  meta::ReqBase legacy;
  legacy.clientFeatures = meta::kSupportedClientFeatures & ~uint8_t(meta::ClientFeature::BlobDirDataLayout);
  ASSERT_ERROR(legacy.checkInodeFeatures(withLayouts), StatusCode::kNotSupported);
  ASSERT_OK(legacy.checkInodeFeatures(withoutLayouts));
  meta::ReqBase current;
  current.clientFeatures = meta::kSupportedClientFeatures;
  ASSERT_OK(current.checkInodeFeatures(withLayouts));
}

}  // namespace
}  // namespace hf3fs::blobdir
