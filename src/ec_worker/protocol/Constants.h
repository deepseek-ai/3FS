#pragma once

#include <string>
#include <string_view>

#include "fbs/mgmtd/MgmtdTypes.h"

namespace hf3fs::ec_worker::server {
constexpr std::string_view kResyncStatusPrefix = "SINGEcWorkerResyncStatus";
// Index prefix: the key exists iff the chain is in a non-NORMAL (resyncing) state.
// Maintained atomically with the status key in EcWorkerOperatorImpl::persistTargetData.
constexpr std::string_view kResyncActivePrefix = "SINGEcWorkerResyncActive";

inline std::string getResyncStatusKey(flat::ChainId chainId) {
  return std::string(kResyncStatusPrefix) + std::to_string(chainId.toUnderType());
}

inline std::string getResyncActiveKey(flat::ChainId chainId) {
  return std::string(kResyncActivePrefix) + std::to_string(chainId.toUnderType());
}
}  // namespace hf3fs::ec_worker::server
