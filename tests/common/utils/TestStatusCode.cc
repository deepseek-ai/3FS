#include <cerrno>
#include <limits>

#include "common/utils/StatusCode.h"
#include "common/utils/StatusCodeConversion.h"
#include "gtest/gtest.h"

namespace hf3fs {
namespace {

TEST(StatusCode, toString) {
  ASSERT_EQ(StatusCode::toString(StatusCode::kOK), "OK");
  ASSERT_EQ(StatusCode::toString(TransactionCode::kConflict), "Transaction::Conflict");
  ASSERT_EQ(StatusCode::toString(-1), "UnknownStatusCode");
}

TEST(StatusCode, BackendErrorsDoNotDisableFuseOperations) {
  EXPECT_EQ(StatusCode::toErrno(StatusCode::kNotImplemented), EOPNOTSUPP);
  EXPECT_EQ(StatusCode::toErrno(StatusCode::kNotSupported), EOPNOTSUPP);
  for (uint32_t code = 0; code <= std::numeric_limits<status_code_t>::max(); ++code) {
    EXPECT_NE(StatusCode::toErrno(static_cast<status_code_t>(code)), ENOSYS) << code;
  }
}

TEST(StatusCode, RetryableConnectionConvertsToCommunicationError) {
  Status error(RPCCode::kConnectRetryable, "connect failed: Connection refused");
  auto converted = StatusCodeConversion::convertToStorageClientCode(error);
  ASSERT_EQ(converted.code(), StorageClientCode::kCommError);
  ASSERT_TRUE(converted.message().starts_with(error.message()));
  ASSERT_NE(converted.message().find("RPC::ConnectRetryable(2030)"), std::string_view::npos);
}

TEST(StatusCode, FailedConnectionConvertsToCommunicationError) {
  // Exhausting TCP retries ends the current connection attempt. Storage still
  // needs to count the target failure and fail over to a healthy replica.
  Status error(RPCCode::kConnectFailed, "connect failed: Connection refused");
  auto converted = StatusCodeConversion::convertToStorageClientCode(error);
  ASSERT_EQ(converted.code(), StorageClientCode::kCommError);
  ASSERT_TRUE(converted.message().starts_with(error.message()));
  ASSERT_NE(converted.message().find("RPC::ConnectFailed(2014)"), std::string_view::npos);
}

}  // namespace
}  // namespace hf3fs
