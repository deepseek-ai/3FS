#pragma once

#include <cstdint>
#include <memory>
#include <span>
#include <variant>
#include <vector>

#include "common/serde/Serde.h"
#include "common/serde/SerdeComparisons.h"
#include "common/utils/Result.h"

namespace hf3fs::erasure_coding {

enum class EncodingType {
  JERASURE_RS_CAUCHY = 0,
  JERASURE_RS_VAND = 1,
  ISA_L_RS_CAUCHY = 2,
  ISA_L_RS_VAND = 3,
  LIBERASURECODE_RS_VAND = 4,
};

struct EncodingArgs {
  SERDE_STRUCT_FIELD(encodingType, EncodingType{});
  SERDE_STRUCT_FIELD(dataFragments, 0u);
  SERDE_STRUCT_FIELD(parityFragments, 0u);
  SERDE_STRUCT_FIELD(wordSize, 8u);

 public:
  bool operator==(const EncodingArgs &other) const { return serde::equals(*this, other); }
};

struct FragmentMeta {
  SERDE_STRUCT_FIELD(idx, 0u);
  SERDE_STRUCT_FIELD(size, 0u);
  SERDE_STRUCT_FIELD(encodingArgs, EncodingArgs{});
};

struct FragmentRef {
  FragmentMeta meta;
  std::span<uint8_t> data;
};

class IEncodeFragments {
 public:
  virtual ~IEncodeFragments() = default;
  virtual FragmentRef getRef(uint32_t idx) = 0;
};

class IReconstructFragment {
 public:
  virtual ~IReconstructFragment() = default;
  virtual FragmentRef getRef() = 0;
};

class IErasureCode {
 public:
  static std::shared_ptr<IErasureCode> createErasureCode(const EncodingArgs &args);

  IErasureCode() = default;
  virtual ~IErasureCode() = default;
  virtual Result<std::unique_ptr<IEncodeFragments>> encode(std::span<uint8_t> data) = 0;
  virtual Result<std::unique_ptr<IReconstructFragment>> reconstruct(uint32_t index,
                                                                    std::span<FragmentRef> availableFragments) = 0;
  virtual Result<std::vector<uint32_t>> fragmentsNeeded(const std::set<uint32_t> &fragmentsToReconstruct,
                                                        const std::set<uint32_t> &fragmentsToInclude,
                                                        const std::set<uint32_t> &fragmentsToExclude) = 0;
  virtual Result<int> getAlignSize() = 0;

 private:
  IErasureCode(const EncodingArgs &args);
};

}  // namespace hf3fs::erasure_coding

namespace std {
template <>
struct hash<hf3fs::erasure_coding::EncodingArgs> {
  size_t operator()(const hf3fs::erasure_coding::EncodingArgs &args) const {
    return folly::hash::hash_combine(args.encodingType, args.dataFragments, args.parityFragments, args.wordSize);
  }
};
}  // namespace std