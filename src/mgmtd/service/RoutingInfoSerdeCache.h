#pragma once

#include <folly/Synchronized.h>
#include <folly/container/EvictingCacheMap.h>
#include <folly/experimental/coro/SharedPromise.h>
#include <folly/logging/xlog.h>
#include <memory>
#include <string>

#include "common/serde/Serde.h"
#include "common/utils/Coroutine.h"
#include "common/utils/ZSTD.h"
#include "fbs/mgmtd/RoutingInfo.h"
#include "fbs/mgmtd/Rpc.h"

namespace hf3fs::mgmtd {

// Caches the serialized payload bytes of a GetRoutingInfo response, keyed by the identity of the
// underlying std::shared_ptr<flat::RoutingInfo>.
//
// The cached bytes are exactly `serde::serialize(Result<GetRoutingInfoRsp>)`, i.e. the *content* of
// the MessagePacket payload table (what serde::PointerWrapper<Result<...>> emits between
// tableBegin/tableEnd). They do NOT include any per-request packet header (uuid/timestamp/version):
// the caller splices these cached bytes into a fresh packet (via serde::RawPayload) so the expensive
// serialization of the (potentially huge) RoutingInfo is reused across requests while each response
// still carries the correct per-request uuid/timestamp.
//
// Two flavors are cached per routing info snapshot:
//   - getSerialized: the plain serialized bytes. For clients using whole-packet compression (or no
//     compression at all) the normal send path still compresses the whole packet per request.
//   - getCompressed: the ZSTD-compressed serialized bytes, for clients that asked for payload-only
//     compression (serde::EssentialFlags::CompressPayload). Serving these removes the per-request
//     compression cost entirely; only the tiny packet header is built per request.
//
// Single-flight: if several requests share the same shared_ptr while serialization (or compression)
// is in flight, only the first performs the work; the rest co_await the same SharedPromise. Waiting
// is fully coroutine based (folly::coro::SharedPromise) and never blocks the CPU thread pool.
class RoutingInfoSerdeCache {
 public:
  using Bytes = std::shared_ptr<const std::string>;

  static constexpr size_t kCapacity = 5;

  // Returns the serialized payload bytes for `rsp`, building (and caching) them on first use. When the
  // same routing info shared_ptr is requested concurrently, the in-flight serialization is shared.
  //
  // NOTE: this is a coroutine that takes `rsp` by const reference. The referenced object MUST outlive
  // the awaited task (i.e. keep it in a local that lives across the co_await). Do not pass a temporary.
  CoTask<Bytes> getSerialized(const GetRoutingInfoRsp &rsp) {
    // Only the cached fast path applies when the response actually carries a routing info pointer.
    // Otherwise just serialize directly (cheap: null pointer).
    const flat::RoutingInfo *key = nullptr;
    std::shared_ptr<flat::RoutingInfo> keepAlive;
    if (rsp.info) {
      keepAlive = rsp.info;
      key = keepAlive.get();
    }
    if (key == nullptr) {
      co_return std::make_shared<const std::string>(serializeRsp(rsp));
    }

    std::shared_ptr<folly::coro::SharedPromise<Bytes>> promise;
    bool isLeader = false;
    {
      auto map = map_.lock();
      auto it = map->find(key);
      if (it != map->end() && it->second.serialized != nullptr) {
        promise = it->second.serialized;
      } else {
        promise = std::make_shared<folly::coro::SharedPromise<Bytes>>();
        if (it != map->end()) {
          it->second.serialized = promise;
        } else {
          map->set(key, Entry{std::move(keepAlive), promise, nullptr});
        }
        isLeader = true;
      }
    }

    if (isLeader) {
      // Serialize outside the lock; this is the heavy part for a large RoutingInfo.
      Bytes bytes;
      try {
        bytes = std::make_shared<const std::string>(serializeRsp(rsp));
      } catch (...) {
        promise->setException(folly::exception_wrapper(std::current_exception()));
        // Drop the failed promise so a later request can retry.
        resetPromiseOnError(key, &Entry::serialized, promise);
        throw;
      }
      promise->setValue(bytes);
      co_return bytes;
    }

    // Coroutine-friendly wait for the leader's serialization to complete.
    co_return co_await promise->getFuture();
  }

