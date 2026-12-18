#include "ErasureCodeFactory.h"

#include "ErasureCode.h"

namespace hf3fs::erasure_coding {

std::shared_ptr<IErasureCode> ErasureCodeFactory::createErasureCode(const EncodingArgs &args) {
  std::shared_ptr<ErasureCode> ec(new ErasureCode(args));
  if (ec->desc() <= 0) {
    // Instance creation failed, return nullptr so callers won't cache or use a
    // broken instance whose every operation fails with EBACKENDNOTAVAIL.
    return nullptr;
  }
  return ec;
}

}  // namespace hf3fs::erasure_coding