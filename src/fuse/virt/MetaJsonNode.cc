#include "MetaJsonNode.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <fcntl.h>
#include <folly/ScopeGuard.h>
#include <folly/experimental/coro/Mutex.h>

#include "fbs/meta/Service.h"
#include "lib/api/fuse.h"

namespace hf3fs::fuse {
namespace {
enum class HandleMode : uint8_t { kNone = 0, kInline = 1, kSession = 2 };
}  // namespace

struct MetaJsonNode::State {
  Execute execute;
  size_t maxSessions;
  size_t maxTotalBytes;
  std::atomic<size_t> sessions{0};
  std::atomic<size_t> totalBytes{0};
  State(Execute fn, size_t maxSessions, size_t maxTotalBytes)
      : execute(std::move(fn)),
        maxSessions(maxSessions),
        maxTotalBytes(maxTotalBytes) {}

  bool tryAcquireSlot() {
    auto count = sessions.load();
    do {
      if (count >= maxSessions) return false;
    } while (!sessions.compare_exchange_weak(count, count + 1));
    return true;
  }

  bool tryReserveBytes(size_t delta) {
    if (delta == 0) return true;
    auto used = totalBytes.load();
    do {
      if (delta > maxTotalBytes || used > maxTotalBytes - delta) return false;
    } while (!totalBytes.compare_exchange_weak(used, used + delta));
    return true;
  }

  void releaseBytes(size_t delta) {
    if (delta) totalBytes.fetch_sub(delta);
  }
};

struct MetaJsonNode::Session : VirtFileHandle {
  std::shared_ptr<State> state;
  meta::UserInfo user;
  bool readOnly = false;
  std::atomic<HandleMode> mode{HandleMode::kNone};
  folly::coro::Mutex mutex;
  bool hasSlot = false;
  size_t accountedBytes = 0;
  std::string bytes;
  bool sealed = false;
  std::optional<Status> error;

  Session(std::shared_ptr<State> state, const meta::UserInfo &user, bool readOnly)
      : state(std::move(state)),
        user(user),
        readOnly(readOnly),
        mode(readOnly ? HandleMode::kInline : HandleMode::kNone) {}
  ~Session() override {
    releaseBuffer();
    releaseSlot();
  }

  void releaseBuffer() {
    std::string().swap(bytes);
    state->releaseBytes(accountedBytes);
    accountedBytes = 0;
  }

  void releaseSlot() {
    if (hasSlot) {
      --state->sessions;
      hasSlot = false;
    }
  }

