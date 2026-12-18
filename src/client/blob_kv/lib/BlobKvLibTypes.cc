#include "client/blob_kv/lib/BlobKvLibTypes.h"

#include "client/blob_kv/ChunkStoreTypes.h"

namespace hf3fs::blob_kv::lib {

// Only StorageClient codes reach SDK callers: the storage client converts RPC and server errors into
// them and retries transient failures within the deadline, and BlobKV resolves CAS conflicts
// internally (persistent conflicts surface as Timeout).
bool isRetryable(int32_t code) noexcept { return isRetryableStorageError(code); }

}  // namespace hf3fs::blob_kv::lib
