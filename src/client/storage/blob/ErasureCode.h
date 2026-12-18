#pragma once

#include "erasure_coding/ErasureCodeFactory.h"
#include "erasure_coding/IErasureCode.h"

namespace hf3fs::storage::client::blob {

using EncodingType = erasure_coding::EncodingType;
using EncodingArgs = erasure_coding::EncodingArgs;
using IErasureCode = erasure_coding::IErasureCode;
using IErasureCodePtr = std::shared_ptr<IErasureCode>;

class ErasureCodeFactory {
 public:
  static IErasureCodePtr createErasureCode(const EncodingArgs &args) {
    static folly::Synchronized<std::unordered_map<EncodingArgs, IErasureCodePtr>> map;
    {
      auto rlock = map.rlock();
      auto iter = rlock->find(args);
      if (iter != rlock->end()) {
        return iter->second;
      }
    }

    // Create under the write lock so concurrent callers never construct duplicate
    // instances: a losing duplicate would be destroyed right after use, and
    // liberasurecode's instance registry is not safe against concurrent
    // create/destroy while other threads look up descriptors.
    auto wlock = map.wlock();
    auto iter = wlock->find(args);
    if (iter != wlock->end()) {
      return iter->second;
    }
    auto ec = erasure_coding::ErasureCodeFactory::createErasureCode(args);
    if (ec) {
      wlock->try_emplace(args, ec);
    }
    return ec;
  }

  struct CachedInstance {
    IErasureCodePtr instance;
    int alignSize;
  };

  // Thread-local front cache: avoids the shared-lock rlock on every call and the
  // liberasurecode registry lookup in getAlignSize, both of which contend badly
  // when many threads read concurrently. Instances are immutable once created.
  static const CachedInstance *getCachedInstance(const EncodingArgs &args) {
    thread_local std::unordered_map<EncodingArgs, CachedInstance> tlCache;
    if (auto iter = tlCache.find(args); iter != tlCache.end()) {
      return &iter->second;
    }
    auto ec = createErasureCode(args);
    if (!ec) {
      return nullptr;
    }
    auto alignSize = ec->getAlignSize();
    if (!alignSize) {
      return nullptr;
    }
    return &tlCache.emplace(args, CachedInstance{std::move(ec), *alignSize}).first->second;
  }
};

}  // namespace hf3fs::storage::client::blob