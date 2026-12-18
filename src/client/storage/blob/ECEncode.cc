#include "client/storage/blob/ECEncode.h"

#include <cstring>
#include <folly/logging/xlog.h>

#include "common/utils/StatusCode.h"
#include "erasure_coding/IsalErasureCodeHelper.h"

namespace hf3fs::storage::client::blob {

Result<std::vector<std::pair<net::RDMABuf, ChecksumInfo>>> encodeFragments(const EncodingArgs &args,
                                                                           uint64_t length,
                                                                           net::RDMABuf &buffer,
                                                                           std::vector<net::RDMABuf> parityBufs,
                                                                           ChecksumType checksumType) {
  if (!erasure_coding::IsalErasureCodeHelper::supports(args.encodingType)) [[unlikely]] {
    return makeError(StorageClientCode::kInvalidArg,
                     fmt::format("unsupported encoding for ISA-L encode, args {}", args));
  }
  if (!args.dataFragments || !args.parityFragments) [[unlikely]] {
    return makeError(StorageClientCode::kInvalidArg, fmt::format("invalid encoding args {}", args));
  }
  uint32_t k = args.dataFragments;
  uint32_t m = args.parityFragments;
  if (parityBufs.size() < m) {
    return makeError(StatusCode::kInvalidArg, "no enough parity buffers");
  }
  uint32_t fragmentLength = erasure_coding::IsalErasureCodeHelper::calcBlockSize(length, k);
  uint64_t dataSize = static_cast<uint64_t>(fragmentLength) * k;
  XLOGF_IF(FATAL, dataSize < length, "BUG");

  // data: buffer[0, k * fragmentLength), zero-padded past `length` before ISA-L reads the
  // fragments; the fragment checksums (and Blob's verifyFragmentChecksums) cover the padding.
  if (!buffer || buffer.size() < dataSize) {
    return makeError(StatusCode::kInvalidArg, "no enough buffer");
  }
  memset(buffer.ptr() + length, 0, dataSize - length);

  std::vector<std::pair<net::RDMABuf, ChecksumInfo>> fragments;
  std::vector<uint8_t *> fragmentPtrs;
  fragments.reserve(k + m);
  fragmentPtrs.reserve(k + m);
  for (uint32_t i = 0; i < k; i++) {
    auto fragmentBuf = buffer.subrange(static_cast<uint64_t>(i) * fragmentLength, fragmentLength);
    XLOGF_IF(FATAL, !fragmentBuf, "BUG");
    fragments.emplace_back(std::move(fragmentBuf), ChecksumInfo{});
  }
  for (uint32_t i = 0; i < m; i++) {
    auto &parityBuf = parityBufs[i];
    XLOGF_IF(FATAL, !parityBuf || parityBuf.size() < fragmentLength, "BUG");
    if (parityBuf.size() != fragmentLength) [[unlikely]] {
      // e.g. a DMA pool buffer rounded up: the fragment (and its checksum) is fragmentLength
      parityBuf = parityBuf.subrange(0, fragmentLength);
    }
    fragments.emplace_back(std::move(parityBuf), ChecksumInfo{});
  }
  for (auto &fragment : fragments) {
    fragmentPtrs.push_back(fragment.first.ptr());
  }

  auto helper = erasure_coding::IsalErasureCodeHelper::getOrCreate(args);
  if (!helper) {
    XLOGF(ERR, "Failed to create ISA-L helper, args {}, error {}", args, helper.error());
    RETURN_ERROR(helper);
  }
  // ISA-L reads the data fragments and writes the parity fragments in place.
  auto result = (*helper)->encode(fragmentLength, fragmentPtrs.data(), fragmentPtrs.data() + k);
  if (!result) {
    XLOGF(ERR, "Failed to encode ErasureCode, args {}, error {}", args, result.error());
    RETURN_ERROR(result);
  }

  for (auto &[fragmentBuf, checksum] : fragments) {
    checksum = ChecksumInfo::create(checksumType, fragmentBuf.ptr(), fragmentLength);
  }
  return fragments;
}

Result<std::vector<net::RDMABuf>> tailParityBufs(const EncodingArgs &args,
                                                 uint64_t length,
                                                 const net::RDMABuf &buffer) {
  if (!args.dataFragments || !args.parityFragments) [[unlikely]] {
    return makeError(StorageClientCode::kInvalidArg, fmt::format("invalid encoding args {}", args));
  }
  uint32_t k = args.dataFragments;
  uint32_t m = args.parityFragments;
  uint32_t fragmentLength = erasure_coding::IsalErasureCodeHelper::calcBlockSize(length, k);
  uint64_t dataSize = static_cast<uint64_t>(fragmentLength) * k;
  if (!buffer || buffer.size() < dataSize + static_cast<uint64_t>(fragmentLength) * m) {
    return makeError(StatusCode::kInvalidArg, "no enough buffer");
  }

  std::vector<net::RDMABuf> parityBufs;
  parityBufs.reserve(m);
  for (uint32_t i = 0; i < m; i++) {
    parityBufs.push_back(buffer.subrange(dataSize + static_cast<uint64_t>(i) * fragmentLength, fragmentLength));
  }
  return parityBufs;
}

}  // namespace hf3fs::storage::client::blob
