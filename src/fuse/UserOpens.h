#pragma once

#include <algorithm>
#include <fcntl.h>
#include <folly/Synchronized.h>
#include <folly/small_vector.h>
#include <memory>

#include "fbs/meta/Common.h"

namespace hf3fs::fuse {

// The opens of one file through this mount, by user. A usrbio ring names its files by inode id
// rather than through a file descriptor, so the kernel checks nothing for it: IoRing::process()
// asks here whether the ring's user holds the file open for the IO.
class UserOpens {
 public:
  // Counts an open with `flags` by `uid` until the returned guard, which must not outlive this,
  // is destroyed.
  std::shared_ptr<void> open(meta::Uid uid, int flags) {
    count(uid, flags, 1);
    return std::shared_ptr<void>(nullptr, [this, uid, flags](void *) { count(uid, flags, -1); });
  }

  // Whether `uid` holds an open that reads (or else writes) the file.
  bool allows(meta::Uid uid, bool read) const {
    auto opens = opens_.rlock();
    auto it = std::find_if(opens->begin(), opens->end(), [&](const Open &open) { return open.uid == uid; });
    return it != opens->end() && (read ? it->readers : it->writers) > 0;
  }

 private:
  struct Open {
    meta::Uid uid;
    int readers = 0;
    int writers = 0;
  };

  void count(meta::Uid uid, int flags, int n) {
    const auto access = flags & O_ACCMODE;
    auto opens = opens_.wlock();
    auto it = std::find_if(opens->begin(), opens->end(), [&](const Open &open) { return open.uid == uid; });
    if (it == opens->end()) it = opens->insert(it, Open{uid});
    if (access == O_RDONLY || access == O_RDWR) it->readers += n;
    if (access == O_WRONLY || access == O_RDWR) it->writers += n;
    if (!it->readers && !it->writers) opens->erase(it);
  }

  folly::Synchronized<folly::small_vector<Open, 1>> opens_;
};

}  // namespace hf3fs::fuse
