#pragma once

#include <cstring>
#include <utility>

#include "client/kvcache/KvCacheClient.h"
#include "client/kvcache/lib/IoBufHandle.h"

namespace hf3fs::kvcache::lib {

// ---- helper: SmallBytesKey → std::string ----

inline std::string toStdString(const SmallBytesKey &b) {
  return std::string(reinterpret_cast<const char *>(b.data()), b.size());
}

// ---- internal hf3fs::Status → lib::Status ----

inline Status toLibStatus(const hf3fs::Status &s) {
  return Status{.code_ = static_cast<int32_t>(s.code()), .message = std::string(s.message())};
}

// ---- lib → internal (toInnerType) ----

inline hf3fs::kvcache::KvBlobKey toInnerType(const BlobKey &k) {
  return hf3fs::kvcache::KvBlobKey(toStdString(k.key), toStdString(k.root), k.depth);
}

// For check (metadata-only), no buffer needed.
inline hf3fs::kvcache::KvBlobReadReq toCheckReq(const BlobKey &k) {
  hf3fs::kvcache::KvBlobReadReq req;
  req.key = toInnerType(k);
  return req;
}

inline hf3fs::kvcache::KvBlobReadReq toInnerType(ReadRequest &req) {
  // Note: the underlying gets the length from CR, so the request doesn't carry it.
  // buf may be absent — a zero-length blob has no data to read into.
  return hf3fs::kvcache::KvBlobReadReq(toInnerType(req.key), req.buf ? req.buf->rdmaBuf : net::RDMABuf{});
}

inline hf3fs::kvcache::KvBlobUpdate toInnerType(WriteRequest &req) {
  std::optional<hf3fs::kvcache::KvBlobKey> parentKey;
  if (req.parentKey) {
    parentKey = toInnerType(*req.parentKey);
  }
  // buf may be absent — a zero-length blob is stored as MetaChunk only and needs no data buffer.
  return hf3fs::kvcache::KvBlobUpdate(toInnerType(req.key),
                                      req.buf ? req.buf->rdmaBuf : net::RDMABuf{},
                                      req.dataLength,
                                      std::move(parentKey),
                                      hf3fs::TagsMap(req.userAttrs));
}

// ---- internal → lib (toLibType) ----

inline BlobMeta toLibType(hf3fs::kvcache::KvCacheBlobMeta &&m) {
  return BlobMeta{
      .createTime = static_cast<uint64_t>(m.createTime.toMicroseconds()),
      .parentKey = std::move(m.parentKey),
      // Steal the flat backing vector of the deserialized tags — no copy.
      .userAttrs = std::move(m.userAttrs.items),
  };
}

inline ReadResponse toLibType(hf3fs::kvcache::KvBlobReadRsp &&rsp) {
  auto dataLength = rsp.meta.length;
  return ReadResponse{
      .meta = toLibType(std::move(rsp.meta)),
      .dataLength = dataLength,
  };
}

}  // namespace hf3fs::kvcache::lib
