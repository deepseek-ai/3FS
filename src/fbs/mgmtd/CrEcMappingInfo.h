#pragma once

#include "ChainInfo.h"
#include "common/serde/SerdeComparisons.h"
#include "erasure_coding/IErasureCode.h"

namespace hf3fs::flat {
struct CrEcMappingInfo : public serde::SerdeHelper<CrEcMappingInfo> {
  bool operator==(const CrEcMappingInfo &other) const { return serde::equals(*this, other); }
  uint32_t getEcGroupSize() const { return encodingArgs.dataFragments + encodingArgs.parityFragments; }

  // currently, all fields shouldn't change

  SERDE_STRUCT_FIELD(crEcMappingId, CrEcMappingId(0));
  SERDE_STRUCT_FIELD(crChainTableId, ChainTableId(0));
  SERDE_STRUCT_FIELD(crChainTableVersion, ChainTableVersion(0));
  SERDE_STRUCT_FIELD(ecChainTableId, ChainTableId(0));
  SERDE_STRUCT_FIELD(ecChainTableVersion, ChainTableVersion(0));
  SERDE_STRUCT_FIELD(crGroupSize, 1u);
  SERDE_STRUCT_FIELD(encodingArgs, erasure_coding::EncodingArgs{});
};
}  // namespace hf3fs::flat
