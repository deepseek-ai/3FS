#include "meta/store/FileSession.h"

#include <algorithm>
#include <cassert>
#include <optional>
#include <vector>

#include "common/kv/ITransaction.h"
#include "common/kv/KeyPrefix.h"
#include "common/serde/Serde.h"
#include "common/utils/Coroutine.h"
#include "common/utils/Result.h"
#include "common/utils/SerDeser.h"
#include "fbs/meta/Common.h"
#include "meta/store/Inode.h"

// todo: move ito meta/utils
#define FMT_KEY(key) fmt::join((const uint8_t *)key.data(), (const uint8_t *)key.data() + key.size(), ",")

namespace hf3fs::meta::server {

namespace {

struct SessionByInode {
  static constexpr auto keyPrefix = kv::KeyPrefix::InodeSession;

  static std::string prefixOf(const InodeId inodeId) { return Serializer::serRawArgs(keyPrefix, inodeId.packKey()); }
  static std::string packKey(InodeId inodeId, Uuid sessionId) {
    return Serializer::serRawArgs(keyPrefix, inodeId.packKey(), sessionId);
  }
  static std::pair<InodeId, Uuid> unpackKey(std::string_view key) {
    kv::KeyPrefix prefix;
    InodeId::Key inodeId;
    Uuid sessionId;
    auto result = Deserializer::deserRawArgs(key, prefix, inodeId, sessionId);
    XLOGF_IF(DFATAL, result.hasError(), "Failed to unpack key {:02x}, err {}", FMT_KEY(key), result.error());
    XLOGF_IF(DFATAL,
             prefix != keyPrefix,
             "SessionByInode prefix not match {} != {}",
             (uint32_t)prefix,
             (uint32_t)keyPrefix);
    return {InodeId::unpackKey(inodeId), sessionId};
  }

