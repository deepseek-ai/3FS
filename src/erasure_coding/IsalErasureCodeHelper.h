#pragma once

#include <cstdint>
#include <memory>
#include <span>
#include <vector>

#include "IErasureCode.h"
#include "common/utils/Result.h"

namespace hf3fs::erasure_coding {

/**
 * Lightweight ISA-L erasure coding helper for zero-copy encode/reconstruct.
 * Does NOT inherit IErasureCode — designed for direct, in-place buffer operations.
 *
 * Thread-safe for concurrent encode/reconstruct calls (read-only on internal state).
 * Use getOrCreate() for cached instances.
 */
class IsalErasureCodeHelper {
 public:
  ~IsalErasureCodeHelper() = default;

  IsalErasureCodeHelper(const IsalErasureCodeHelper &) = delete;
  IsalErasureCodeHelper &operator=(const IsalErasureCodeHelper &) = delete;
  IsalErasureCodeHelper(IsalErasureCodeHelper &&) noexcept;
  IsalErasureCodeHelper &operator=(IsalErasureCodeHelper &&) noexcept;

  /**
   * Create a new helper instance.
   * type must be ISA_L_RS_VAND or ISA_L_RS_CAUCHY.
   */
  static Result<IsalErasureCodeHelper> create(EncodingType type, uint32_t k, uint32_t m);

  /**
   * Get or create a cached helper instance (thread-safe).
   * Returns a shared_ptr for safe concurrent use.
   */
  static Result<std::shared_ptr<IsalErasureCodeHelper>> getOrCreate(EncodingType type, uint32_t k, uint32_t m);
  static Result<std::shared_ptr<IsalErasureCodeHelper>> getOrCreate(const EncodingArgs &args);

  /**
   * In-place encode.
   *
   * @param data      Pointer to data region, must contain dataLength bytes at [0, dataLength).
   *                  The region [dataLength, k*blockSize) will be zero-padded.
   * @param dataLength Actual data length in bytes (must be > 0).
   * @param parityOut  Pointer to parity output region, must have space for m*blockSize bytes.
   *                   Will be overwritten by ISA-L.
   *
   * blockSize = ceil(dataLength / k).
   * Zero memcpy — ISA-L reads from data and writes to parityOut directly.
   */
  Result<Void> encode(uint8_t *data, uint64_t dataLength, uint8_t *parityOut);

  /**
   * Encode with caller-provided fragment pointers; fragments need not be contiguous.
   *
   * @param blockSize  Size of each fragment in bytes; 0 (empty fragments) is a no-op.
   * @param dataPtrs   k pointers to data fragments, each blockSize bytes (already zero-padded).
   * @param parityPtrs m pointers to parity outputs, each blockSize bytes. Will be overwritten by ISA-L.
   *
   * Zero memcpy — ISA-L reads from dataPtrs and writes to parityPtrs directly.
   */
  Result<Void> encode(uint32_t blockSize, const uint8_t *const *dataPtrs, uint8_t *const *parityPtrs);

  /**
   * Reconstruct a single missing fragment directly into outputBuffer.
   *
   * @param targetIdx      Index of fragment to reconstruct (0..k+m-1).
   * @param fragmentPtrs   Array of numFragments pointers to available fragment data.
   * @param fragmentIndices Array of numFragments indices corresponding to fragmentPtrs.
   * @param numFragments   Number of available fragments (must be >= k).
   * @param blockSize      Size of each fragment in bytes.
   * @param outputBuffer   Pre-allocated buffer of at least blockSize bytes.
   *
   * Zero memcpy — ISA-L writes directly into outputBuffer.
   */
  Result<Void> reconstruct(uint32_t targetIdx,
                           const uint8_t *const *fragmentPtrs,
                           const uint32_t *fragmentIndices,
                           uint32_t numFragments,
                           uint32_t blockSize,
                           uint8_t *outputBuffer);

  // Row-major GF(256) coefficients for backends that operate on non-host buffers.
  std::span<const uint8_t> parityMatrix() const { return {encodeMatrix_.get() + k_ * k_, k_ * m_}; }
  Result<std::vector<uint8_t>> decodeMatrix(std::span<const uint32_t> selected) const;

  uint32_t k() const { return k_; }
  uint32_t m() const { return m_; }

  // Whether the helper can handle `type` (ISA_L_RS_VAND / ISA_L_RS_CAUCHY).
  static bool supports(EncodingType type) {
    return type == EncodingType::ISA_L_RS_VAND || type == EncodingType::ISA_L_RS_CAUCHY;
  }

  static uint32_t calcBlockSize(uint64_t dataLength, uint32_t k) {
    return static_cast<uint32_t>((dataLength + k - 1) / k);
  }

 private:
  IsalErasureCodeHelper(EncodingType type, uint32_t k, uint32_t m);
  Result<Void> init();

  EncodingType type_;
  uint32_t k_;
  uint32_t m_;
  std::unique_ptr<unsigned char[]> encodeMatrix_;  // (k+m) * k
  std::unique_ptr<unsigned char[]> encodeTables_;  // k * m * 32
};

}  // namespace hf3fs::erasure_coding
