#include <algorithm>
#include <cstring>
#include <gtest/gtest.h>
#include <vector>

#include "fuse/BlobUsrbioRecord.h"
#include "fuse/virt/BlobUsrbioNode.h"
#include "tests/GtestHelpers.h"

// The blob USRBIO wire record (lib/api/hf3fs_blob_usrbio.h) and the control file
// permissions, without FUSE requests or storage.

namespace hf3fs::fuse {
namespace {

constexpr size_t kHdr = HF3FS_BLOB_IO_HDR_SIZE;

// A record whose data area of `dataLen` bytes starts at `dataOff` (0 = right after the
// header); the record always holds the whole header.
std::vector<uint8_t> makeRecord(uint32_t op, std::string_view name, size_t dataLen, uint32_t dataOff = 0) {
  hf3fs_blob_io header{};
  header.op = op;
  header.name_len = uint32_t(name.size());
  header.data_off = dataOff;
  std::memcpy(header.name, name.data(), std::min(name.size(), sizeof(header.name)));
  std::vector<uint8_t> record(std::max<size_t>(dataOff, kHdr) + dataLen, 0);
  std::memcpy(record.data(), &header, sizeof(header));
  return record;
}

hf3fs_blob_io headerOf(const std::vector<uint8_t> &record) {
  hf3fs_blob_io header;
  std::memcpy(&header, record.data(), sizeof(header));
  return header;
}

TEST(TestBlobUsrbioRecord, ParsesReadAndPut) {
  // reads take the blob offset from the file offset
  auto record = makeRecord(HF3FS_BLOB_IO_READ, "blob", 100);
  auto parsed = parseBlobUsrbioRecord(record.data(), record.size(), 7, true);
  ASSERT_OK(parsed);
  EXPECT_EQ(parsed->op, HF3FS_BLOB_IO_READ);
  EXPECT_EQ(parsed->name, "blob");
  EXPECT_EQ(parsed->data, record.data() + kHdr);
  EXPECT_EQ(parsed->dataLen, 100);
  EXPECT_EQ(parsed->blobOff, 7);

  // an explicit, aligned data offset; the data runs to the end of the record
  record = makeRecord(HF3FS_BLOB_IO_PUT, "aligned", 4096, 4096);
  parsed = parseBlobUsrbioRecord(record.data(), record.size(), 0, false);
  ASSERT_OK(parsed);
  EXPECT_EQ(parsed->data, record.data() + 4096);
  EXPECT_EQ(parsed->dataLen, 4096);

  // empty data areas: an empty put, a zero-capacity read
  record = makeRecord(HF3FS_BLOB_IO_PUT, "empty", 0);
  parsed = parseBlobUsrbioRecord(record.data(), record.size(), 0, false);
  ASSERT_OK(parsed);
  EXPECT_EQ(parsed->dataLen, 0);
  record = makeRecord(HF3FS_BLOB_IO_READ, "empty", 0, 512);
  ASSERT_OK(parseBlobUsrbioRecord(record.data(), record.size(), 0, true));

  // a full-length name
  record = makeRecord(HF3FS_BLOB_IO_PUT_EXCL, std::string(HF3FS_BLOB_IO_NAME_MAX, 'n'), 1);
  parsed = parseBlobUsrbioRecord(record.data(), record.size(), 0, false);
  ASSERT_OK(parsed);
  EXPECT_EQ(parsed->name, std::string(HF3FS_BLOB_IO_NAME_MAX, 'n'));

  // deletes carry no data and ignore data_off
  record = makeRecord(HF3FS_BLOB_IO_DELETE, "gone", 0, 1);
  parsed = parseBlobUsrbioRecord(record.data(), record.size(), 0, false);
  ASSERT_OK(parsed);
  EXPECT_EQ(parsed->dataLen, 0);
  EXPECT_EQ(parsed->data, nullptr);

  // the header copy decides: later changes in the shared buffer do not matter
  record = makeRecord(HF3FS_BLOB_IO_PUT_EXCL, "copy", 10);
  parsed = parseBlobUsrbioRecord(record.data(), record.size(), 0, false);
  ASSERT_OK(parsed);
  std::memset(record.data(), 0xff, kHdr);
  EXPECT_EQ(parsed->op, HF3FS_BLOB_IO_PUT_EXCL);
  EXPECT_EQ(parsed->name, "copy");
  EXPECT_EQ(parsed->dataLen, 10);
}

TEST(TestBlobUsrbioRecord, RejectsInvalidRecords) {
  auto record = makeRecord(HF3FS_BLOB_IO_READ, "blob", 10);
  ASSERT_ERROR(parseBlobUsrbioRecord(record.data(), record.size(), 0, false), StatusCode::kInvalidArg);  // ring
  ASSERT_ERROR(parseBlobUsrbioRecord(record.data(), kHdr - 1, 0, true), StatusCode::kInvalidArg);        // short
  ASSERT_ERROR(parseBlobUsrbioRecord(nullptr, record.size(), 0, true), StatusCode::kInvalidArg);

  record = makeRecord(HF3FS_BLOB_IO_PUT, "blob", 10);
  ASSERT_ERROR(parseBlobUsrbioRecord(record.data(), record.size(), 0, true), StatusCode::kInvalidArg);   // ring
  ASSERT_ERROR(parseBlobUsrbioRecord(record.data(), record.size(), 1, false), StatusCode::kInvalidArg);  // offset
  record = makeRecord(HF3FS_BLOB_IO_DELETE, "blob", 0);
  ASSERT_ERROR(parseBlobUsrbioRecord(record.data(), record.size(), 1, false), StatusCode::kInvalidArg);  // offset
  record = makeRecord(9, "blob", 10);
  ASSERT_ERROR(parseBlobUsrbioRecord(record.data(), record.size(), 0, true), StatusCode::kInvalidArg);  // op

  record = makeRecord(HF3FS_BLOB_IO_READ, "", 10);
  ASSERT_ERROR(parseBlobUsrbioRecord(record.data(), record.size(), 0, true), StatusCode::kInvalidArg);
  record = makeRecord(HF3FS_BLOB_IO_READ, "blob", 10);
  auto header = headerOf(record);
  header.name_len = HF3FS_BLOB_IO_NAME_MAX + 1;
  std::memcpy(record.data(), &header, sizeof(header));
  ASSERT_ERROR(parseBlobUsrbioRecord(record.data(), record.size(), 0, true), MetaCode::kNameTooLong);
  record = makeRecord(HF3FS_BLOB_IO_READ, ".hf3fs_usrbio", 10);  // reserved names are invalid blobs
  ASSERT_ERROR(parseBlobUsrbioRecord(record.data(), record.size(), 0, true), StatusCode::kInvalidArg);
  record = makeRecord(HF3FS_BLOB_IO_READ, "a/b", 10);
  ASSERT_ERROR(parseBlobUsrbioRecord(record.data(), record.size(), 0, true), StatusCode::kInvalidArg);

  // the data area may not overlap the header, nor start past the record
  record = makeRecord(HF3FS_BLOB_IO_READ, "blob", 10 + kHdr - 8, 8);
  ASSERT_ERROR(parseBlobUsrbioRecord(record.data(), record.size(), 0, true), StatusCode::kInvalidArg);
  record = makeRecord(HF3FS_BLOB_IO_PUT, "blob", 0, 4096);
  ASSERT_ERROR(parseBlobUsrbioRecord(record.data(), 4095, 0, false), StatusCode::kInvalidArg);
}

TEST(TestBlobUsrbioRecord, LimitsBlobRangeTo4GiB) {
  // a read range must end within 4 GiB (UINT32_MAX bytes); the record length is not
  // backed by memory here, only validated
  auto record = makeRecord(HF3FS_BLOB_IO_READ, "blob", 16);
  auto parsed = parseBlobUsrbioRecord(record.data(), record.size(), UINT32_MAX - 16, true);
  ASSERT_OK(parsed);
  EXPECT_EQ(parsed->blobOff, UINT32_MAX - 16);
  ASSERT_ERROR(parseBlobUsrbioRecord(record.data(), record.size(), UINT32_MAX - 15, true), MetaCode::kFileTooLarge);
  ASSERT_ERROR(parseBlobUsrbioRecord(record.data(), record.size(), uint64_t(1) << 40, true), MetaCode::kFileTooLarge);
  ASSERT_ERROR(parseBlobUsrbioRecord(record.data(), kHdr + (uint64_t(1) << 32), 0, true), MetaCode::kFileTooLarge);

  record = makeRecord(HF3FS_BLOB_IO_PUT, "blob", 0);
  ASSERT_OK(parseBlobUsrbioRecord(record.data(), kHdr + UINT32_MAX, 0, false));
  ASSERT_ERROR(parseBlobUsrbioRecord(record.data(), kHdr + (uint64_t(1) << 32), 0, false), MetaCode::kFileTooLarge);
}

TEST(TestBlobUsrbioRecord, ReportsBlobLength) {
  auto record = makeRecord(HF3FS_BLOB_IO_READ, "blob", 10);
  setBlobUsrbioLength(record.data(), 12345);
  auto header = headerOf(record);
  EXPECT_EQ(header.blob_len, 12345);
  EXPECT_EQ(header.op, HF3FS_BLOB_IO_READ);
  EXPECT_EQ(header.name_len, 4);
  EXPECT_EQ(std::string_view(header.name, 4), "blob");
}

TEST(TestBlobUsrbioRecord, ControlFilePermissions) {
  auto perms = [](uint32_t dirPerm) {
    return BlobUsrbioNode::permissions(meta::Acl{flat::Uid{1}, flat::Gid{1}, meta::Permission{dirPerm}});
  };
  EXPECT_EQ(perms(0755), mode_t(0644));
  EXPECT_EQ(perms(0777), mode_t(0666));
  EXPECT_EQ(perms(0700), mode_t(0600));
  EXPECT_EQ(perms(0711), mode_t(0644));
  EXPECT_EQ(perms(0644), mode_t(0));     // no EXEC: the blobs are unreachable
  EXPECT_EQ(perms(0333), mode_t(0666));  // WRITE | EXEC without READ still puts and reads by name
  EXPECT_EQ(perms(0751), mode_t(0644));
}

}  // namespace
}  // namespace hf3fs::fuse
