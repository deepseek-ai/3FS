#pragma once

#include <memory>

#include "IErasureCode.h"

namespace hf3fs::erasure_coding {

class ErasureCodeFactory {
 public:
  static std::shared_ptr<IErasureCode> createErasureCode(const EncodingArgs &args);
};

}  // namespace hf3fs::erasure_coding