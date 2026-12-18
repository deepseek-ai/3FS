#pragma once

#include <folly/logging/xlog.h>
#include <optional>
#include <utility>

#include "common/utils/Coroutine.h"
#include "fbs/meta/Service.h"
#include "meta/store/DirEntry.h"
#include "meta/store/FileSession.h"
#include "meta/store/Inode.h"

namespace hf3fs::meta::server {

inline bool isCreateReplay(const DirEntry &entry, const CreateReq &req) {
  return entry.isFile() && entry.uuid != Uuid::zero() && entry.uuid == req.uuid;
}

// Trusted clients generate a fresh UUID per logical create and preserve the
// request semantics when retrying. A matching UUID recovers that creation,
// including its original access despite restrictive file mode bits.
// Call after the type, parent, capability and file-state checks.
// Replay must not open or truncate the file again.
// A writable retry keeps the writer credential only if its session is still the
// only write session, as when the original response was lost. It never registers
// the session again. A sessionless writable retry revokes a credential granted since,
// as its original open did. The caller persists any change.
inline CoTryTask<bool> prepareCreateReplay(IReadWriteTransaction &txn, Inode &inode, const CreateReq &req) {
  XLOGF(DBG, "Replay committed create {}, inode {}", req.uuid, inode.id);
  if (req.flags.accessType() == AccessType::READ) co_return false;
  CO_RETURN_ON_ERROR(co_await inode.addIntoReadConflict(txn));
  auto &token = inode.asFile().exclusiveWriteToken;
  if (!token) co_return false;
  if (!req.session) {
    token.reset();
    co_return true;
  }
  auto only = co_await FileSession::onlyWriter(txn, inode.id);
  CO_RETURN_ON_ERROR(only);
  if (*only && (*only)->sessionId == req.session->session) co_return false;
  token.reset();
  co_return true;
}

}  // namespace hf3fs::meta::server
