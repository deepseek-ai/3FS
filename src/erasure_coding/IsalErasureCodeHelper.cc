#include "IsalErasureCodeHelper.h"

#include <cstring>
#include <folly/Synchronized.h>
#include <folly/container/F14Map.h>
#include <isa-l/erasure_code.h>

namespace hf3fs::erasure_coding {

namespace {

struct CacheKey {
  EncodingType type;
  uint32_t k;
  uint32_t m;
  bool operator==(const CacheKey &o) const { return type == o.type && k == o.k && m == o.m; }
};

struct CacheKeyHash {
  size_t operator()(const CacheKey &key) const {
    return std::hash<int>()(static_cast<int>(key.type)) ^ (std::hash<uint32_t>()(key.k) << 8) ^
           (std::hash<uint32_t>()(key.m) << 16);
  }
};

auto &instanceCache() {
  static folly::Synchronized<folly::F14FastMap<CacheKey, std::shared_ptr<IsalErasureCodeHelper>, CacheKeyHash>> cache;
  return cache;
}

}  // namespace

IsalErasureCodeHelper::IsalErasureCodeHelper(EncodingType type, uint32_t k, uint32_t m)
    : type_(type),
      k_(k),
      m_(m) {}

IsalErasureCodeHelper::IsalErasureCodeHelper(IsalErasureCodeHelper &&other) noexcept
    : type_(other.type_),
      k_(other.k_),
      m_(other.m_),
      encodeMatrix_(std::move(other.encodeMatrix_)),
      encodeTables_(std::move(other.encodeTables_)) {}

IsalErasureCodeHelper &IsalErasureCodeHelper::operator=(IsalErasureCodeHelper &&other) noexcept {
  if (this != &other) {
    type_ = other.type_;
    k_ = other.k_;
    m_ = other.m_;
    encodeMatrix_ = std::move(other.encodeMatrix_);
    encodeTables_ = std::move(other.encodeTables_);
  }
  return *this;
}

Result<Void> IsalErasureCodeHelper::init() {
  int total = k_ + m_;

  encodeMatrix_ = std::make_unique<unsigned char[]>(total * k_);

  switch (type_) {
    case EncodingType::ISA_L_RS_VAND:
      gf_gen_rs_matrix(encodeMatrix_.get(), total, k_);
      break;
    case EncodingType::ISA_L_RS_CAUCHY:
      gf_gen_cauchy1_matrix(encodeMatrix_.get(), total, k_);
      break;
    default:
      return makeError(StatusCode::kInvalidArg,
                       fmt::format("IsalErasureCodeHelper: unsupported encoding type {}", static_cast<int>(type_)));
  }

  encodeTables_ = std::make_unique<unsigned char[]>(k_ * m_ * 32);
  ec_init_tables(k_, m_, &encodeMatrix_[k_ * k_], encodeTables_.get());

  return Void{};
}

Result<IsalErasureCodeHelper> IsalErasureCodeHelper::create(EncodingType type, uint32_t k, uint32_t m) {
  if (k == 0) {
    return makeError(StatusCode::kInvalidArg, "k must be > 0");
  }
  if (m == 0) {
    return makeError(StatusCode::kInvalidArg, "m must be > 0");
  }
  if (static_cast<uint64_t>(k) + m > 256) {
    return makeError(StatusCode::kInvalidArg, fmt::format("k + m must be <= 256, got {}", k + m));
  }

  IsalErasureCodeHelper helper(type, k, m);
  RETURN_ON_ERROR(helper.init());
  return helper;
}

Result<std::shared_ptr<IsalErasureCodeHelper>> IsalErasureCodeHelper::getOrCreate(EncodingType type,
                                                                                  uint32_t k,
                                                                                  uint32_t m) {
  CacheKey key{type, k, m};

  // Fast path: check if already cached.
  {
    auto locked = instanceCache().rlock();
    auto it = locked->find(key);
    if (it != locked->end()) {
      return it->second;
    }
  }

  // Slow path: create and cache.
  auto result = create(type, k, m);
  RETURN_ON_ERROR(result);

  auto ptr = std::make_shared<IsalErasureCodeHelper>(std::move(*result));
  auto locked = instanceCache().wlock();
  auto [it, inserted] = locked->emplace(key, ptr);
  return it->second;
}

Result<std::shared_ptr<IsalErasureCodeHelper>> IsalErasureCodeHelper::getOrCreate(const EncodingArgs &args) {
  return getOrCreate(args.encodingType, args.dataFragments, args.parityFragments);
}

Result<Void> IsalErasureCodeHelper::encode(uint8_t *data, uint64_t dataLength, uint8_t *parityOut) {
  if (dataLength == 0) {
    return makeError(StatusCode::kInvalidArg, "dataLength must be > 0");
  }
  if (!data) {
    return makeError(StatusCode::kInvalidArg, "data is nullptr");
  }
  if (!parityOut) {
    return makeError(StatusCode::kInvalidArg, "parityOut is nullptr");
  }

  uint32_t blkSize = calcBlockSize(dataLength, k_);

  // Zero-pad the last data fragment if needed.
  uint64_t totalDataRegion = static_cast<uint64_t>(blkSize) * k_;
  if (totalDataRegion > dataLength) {
    std::memset(data + dataLength, 0, totalDataRegion - dataLength);
  }

  // Build data pointers — point directly into the input buffer.
  const uint8_t *dataPtrs[256];
  for (uint32_t i = 0; i < k_; i++) {
    dataPtrs[i] = data + i * blkSize;
  }

  // Build parity pointers — point directly into the output buffer.
  uint8_t *parityPtrs[256];
  for (uint32_t i = 0; i < m_; i++) {
    parityPtrs[i] = parityOut + i * blkSize;
  }

  return encode(blkSize, dataPtrs, parityPtrs);
}

Result<Void> IsalErasureCodeHelper::encode(uint32_t blockSize,
                                           const uint8_t *const *dataPtrs,
                                           uint8_t *const *parityPtrs) {
  if (blockSize == 0) {
    // empty fragments have empty parity: nothing to encode
    return Void{};
  }
  if (!dataPtrs || !parityPtrs) {
    return makeError(StatusCode::kInvalidArg, "fragment pointers are nullptr");
  }

  // ISA-L only reads the data fragments; its API is not const-qualified.
  ec_encode_data(blockSize,
                 k_,
                 m_,
                 encodeTables_.get(),
                 const_cast<unsigned char **>(dataPtrs),
                 const_cast<unsigned char **>(parityPtrs));

  return Void{};
}

Result<Void> IsalErasureCodeHelper::reconstruct(uint32_t targetIdx,
                                                const uint8_t *const *fragmentPtrs,
                                                const uint32_t *fragmentIndices,
                                                uint32_t numFragments,
                                                uint32_t blockSize,
                                                uint8_t *outputBuffer) {
  uint32_t total = k_ + m_;

  if (targetIdx >= total) {
    return makeError(StatusCode::kInvalidArg, fmt::format("targetIdx {} >= total {}", targetIdx, total));
  }
  if (numFragments < k_) {
    return makeError(StatusCode::kInvalidArg, fmt::format("need at least {} fragments, got {}", k_, numFragments));
  }
  if (!outputBuffer) {
    return makeError(StatusCode::kInvalidArg, "outputBuffer is nullptr");
  }

  // Select the first k fragments, sorted by index for consistency.
  // Build a mapping: which indices are available and their data pointers.
  const uint8_t *available[256] = {};
  for (uint32_t i = 0; i < numFragments; i++) {
    if (fragmentIndices[i] < total) {
      available[fragmentIndices[i]] = fragmentPtrs[i];
    }
  }

  // If the target is already available, just copy it.
  if (available[targetIdx]) {
    std::memcpy(outputBuffer, available[targetIdx], blockSize);
    return Void{};
  }

  // Select first k available fragments (in index order).
  uint32_t selectedIndices[256];
  const unsigned char *selectedPtrs[256];
  uint32_t numSelected = 0;
  for (uint32_t i = 0; i < total && numSelected < k_; i++) {
    if (available[i]) {
      selectedIndices[numSelected] = i;
      selectedPtrs[numSelected] = available[i];
      numSelected++;
    }
  }

  if (numSelected < k_) {
    return makeError(StatusCode::kInvalidArg,
                     fmt::format("not enough unique fragments: {} available, need {}", numSelected, k_));
  }

  auto matrix = decodeMatrix({selectedIndices, k_});
  RETURN_ON_ERROR(matrix);
  auto &invertMatrix = *matrix;

  // Compute the recovery row for the target fragment.
  unsigned char recoverRow[256];
  if (targetIdx < k_) {
    // Reconstructing a data fragment — use the corresponding row of the inverse.
    std::memcpy(recoverRow, &invertMatrix[targetIdx * k_], k_);
  } else {
    // Reconstructing a parity fragment — multiply encode matrix row by inverse.
    for (uint32_t j = 0; j < k_; j++) {
      recoverRow[j] = 0;
      for (uint32_t l = 0; l < k_; l++) {
        recoverRow[j] ^= gf_mul(encodeMatrix_[targetIdx * k_ + l], invertMatrix[l * k_ + j]);
      }
    }
  }

  // Init tables and reconstruct directly into outputBuffer.
  unsigned char gTbls[256 * 32];
  ec_init_tables(k_, 1, recoverRow, gTbls);

  unsigned char *outPtr = outputBuffer;
  ec_encode_data(blockSize, k_, 1, gTbls, const_cast<unsigned char **>(selectedPtrs), &outPtr);

  return Void{};
}

Result<std::vector<uint8_t>> IsalErasureCodeHelper::decodeMatrix(std::span<const uint32_t> selected) const {
  if (selected.size() != k_) return makeError(StatusCode::kInvalidArg, "expected k input fragments");
  std::vector<uint8_t> matrix(k_ * k_), inverse(k_ * k_);
  for (uint32_t i = 0; i < k_; ++i) {
    if (selected[i] >= k_ + m_) return makeError(StatusCode::kInvalidArg, "invalid input fragment");
    std::memcpy(matrix.data() + i * k_, encodeMatrix_.get() + selected[i] * k_, k_);
  }
  if (gf_invert_matrix(matrix.data(), inverse.data(), k_) < 0) {
    return makeError(StatusCode::kInvalidArg, "failed to invert decode matrix");
  }
  return inverse;
}

}  // namespace hf3fs::erasure_coding