  static Result<FileSession> unpack(std::string_view key, std::string_view value) {
    auto [inodeId, sessionId] = unpackKey(key);
    FileSession session;
    RETURN_ON_ERROR(serde::deserialize(session, value));
    if (session.inodeId != inodeId || session.sessionId != sessionId) {
      XLOGF(DFATAL,
            "SessionByInode KV not match, key {} -> {} {}, value {}",
            FMT_KEY(key),
            inodeId,
            sessionId,
            session);
      return makeError(StatusCode::kDataCorruption);
    }
    return session;
  }
};

// struct SessionByClient {
//   static constexpr auto keyPrefix = kv::KeyPrefix::ClientSession;
//   static std::string prefixOf(const Uuid &clientId) { return Serializer::serRawArgs(keyPrefix, clientId); }
//   static std::string packKey(const Uuid &clientId, const Uuid &sessionId) {
//     return Serializer::serRawArgs(keyPrefix, clientId, sessionId);
//   }
//   static std::pair<Uuid, Uuid> unpackKey(std::string_view key) {
//     kv::KeyPrefix prefix;
//     Uuid clientId;
//     Uuid sessionId;
//     auto result = Deserializer::deserRawArgs(key, prefix, clientId, sessionId);
//     XLOGF_IF(DFATAL, result.hasError(), "Failed to unpack key {:02x}, err {}", FMT_KEY(key), result.error());
//     XLOGF_IF(DFATAL,
//              prefix != keyPrefix,
//              "SessionByInode prefix not match {} != {}",
//              (uint32_t)prefix,
//              (uint32_t)keyPrefix);
//     return {clientId, sessionId};
//   }
//   static Result<FileSession> unpack(std::string_view key, std::string_view value) {
//     auto [clientId, sessionId] = unpackKey(key);
//     FileSession session;
//     RETURN_ON_ERROR(serde::deserialize(session, value));
//     if (session.clientId.uuid != clientId || session.sessionId != sessionId) {
//       XLOGF(DFATAL,
//             "SessionByClient KV not match, key {} -> {} {}, value {}",
//             FMT_KEY(key),
//             clientId,
//             sessionId,
//             session);
//       return makeError(StatusCode::kDataCorruption);
//     }
//     return session;
//   }
// };

template <typename SessionType, typename Id>
CoTryTask<std::vector<FileSession>> listSessions(IReadOnlyTransaction &txn, Id id, bool snapshot, size_t limit) {
  auto prefix = SessionType::prefixOf(id);
  auto unpack = SessionType::unpack;
  auto options = kv::TransactionHelper::ListByPrefixOptions().withSnapshot(snapshot).withLimit(limit);
  co_return co_await kv::TransactionHelper::listByPrefix<FileSession>(txn, prefix, options, unpack);
}

// Callers continue after the last returned session, so an empty page must end the range.
Result<FileSession::ScanResult> toScanResult(IReadOnlyTransaction::GetRangeResult result) {
  if (result.kvs.empty() && result.hasMore) {
    return makeError(StatusCode::kDataCorruption, "empty session page has more results");
  }
  FileSession::ScanResult page;
  page.hasMore = result.hasMore;
  page.sessions.reserve(result.kvs.size());
  for (auto &[key, value] : result.kvs) {
    auto session = SessionByInode::unpack(key, value);
    RETURN_ON_ERROR(session);
    page.sessions.push_back(std::move(*session));
  }
  return page;
}

template <typename SessionType, typename Id>
CoTryTask<std::optional<FileSession>> loadSession(IReadOnlyTransaction &txn, Id id, Uuid sessionId) {
  XLOGF(DBG, "Load session {}, {}", id, sessionId);
  auto key = SessionType::packKey(id, sessionId);
  auto value = co_await txn.get(key);
  CO_RETURN_ON_ERROR(value);
  if (value->has_value()) {
    auto result = SessionType::unpack(key, **value);
    CO_RETURN_ON_ERROR(result);
    XLOGF(DBG, "Load session found {}", *result);
    co_return result;
  }
  co_return std::nullopt;
}

}  // namespace

/** FileSession */
std::string FileSession::paddingPrefix(size_t shard) {
  XLOGF_IF(FATAL, shard >= kShard, "Invalid padding shard {} (must be < {})", shard, kShard);
  // Strictly between UUID zero (the preceding shard's end) and UUID max
  // (this shard's scan start), including shard 0 and shard 255.
  return prefix(InodeId(shard)) + "\x01padding/";
}

std::string FileSession::paddingKey(size_t shard, uint32_t index) {
  auto key = paddingPrefix(shard);
  for (int shift = 24; shift >= 0; shift -= 8) key.push_back(static_cast<char>(index >> shift));
  return key;
}

std::string FileSession::prefix(InodeId inodeId) { return SessionByInode::prefixOf(inodeId); }

std::string FileSession::packKey(InodeId inodeId, Uuid sessionId) {
  return SessionByInode::packKey(inodeId, sessionId);
}

Result<std::pair<InodeId, Uuid>> FileSession::unpackByInodeKey(std::string_view key) {
  return SessionByInode::unpackKey(key);
}

CoTryTask<std::optional<FileSession>> FileSession::load(IReadOnlyTransaction &txn, InodeId inodeId, Uuid session) {
  return loadSession<SessionByInode, InodeId>(txn, inodeId, session);
}

CoTryTask<std::vector<FileSession>> FileSession::list(IReadOnlyTransaction &txn,
                                                      InodeId inodeId,
                                                      bool snapshot,
                                                      size_t limit) {
  return listSessions<SessionByInode>(txn, inodeId, snapshot, limit);
}

CoTryTask<std::optional<FileSession>> FileSession::checkExists(IReadWriteTransaction &txn, const InodeId inodeId) {
  auto exists = co_await snapshotCheckExists(dynamic_cast<IReadOnlyTransaction &>(txn), inodeId);
  CO_RETURN_ON_ERROR(exists);

  if (!exists->has_value()) {
    // Protect the absence of sessions against a writable open that commits first.
    auto prefix = SessionByInode::prefixOf(inodeId);
    auto end = kv::TransactionHelper::prefixListEndKey(prefix);
    CO_RETURN_ON_ERROR(co_await txn.addReadConflictRange(kv::TransactionHelper::keyAfter(prefix), end));
  }

  co_return exists;
}

CoTryTask<std::optional<FileSession>> FileSession::snapshotCheckExists(IReadOnlyTransaction &txn,
                                                                       const InodeId inodeId) {
  auto prefix = SessionByInode::prefixOf(inodeId);
  auto end = kv::TransactionHelper::prefixListEndKey(prefix);
  auto result = co_await txn.snapshotGetRange({prefix, false}, {end, false}, 1);
  CO_RETURN_ON_ERROR(result);

  XLOGF(DBG, "Check session for inodeId {}, cnt {} hasMore {}", inodeId, result->kvs.size(), result->hasMore);

  while (result->kvs.empty() && result->hasMore) {
    result = co_await txn.snapshotGetRange({prefix, false}, {end, false}, 1);
    CO_RETURN_ON_ERROR(result);
    XLOGF(DBG, "Check session for inodeId {}, cnt {} hasMore {}", inodeId, result->kvs.size(), result->hasMore);
  }

  if (!result->kvs.empty()) {
    auto &kv = result->kvs.at(0);
    co_return SessionByInode::unpack(kv.key, kv.value);
  }

  co_return std::nullopt;
}

CoTryTask<void> FileSession::removeAll(IReadWriteTransaction &txn, InodeId inodeId) {
  /* todo: may be can't remove all sessions in 1 transactions */
  XLOGF(DBG, "SessionManager remove all sessions for {}", inodeId);
  auto sessions = co_await list(txn, inodeId, false);
  CO_RETURN_ON_ERROR(sessions);
  for (const auto &session : *sessions) {
    CO_RETURN_ON_ERROR(co_await session.remove(txn));
  }
  XLOGF_IF(DBG, !sessions->empty(), "SessionManager remove {} sessions of inodeId {}.", sessions->size(), inodeId);
  co_return Void{};
}

CoTryTask<std::optional<FileSession>> FileSession::onlyWriter(IReadOnlyTransaction &txn, InodeId inodeId) {
  auto sessions = co_await list(txn, inodeId, false /* snapshot */, 2);
  CO_RETURN_ON_ERROR(sessions);
  if (sessions->size() != 1) co_return std::nullopt;
  co_return std::move(sessions->front());
}

CoTryTask<bool> FileSession::storeForOpen(IReadWriteTransaction &txn, Inode &inode, bool grant) const {
  assert(inode.id == inodeId && inode.isFile());
  // Even an open that sees no credential must conflict with a concurrent open
  // that installs one; snapshot reads alone cannot protect a delayed open.
  CO_RETURN_ON_ERROR(co_await inode.addIntoReadConflict(txn));
  std::optional<Uuid> token;
  if (grant) {
    auto sessions = co_await list(txn, inodeId, false /* snapshot */, 1);
    CO_RETURN_ON_ERROR(sessions);
    // Require a fresh session: other handles of a reopened one may be writing.
    if (sessions->empty()) token = Uuid::random();
  }
  CO_RETURN_ON_ERROR(co_await store(txn));
  auto &current = inode.asFile().exclusiveWriteToken;
  const bool dirty = current != token;
  current = token;
  co_return dirty;
}

CoTryTask<void> FileSession::store(IReadWriteTransaction &txn) const {
  XLOGF(DBG, "Store session {}", *this);

  // TODO: what if two client generate the same sessionId? should we check its existence at first?
  auto value = serde::serialize(*this);
  auto keyByInode = SessionByInode::packKey(inodeId, sessionId);
  CO_RETURN_ON_ERROR(co_await txn.set(keyByInode, value));
  // auto keyByClient = SessionByClient::packKey(clientId.uuid, sessionId);
  // CO_RETURN_ON_ERROR(co_await txn.set(keyByClient, value));
  co_return Void{};
}

CoTryTask<void> FileSession::remove(IReadWriteTransaction &txn) const {
  XLOGF(DBG, "Remove session {}", *this);

  auto keyByInode = SessionByInode::packKey(inodeId, sessionId);
  CO_RETURN_ON_ERROR(co_await txn.clear(keyByInode));
  // auto keyByClient = SessionByClient::packKey(clientId.uuid, sessionId);
  // CO_RETURN_ON_ERROR(co_await txn.clear(keyByClient));

  co_return Void{};
}

CoTryTask<FileSession::ScanResult> FileSession::scanPage(IReadOnlyTransaction &txn,
                                                         size_t shard,
                                                         std::optional<FileSession> prev,
                                                         size_t limit) {
  if (shard >= kShard) {
    co_return ScanResult{};
  }

  auto beginKey = SessionByInode::packKey(InodeId(shard), Uuid::max());
  if (prev) {
    auto prevKey = SessionByInode::packKey(prev->inodeId, prev->sessionId);
    beginKey = std::max(beginKey, prevKey);
  }
  auto endKey = SessionByInode::packKey(InodeId(shard + 1), Uuid::zero());
  if (shard + 1 >= kShard) {
    endKey = SessionByInode::packKey(InodeId(~0ULL), Uuid::zero());
  }
  if (beginKey >= endKey) {
    co_return ScanResult{};
  }

  auto result = co_await txn.getRange({beginKey, false}, {endKey, false}, static_cast<int32_t>(limit));
  CO_RETURN_ON_ERROR(result);
  co_return toScanResult(std::move(*result));
}

CoTryTask<FileSession::ScanResult> FileSession::listPrunePage(IReadOnlyTransaction &txn,
                                                              std::optional<Uuid> prev,
                                                              size_t limit) {
  auto prefix = SessionByInode::prefixOf(InodeId(-1));
  auto endKey = kv::TransactionHelper::prefixListEndKey(prefix);
  // KeySelector holds a string_view, so the begin key must outlive the read.
  auto beginKey = prev ? SessionByInode::packKey(InodeId(-1), *prev) : prefix;
  IReadOnlyTransaction::KeySelector begin(beginKey, /*inclusive=*/!prev.has_value());
  IReadOnlyTransaction::KeySelector end(endKey, false);
  auto result = co_await txn.snapshotGetRange(begin, end, static_cast<int32_t>(limit));
  CO_RETURN_ON_ERROR(result);
  co_return toScanResult(std::move(*result));
}

// std::string FileSession::prefix(Uuid clientId) { return SessionByClient::prefixOf(clientId); }
//
// std::string FileSession::packKey(Uuid clientId, Uuid sessionId) {
//   return SessionByClient::packKey(clientId, sessionId);
// }
//
// Result<std::pair<Uuid, Uuid>> FileSession::unpackByClientKey(std::string_view key) {
//   return SessionByClient::unpackKey(key);
// }
//
// CoTryTask<std::optional<FileSession>> FileSession::load(IReadOnlyTransaction &txn, ClientId clientId, Uuid session) {
//   co_return co_await loadSession<SessionByClient, Uuid>(txn, clientId.uuid, session);
// }
//
// CoTryTask<std::vector<FileSession>> FileSession::list(IReadOnlyTransaction &txn, Uuid clientId, bool snapshot) {
//   co_return co_await listSessions<SessionByClient>(txn, clientId, snapshot);
// }

}  // namespace hf3fs::meta::server
