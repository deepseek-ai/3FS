#pragma once

#include <folly/Try.h>
#include <folly/experimental/coro/Baton.h>
#include <functional>
#include <memory>
#include <unordered_map>

#include "common/utils/Coroutine.h"
#include "common/utils/Shards.h"
#include "fbs/meta/Service.h"

namespace hf3fs::meta::client {

// Coalesce only reads whose callers arrived BEFORE the shared read starts.
// Joining an already-issued read is unsafe: another client could have completed
// a write after that read's snapshot, but before the new caller arrived.
// The owner must outlive all calls, just like MetaClient itself.
class StatCoalescer {
 public:
  using Read = std::function<CoTryTask<Inode>(StatReq &)>;
  CoTryTask<Inode> stat(StatReq request, Read read);

 private:
  struct Key {
    UserInfo user;
    PathAt path;
    AtFlags flags;
    bool operator==(const Key &other) const { return user == other.user && path == other.path && flags == other.flags; }
  };
  struct Hash {
    size_t operator()(const Key &key) const;
  };
  struct Batch {
    folly::coro::Baton done;
    folly::Try<Result<Inode>> result;
  };
  struct State {
    std::shared_ptr<Batch> active;
    std::shared_ptr<Batch> pending;
  };
  using Map = std::unordered_map<Key, State, Hash>;
  Shards<Map, 32> shards_;

  CoTryTask<Inode> run(StatReq request, Read read);
};

}  // namespace hf3fs::meta::client
