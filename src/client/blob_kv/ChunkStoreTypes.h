#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <folly/logging/xlog.h>
#include <string>
#include <string_view>
#include <utility>

#include "client/storage/blob/Blob.h"
#include "common/utils/Result.h"
#include "common/utils/Uuid.h"
#include "fbs/mgmtd/MgmtdTypes.h"
#include "fbs/storage/ChunkIdPrefix.h"
#include "fbs/storage/Common.h"

namespace hf3fs::blob_kv {

inline constexpr size_t kTableIdSize = sizeof(Uuid);
inline constexpr size_t kChunkStoreBlobIdByteSize = 2 + kTableIdSize + sizeof(Uuid);

/// Routing & namespace identity for one `ChunkStore` instance (`subtype` is intentionally required with no default).
struct ChunkStoreRoute {
  flat::ChainTableId chainTableId{0};
  flat::ChainTableVersion chainTableVersion{0};
  std::string chainMapper;
  storage::DataChunkSubtype subtype;
};

struct ParsedChunkStoreBlobId {
  Uuid tableId{};
  Uuid chunkUuid{};
};

inline Result<Void> validateTableId(const Uuid &tableId) {
  if (tableId.is_nil()) [[unlikely]] {
    return makeError(StatusCode::kInvalidArg, "Table identity must be a nonzero UUID");
  }
  return Void{};
}

/// Stack-formats the 34-byte ChunkStore data blobId: DataChunk (0x00) + subtype + table UUID + chunk UUID.
inline std::array<char, kChunkStoreBlobIdByteSize> encodeChunkStoreBlobIdBytes(storage::DataChunkSubtype subtype,
                                                                               const Uuid &tableId,
                                                                               const Uuid &chunkUuid) {
  std::array<char, kChunkStoreBlobIdByteSize> bytes{};
  bytes[0] = static_cast<char>(storage::client::blob::ChunkType::DataChunk);
  bytes[1] = static_cast<char>(subtype);
  std::memcpy(bytes.data() + 2, tableId.data, kTableIdSize);
  std::memcpy(bytes.data() + 2 + kTableIdSize, chunkUuid.data, sizeof(chunkUuid.data));
  return bytes;
}

/// Constructs a 34-byte ChunkStore data blobId carrying its persistent table identity.
inline storage::ChunkId makeChunkStoreBlobId(storage::DataChunkSubtype subtype,
                                             const Uuid &tableId,
                                             const Uuid &chunkUuid) {
  auto validation = validateTableId(tableId);
  XLOGF_IF(FATAL, validation.hasError(), "makeChunkStoreBlobId called with invalid table: {}", validation.error());
  const auto bytes = encodeChunkStoreBlobIdBytes(subtype, tableId, chunkUuid);
  return storage::ChunkId(std::string_view(bytes.data(), bytes.size()));
}

/// Strictly parse a ChunkStore data blobId for `expectedSubtype`.
inline Result<ParsedChunkStoreBlobId> parseChunkStoreBlobId(storage::DataChunkSubtype expectedSubtype,
                                                            const storage::ChunkId &blobId) {
  const auto &data = blobId.data();
  if (data.size() != kChunkStoreBlobIdByteSize) {
    return makeError(StatusCode::kInvalidArg,
                     fmt::format("ChunkStore blobId size {} != {}", data.size(), kChunkStoreBlobIdByteSize));
  }
  if (static_cast<uint8_t>(data[0]) != storage::client::blob::ChunkType::DataChunk) {
    return makeError(
        StatusCode::kInvalidArg,
        fmt::format("ChunkStore blobId chunk type 0x{:02x} is not DataChunk", static_cast<uint8_t>(data[0])));
  }
  const uint8_t expectedByte = static_cast<uint8_t>(expectedSubtype);
  if (static_cast<uint8_t>(data[1]) != expectedByte) {
    return makeError(
        StatusCode::kInvalidArg,
        fmt::format("ChunkStore blobId subtype 0x{:02x} != 0x{:02x}", static_cast<uint8_t>(data[1]), expectedByte));
  }

  Uuid tableId;
  std::memcpy(tableId.data, data.data() + 2, kTableIdSize);
  RETURN_ON_ERROR(validateTableId(tableId));

  Uuid chunkUuid;
  std::memcpy(chunkUuid.data, data.data() + 2 + kTableIdSize, sizeof(chunkUuid.data));
  return ParsedChunkStoreBlobId{.tableId = tableId, .chunkUuid = chunkUuid};
}

/// Returns the exact `[begin, end)` data-blob range for one table UUID under `subtype`.
inline std::pair<storage::ChunkId, storage::ChunkId> chunkStoreBlobIdRange(storage::DataChunkSubtype subtype,
                                                                           const Uuid &tableId) {
  auto validation = validateTableId(tableId);
  XLOGF_IF(FATAL, validation.hasError(), "chunkStoreBlobIdRange called with invalid table: {}", validation.error());
  std::string prefix;
  prefix.reserve(2 + kTableIdSize);
  prefix.push_back(static_cast<char>(storage::client::blob::ChunkType::DataChunk));
  prefix.push_back(static_cast<char>(subtype));
  prefix.append(tableId.asStringView());
  storage::ChunkId begin(std::move(prefix));
  return {begin, begin.incrementedAsBigEndian()};
}

/// Shared storage-layer transient error predicate.
[[nodiscard]] constexpr bool isRetryableStorageError(status_code_t code) noexcept {
  switch (code) {
    case StorageClientCode::kCommError:
    case StorageClientCode::kTimeout:
    case StorageClientCode::kRemoteIOError:
    case StorageClientCode::kServerError:
    case StorageClientCode::kResourceBusy:
    case StorageClientCode::kRoutingVersionMismatch:
    case StorageClientCode::kChunkNotCommit:
    case StorageClientCode::kAbortedByBatch:
    case StorageClientCode::kTargetUnavailable:
    case StorageClientCode::kChainUnavailable:
    case StorageClientCode::kConnectTimeout:
    case StorageClientCode::kBandwidthThrottled:
    case StorageClientCode::kTargetOffline:
      return true;
    default:
      return false;
  }
}

}  // namespace hf3fs::blob_kv
