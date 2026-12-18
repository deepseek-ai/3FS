#pragma once

#include <memory>

#include "common/utils/Address.h"

namespace hf3fs::stubs {
template <typename IStub>
class IStubFactory {
 public:
  using Stub = IStub;

  virtual ~IStubFactory() = default;
  // addrs may contain multiple equivalent addresses of the same server; the net
  // layer picks a healthy one and fails over between them (see net::AddressList).
  virtual std::unique_ptr<IStub> create(net::AddressList addrs) = 0;
};
}  // namespace hf3fs::stubs
