#include <algorithm>
#include <gtest/gtest.h>
#include <limits>

#include "fuse/MetaJsonIoctl.h"
#include "lib/api/fuse.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::fuse {
namespace {
constexpr size_t maxCapacity = lib::fuse::kMetaJsonIoctlMaxCapacity;

TEST(TestMetaJsonIoctl, DynamicCapacityEncodingNeverWrapsIntoSubmission) {
  EXPECT_EQ(maxCapacity, 16383);
  EXPECT_EQ(_IOC_SIZE(lib::fuse::HF3FS_IOC_META_JSON), 0);
  for (size_t capacity : {size_t(0), size_t(2), size_t(64), size_t(16001), maxCapacity}) {
    auto command = lib::fuse::hf3fsIocMetaJsonCmd(capacity);
    EXPECT_TRUE(lib::fuse::isHf3fsIocMetaJson(command));
    EXPECT_EQ(_IOC_SIZE(command), capacity);
    EXPECT_EQ(_IOC_DIR(command), _IOC_READ | _IOC_WRITE);
    EXPECT_EQ(_IOC_NR(command), 18);
    EXPECT_EQ(_IOC_TYPE(command), 'h');
  }
  for (size_t capacity : {maxCapacity + 1, size_t(16 * 1024 * 1024), std::numeric_limits<size_t>::max()}) {
    auto command = lib::fuse::hf3fsIocMetaJsonCmd(capacity);
    EXPECT_FALSE(lib::fuse::isHf3fsIocMetaJson(command));
    EXPECT_NE(command, lib::fuse::HF3FS_IOC_META_JSON);
  }
}

TEST(TestMetaJsonIoctl, NulFramingUsesEachCallersCapacity) {
  for (size_t capacity : {size_t(2), size_t(64), size_t(1024), maxCapacity}) {
    std::vector<char> input(capacity, 'z');
    std::string request = capacity == 2 ? "x" : R"({"op":"capabilities"})";
    std::copy(request.begin(), request.end(), input.begin());
    input[request.size()] = '\0';
    auto decoded = MetaJsonIoctl::request(input, capacity);
    ASSERT_OK(decoded);
    EXPECT_EQ(*decoded, request);
  }
}

TEST(TestMetaJsonIoctl, RejectsMissingTerminatorEmptyInputAndInvalidCapacity) {
  std::vector<char> input(64, 'x');
  ASSERT_ERROR(MetaJsonIoctl::request(input, input.size()), StatusCode::kInvalidArg);
  input[0] = '\0';
  ASSERT_ERROR(MetaJsonIoctl::request(input, input.size()), StatusCode::kInvalidArg);
  input[0] = 'x';
  input[1] = '\0';
  ASSERT_ERROR(MetaJsonIoctl::request(input, input.size() - 1), StatusCode::kInvalidArg);
  ASSERT_ERROR(MetaJsonIoctl::request(input, input.size() + 1), StatusCode::kInvalidArg);
  for (size_t capacity : {size_t(0), size_t(1), maxCapacity + 1}) {
    input.resize(capacity);
    ASSERT_ERROR(MetaJsonIoctl::request(input, capacity), StatusCode::kInvalidArg);
    ASSERT_ERROR(MetaJsonIoctl::response("x", capacity), StatusCode::kInvalidArg);
  }
}

TEST(TestMetaJsonIoctl, CapacityIncludesTheNulTerminator) {
  for (size_t capacity : {size_t(2), size_t(64), maxCapacity}) {
    std::string payload(capacity - 1, 'x');
    auto encoded = MetaJsonIoctl::response(payload, capacity);
    ASSERT_OK(encoded);
    EXPECT_EQ(encoded->size(), capacity);
    EXPECT_EQ(encoded->back(), '\0');
    auto decoded = MetaJsonIoctl::request(*encoded, capacity);
    ASSERT_OK(decoded);
    EXPECT_EQ(*decoded, payload);
    ASSERT_ERROR(MetaJsonIoctl::response(payload + 'x', capacity), MetaCode::kFileTooLarge);
  }
}

TEST(TestMetaJsonIoctl, ReplyClearsUnusedBytesWithinCallerBuffer) {
  const std::string payload = R"({"bound_inode":"0x000000000000002a"})";
  auto output = MetaJsonIoctl::response(payload, 512);
  ASSERT_OK(output);
  EXPECT_EQ(output->size(), 512);
  EXPECT_EQ(std::string_view(output->data(), payload.size()), payload);
  EXPECT_TRUE(std::all_of(output->begin() + payload.size(), output->end(), [](char c) { return c == '\0'; }));
}

TEST(TestMetaJsonIoctl, RejectsEmbeddedNulInServerResponse) {
  const std::string payload("{}\0trailing", 11);
  ASSERT_ERROR(MetaJsonIoctl::response(payload, 64), StatusCode::kIOError);
}
}  // namespace
}  // namespace hf3fs::fuse
