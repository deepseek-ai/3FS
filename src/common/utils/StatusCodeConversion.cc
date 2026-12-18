#include "StatusCodeConversion.h"

namespace hf3fs {

Status StatusCodeConversion::convertToStorageClientCode(Status status) {
  switch (status.code()) {
    case StatusCode::kInvalidArg:
      return status.convert(StorageClientCode::kInvalidArg);
    case StatusCode::kReadOnlyMode:
      return status.convert(StorageClientCode::kReadOnlyServer);
    case RPCCode::kTimeout:
      return status.convert(StorageClientCode::kTimeout);
    case RPCCode::kConnectTimeout:
      return status.convert(StorageClientCode::kConnectTimeout);
    case RPCCode::kSendFailed:
    case RPCCode::kConnectFailed:
    case RPCCode::kConnectRetryable:
    case RPCCode::kRequestRefused:
    case RPCCode::kRequestExpired:
      return status.convert(StorageClientCode::kCommError);
    case RPCCode::kVerifyRequestFailed:
    case RPCCode::kVerifyResponseFailed:
      return status.convert(StorageClientCode::kProtocolMismatch);
    case StorageCode::kChunkMetadataNotFound:
      return status.convert(StorageClientCode::kChunkNotFound);
    case StorageCode::kChunkOpenFailed:
    case StorageCode::kChunkReadFailed:
    case StorageCode::kChunkWriteFailed:
      return status.convert(StorageClientCode::kRemoteIOError);
    case StorageCode::kChecksumMismatch:
      return status.convert(StorageClientCode::kChecksumMismatch);
    case StorageCode::kChainVersionMismatch:
      return status.convert(StorageClientCode::kRoutingVersionMismatch);
    case StorageCode::kChunkNotCommit:
      return status.convert(StorageClientCode::kChunkNotCommit);
    case StorageCode::kChannelIsLocked:
      return status.convert(StorageClientCode::kResourceBusy);
    case StorageCode::kChunkETagMismatch:
      return status.convert(StorageClientCode::kChunkETagMismatch);
    case StorageCode::kChunkDataMismatch:
      return status.convert(StorageClientCode::kChunkDataMismatch);
    case StorageCode::kChunkAccessTimestampMismatch:
      return status.convert(StorageClientCode::kChunkAccessTimestampMismatch);
    case StorageCode::kAbortedByBatch:
      return status.convert(StorageClientCode::kAbortedByBatch);
    case StorageCode::kChunkAlreadyExists:
      return status.convert(StorageClientCode::kChunkAlreadyExists);
    case StorageCode::kTargetOffline:
      return status.convert(StorageClientCode::kTargetOffline);
    case StatusCode::kAccessDenied:
      return status.convert(StorageClientCode::kAccessDenied);
  }

  if (StatusCode::typeOf(status.code()) == StatusCodeType::StorageClient) {
    return status;
  } else {
    return status.convert(StorageClientCode::kServerError);
  }
}

}  // namespace hf3fs