  void fail(Status status) {
    sealed = true;
    error = std::move(status);
    releaseBuffer();
    releaseSlot();
  }
};

MetaJsonNode::MetaJsonNode(Execute execute, size_t maxSessions, size_t maxTotalBytes)
    : state_(std::make_shared<State>(std::move(execute), maxSessions, maxTotalBytes)) {}

Result<Void> MetaJsonNode::enterInline(VirtFileHandle &fh) const {
  auto &session = static_cast<Session &>(fh);
  auto expected = HandleMode::kNone;
  if (session.mode.compare_exchange_strong(expected, HandleMode::kInline) || expected == HandleMode::kInline) {
    return Void{};
  }
  return makeError(StatusCode::kInvalidArg, "meta-json handle is already a write/read session");
}

CoTryTask<VirtAttrs> MetaJsonNode::getattr(meta::InodeId ino, const meta::UserInfo &ui) {
  if (ino != meta::InodeId::metaJson()) co_return co_await VirtNode::getattr(ino, ui);
  VirtAttrs attrs;
  attrs.id = ino;
  attrs.mode = S_IFREG | 0666;
  // Responses are per open, so inode stat never exposes a session's size.
  co_return attrs;
}

CoTryTask<std::unique_ptr<VirtFileHandle>> MetaJsonNode::open(meta::InodeId ino, int flags, const meta::UserInfo &ui) {
  if (ino != meta::InodeId::metaJson()) co_return makeError(MetaCode::kNotFound);
  const int accMode = flags & O_ACCMODE;
  if ((accMode != O_RDWR && accMode != O_RDONLY) ||
      (flags & (O_TRUNC | O_APPEND | O_CREAT | O_EXCL | O_SYNC | O_DSYNC))) {
    co_return makeError(StatusCode::kInvalidArg, "meta-json requires O_RDONLY or O_RDWR without extra open flags");
  }
  std::unique_ptr<VirtFileHandle> session = std::make_unique<Session>(state_, ui, accMode == O_RDONLY);
  // VirtFileHandle defaults force direct_io, no cache and serialized writes.
  co_return session;
}

CoTryTask<uint64_t> MetaJsonNode::write(VirtFileHandle &fh,
                                        uint64_t off,
                                        const uint8_t *data,
                                        uint64_t len,
                                        storage::client::IOBuffer *,
                                        uint64_t) {
  auto &session = static_cast<Session &>(fh);
  auto lock = co_await session.mutex.co_scoped_lock();
  if (session.readOnly) co_return makeError(MetaCode::kNoPermission, "meta-json handle is read-only");
  if (session.mode.load() == HandleMode::kInline) {
    co_return makeError(StatusCode::kInvalidArg, "meta-json handle is inline-only");
  }
  if (session.sealed) co_return makeError(MetaCode::kNoPermission, "meta-json session is sealed");
  if (!session.hasSlot) {
    if (!session.state->tryAcquireSlot()) {
      co_return makeError(ClientAgentCode::kTooManyOpenFiles, "too many meta-json sessions");
    }
    auto expected = HandleMode::kNone;
    if (!session.mode.compare_exchange_strong(expected, HandleMode::kSession) && expected != HandleMode::kSession) {
      --session.state->sessions;
      co_return makeError(StatusCode::kInvalidArg, "meta-json handle is inline-only");
    }
    session.hasSlot = true;
  }
  if (off != session.bytes.size()) {
    session.fail(Status(StatusCode::kInvalidArg, "meta-json writes must be contiguous"));
    co_return makeError(*session.error);
  }
  if (len > meta::JsonReq::kMaxRequestSize - session.bytes.size()) {
    // A partial oversized command must never be submitted by a later submit ioctl.
    session.fail(Status(MetaCode::kFileTooLarge, "meta-json request exceeds 16 MiB"));
    co_return makeError(*session.error);
  }
  if (len) {
    if (!session.state->tryReserveBytes(len)) {
      session.fail(Status(StatusCode::kNotEnoughMemory, "meta-json memory budget exceeded"));
      co_return makeError(*session.error);
    }
    session.accountedBytes += len;
    session.bytes.append(reinterpret_cast<const char *>(data), len);
  }
  co_return len;
}

CoTryTask<void> MetaJsonNode::sync(VirtFileHandle &, bool isFsync, uint64_t) {
  // Never expose an RPC error through FUSE_FSYNC: ENOSYS would disable fsync
  // for the whole connection. FLUSH/close also never submits or replays errors.
  if (isFsync) co_return makeError(StatusCode::kNotSupported, "submit meta-json with its zero-capacity ioctl");
  co_return Void{};
}

CoTryTask<void> MetaJsonNode::ioctl(VirtFileHandle &fh, unsigned int cmd, std::span<const char> input) {
  if (!lib::fuse::isHf3fsIocMetaJson(cmd)) co_return makeError(StatusCode::kNotSupported);
  if (_IOC_SIZE(cmd) != 0 || !input.empty()) {
    co_return makeError(StatusCode::kInvalidArg, "command-file submission takes no inline buffer");
  }
  auto &session = static_cast<Session &>(fh);
  auto lock = co_await session.mutex.co_scoped_lock();
  auto expected = HandleMode::kNone;
  if (session.readOnly ||
      (!session.mode.compare_exchange_strong(expected, HandleMode::kSession) && expected != HandleMode::kSession)) {
    co_return makeError(StatusCode::kInvalidArg, "meta-json handle is inline-only; cannot submit session");
  }
  if (!session.sealed) {
    if (session.bytes.empty()) {
      session.fail(Status(StatusCode::kInvalidArg, "empty meta-json request"));
      co_return makeError(*session.error);
    }
    session.sealed = true;
    // Keep an uncertain failure even if dispatch throws or is cancelled. No
    // later submit ioctl may send this command again (dup/fork share this handle).
    session.error = Status(StatusCode::kIOError, "meta-json dispatch interrupted; outcome unknown");
    try {
      auto result = co_await session.state->execute(session.user, std::move(session.bytes));
      if (result.hasError()) {
        session.fail(result.error());
      } else if (result->size() > meta::JsonReq::kMaxResponseSize) {
        session.fail(Status(MetaCode::kFileTooLarge, "meta-json response exceeds 16 MiB"));
      } else {
        if (result->size() > session.accountedBytes) {
          const size_t extra = result->size() - session.accountedBytes;
          if (!session.state->tryReserveBytes(extra)) {
            session.fail(Status(StatusCode::kNotEnoughMemory, "meta-json memory budget exceeded"));
          } else {
            session.accountedBytes += extra;
            session.bytes = std::move(*result);
            session.error.reset();
          }
        } else {
          session.state->releaseBytes(session.accountedBytes - result->size());
          session.accountedBytes = result->size();
          session.bytes = std::move(*result);
          session.error.reset();
        }
      }
    } catch (const std::exception &) {
      session.fail(*session.error);
    }
  }
  if (session.error) co_return makeError(*session.error);
  co_return Void{};
}

CoTryTask<uint64_t> MetaJsonNode::read(VirtFileHandle &fh,
                                       uint64_t off,
                                       uint8_t *data,
                                       uint64_t len,
                                       storage::client::IOBuffer *) {
  auto &session = static_cast<Session &>(fh);
  auto lock = co_await session.mutex.co_scoped_lock();
  if (session.readOnly || session.mode.load() == HandleMode::kInline) {
    co_return makeError(StatusCode::kInvalidArg, "meta-json handle is inline-only; cannot read session");
  }
  if (!session.sealed)
    co_return makeError(StatusCode::kInvalidArg, "submit meta-json with ioctl before reading the response");
  if (session.error) co_return makeError(*session.error);
  auto count = off >= session.bytes.size() ? 0 : std::min<uint64_t>(len, session.bytes.size() - off);
  if (count) std::memcpy(data, session.bytes.data() + off, count);
  co_return count;
}
}  // namespace hf3fs::fuse