  // Returns the ZSTD-compressed serialized payload bytes for `rsp` (built and cached on first use,
  // in-flight work shared like getSerialized), or nullptr when compression does not apply: the
  // response carries no routing info, the serialized size is below `threshold`, or compression
  // failed. On nullptr the caller should fall back to getSerialized.
  //
  // The bytes are compressed with the `level`/`threshold` of the first request for this snapshot;
  // later requests reuse the cached bytes even if the (hot-updatable) settings changed. Routing info
  // snapshots turn over frequently, so any change takes effect on the next snapshot.
  //
  // NOTE: like getSerialized, `rsp` MUST outlive the awaited task. Do not pass a temporary.
  CoTask<Bytes> getCompressed(const GetRoutingInfoRsp &rsp, uint32_t level, size_t threshold) {
    if (!rsp.info || level == 0) {
      co_return nullptr;  // no routing info payload: tiny response, not worth compressing.
    }
    auto keepAlive = rsp.info;
    const flat::RoutingInfo *key = keepAlive.get();

    std::shared_ptr<folly::coro::SharedPromise<Bytes>> promise;
    bool isLeader = false;
    {
      auto map = map_.lock();
      auto it = map->find(key);
      if (it != map->end() && it->second.compressed != nullptr) {
        promise = it->second.compressed;
      } else {
        promise = std::make_shared<folly::coro::SharedPromise<Bytes>>();
        if (it != map->end()) {
          it->second.compressed = promise;
        } else {
          map->set(key, Entry{std::move(keepAlive), nullptr, promise});
        }
        isLeader = true;
      }
    }

    if (isLeader) {
      Bytes bytes;
      try {
        // Reuses (or populates) the serialized-bytes cache, sharing any in-flight serialization.
        auto serialized = co_await getSerialized(rsp);
        if (serialized->size() >= threshold) {
          bytes = compress(*serialized, level);  // nullptr on ZSTD failure.
        }
      } catch (...) {
        promise->setException(folly::exception_wrapper(std::current_exception()));
        // Drop the failed promise so a later request can retry.
        resetPromiseOnError(key, &Entry::compressed, promise);
        throw;
      }
      promise->setValue(bytes);
      co_return bytes;
    }

    co_return co_await promise->getFuture();
  }

 private:
  using Promise = std::shared_ptr<folly::coro::SharedPromise<Bytes>>;

  struct Entry {
    // Keep the routing info alive so the raw pointer key stays valid (and is never reused by a
    // different object) while it lives in the cache.
    std::shared_ptr<flat::RoutingInfo> routingInfo;
    Promise serialized;  // plain serialized bytes; may be null if only getCompressed was called.
    Promise compressed;  // ZSTD-compressed serialized bytes; created lazily by getCompressed.
  };

  static std::string serializeRsp(const GetRoutingInfoRsp &rsp) {
    Result<GetRoutingInfoRsp> result = rsp;
    // The routing info is typically large; the default serde::serialize grows its DownwardBytes
    // buffer via repeated reserve()/new/memcpy. Instead, measure the exact length first, allocate the
    // string once, then serialize straight into it (no reallocations, no extra copy).
    //
    // This relies on the serialized object being immutable between the two passes: `rsp` holds a
    // shared_ptr to an already-built, read-only RoutingInfo snapshot, so both passes produce the same
    // length. (If it could change concurrently, serializeToUserBuffer would FATAL on overflow.)
    auto length = serde::serializeLength(result);
    std::string out;
    out.resize(length);
    serde::serializeToUserBuffer(result, reinterpret_cast<uint8_t *>(out.data()), length);
    return out;
  }

  static Bytes compress(const std::string &bytes, uint32_t level) {
    auto bound = ZSTD_compressBound(bytes.size());
    auto out = std::make_shared<std::string>();
    out->resize(bound);
    auto ret = ZSTD_compress(out->data(), bound, bytes.data(), bytes.size(), level);
    if (UNLIKELY(ZSTD_isError(ret))) {
      XLOGF(WARNING, "compress routing info payload failed: {}", ZSTD_getErrorName(ret));
      return nullptr;
    }
    out->resize(ret);
    out->shrink_to_fit();
    return out;
  }

  // Reset `entry.*member` to null iff it still holds the failed promise, so a later request retries.
  void resetPromiseOnError(const flat::RoutingInfo *key, Promise Entry::*member, const Promise &promise) {
    auto map = map_.lock();
    auto it = map->find(key);
    if (it != map->end() && it->second.*member == promise) {
      it->second.*member = nullptr;
    }
  }

  folly::Synchronized<folly::EvictingCacheMap<const flat::RoutingInfo *, Entry>, std::mutex> map_{
      folly::EvictingCacheMap<const flat::RoutingInfo *, Entry>(kCapacity)};
};

}  // namespace hf3fs::mgmtd
