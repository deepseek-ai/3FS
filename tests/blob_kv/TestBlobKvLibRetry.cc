#include <gtest/gtest.h>
#include <set>
#include <string_view>
#include <vector>

#include "client/blob_kv/lib/BlobKvLib.h"
#include "client/storage/StorageClient.h"
#include "common/utils/StatusCode.h"

namespace hf3fs::blob_kv::lib {
namespace {

struct NamedCode {
  int32_t code;
  std::string_view name;
};

// Every StorageClient code, enumerated from the StatusCodeDetails.h X-macro so that new codes show up.
std::vector<NamedCode> storageClientCodes() {
  std::vector<NamedCode> codes;
#define STATUS(ns, name, value) \
  if (std::string_view(#ns) == "StorageClient") codes.push_back({value, #name});
#include "common/utils/StatusCodeDetails.h"
#undef STATUS
#undef RAW_STATUS
  return codes;
}

// Transient for callers: calling again with a new timeout may succeed.
const std::set<int32_t> kRetryable = {
    StorageClientCode::kCommError,
    StorageClientCode::kTimeout,
    StorageClientCode::kRemoteIOError,
    StorageClientCode::kServerError,
    StorageClientCode::kResourceBusy,
    StorageClientCode::kRoutingVersionMismatch,
    StorageClientCode::kChunkNotCommit,
    StorageClientCode::kAbortedByBatch,
    StorageClientCode::kTargetUnavailable,
    StorageClientCode::kChainUnavailable,
    StorageClientCode::kConnectTimeout,
    StorageClientCode::kBandwidthThrottled,
    StorageClientCode::kTargetOffline,
};

// StorageClient retries these internally until the deadline (they are not permanent errors), but a
// caller retrying after the deadline cannot expect a different outcome.
const std::set<int32_t> kNotRetryableAfterDeadline = {
    StorageClientCode::kInitFailed,             // client setup failed
    StorageClientCode::kNotInitialized,         // client setup failed
    StorageClientCode::kNoRDMAInterface,        // host network configuration
    StorageClientCode::kRoutingError,           // routing or layout needs fixing
    StorageClientCode::kNotAvailable,           // deprecated
    StorageClientCode::kNoSpace,                // needs an operator
    StorageClientCode::kDataCorruption,         // needs an operator
    StorageClientCode::kErasureCodeError,       // data cannot be decoded
    StorageClientCode::kDuplicateUpdate,        // request bug
    StorageClientCode::kUpdateChunkNotFound,    // internal blob client state
    StorageClientCode::kTxnFastRetry,           // internal transaction state
    StorageClientCode::kTxnWaitAndRetry,        // internal transaction state
    StorageClientCode::kBlobCommitNotResolved,  // blobdir only, needs a new put session
};

TEST(BlobKvLibRetry, ClassifiesEveryStorageClientCode) {
  const auto codes = storageClientCodes();
  std::set<int32_t> enumerated;
  for (const auto &[code, name] : codes) {
    enumerated.insert(code);
    const bool permanent = storage::client::isPermanentError(code);
    const bool retryable = kRetryable.contains(code);
    const bool listed = kNotRetryableAfterDeadline.contains(code);
    // A new StorageClient code must be classified here and in isRetryable (BlobKvLib.cc), unless the
    // storage client already treats it as permanent.
    EXPECT_EQ(int(permanent) + int(retryable) + int(listed), 1) << name << " (" << code << ") is unclassified";
    EXPECT_EQ(isRetryable(code), retryable) << name << " (" << code << ")";
  }
  // Guards the enumeration itself: both lists must refer to codes it found.
  ASSERT_FALSE(codes.empty());
  for (auto code : kRetryable) EXPECT_TRUE(enumerated.contains(code)) << code;
  for (auto code : kNotRetryableAfterDeadline) EXPECT_TRUE(enumerated.contains(code)) << code;
}

TEST(BlobKvLibRetry, RejectsOtherCodes) {
  EXPECT_FALSE(isRetryable(0));
  EXPECT_FALSE(isRetryable(-1));
  // Codes BlobKV itself returns.
  EXPECT_FALSE(isRetryable(StatusCode::kInvalidArg));
  EXPECT_FALSE(isRetryable(StatusCode::kDataCorruption));
  EXPECT_FALSE(isRetryable(StatusCode::kFoundBug));
  EXPECT_FALSE(isRetryable(StatusCode::kIOError));
}

}  // namespace
}  // namespace hf3fs::blob_kv::lib
