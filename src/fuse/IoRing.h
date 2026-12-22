#pragma once

#include <algorithm>
#include <cstdint>
#include <folly/ScopeGuard.h>
#include <folly/container/F14Set.h>
#include <folly/small_vector.h>
#include <memory>
#include <optional>
#include <semaphore.h>
#include <type_traits>
#include <utility>
#include <vector>

#include "DirectRead.h"
#include "IoRingPoll.h"
#include "IovTable.h"
#include "UserConfig.h"
#include "client/storage/StorageClient.h"
#include "common/utils/AtomicSharedPtrTable.h"
#include "common/utils/Coroutine.h"
#include "common/utils/UtcTime.h"
#include "common/utils/Uuid.h"
#include "fbs/meta/Schema.h"
#include "lib/api/hf3fs_fuse_io.h"
#include "lib/common/Shm.h"

namespace hf3fs::fuse {
struct RcInode;
struct InodeWithTime;
struct IoArgs {
  uint8_t bufId[16];
  size_t bufOff;

  uint64_t fileIid;
  size_t fileOff;

  uint64_t ioLen;

  void *userdata;

  void setSubmit(bool submit) {
    if (submit) {
      ioLen |= (1ULL << 63);
    } else {
      ioLen &= ~(1ULL << 63);
    }
  }
  bool getSubmit() const { return (ioLen >> 63) & 1; }
  uint64_t getIoLen() const { return ioLen & ((1ULL << 63) - 1); }
};

struct IoSqe {
  int32_t index;
  void *userdata;
};

struct IoCqe {
  int32_t index;
  int32_t reserved;
  int64_t result;
  void *userdata;
};

class IoRing;

struct IoRingJob {
  using Sqes = folly::small_vector<IoSqe, 4>;

  IoRingJob() = default;
  IoRingJob(const IoRingJob &) = delete;
  IoRingJob &operator=(const IoRingJob &) = delete;
  IoRingJob(IoRingJob &&) = default;
  IoRingJob &operator=(IoRingJob &&) = default;

  int size() const { return static_cast<int>(sqes.size()); }

  std::shared_ptr<IoRing> ior;
  uint64_t id = 0;
  int sqeProcTail = 0;
  Sqes sqes;
  SteadyClock::time_point createTime = SteadyClock::now();
};

// Owned by one worker coroutine, never by a ring or an executor thread.
struct IoRingProcessState {
  static constexpr size_t kMaxRetainedIos = 1024;

  struct PiovArgs {
    size_t idx;
    off_t off;
    size_t len;
    storage::client::IOBuffer *memh;
  };

  auto clearOnExit() {
    return folly::makeGuard([this] { clear(); });
  }

  const storage::client::ReadOptions &prepareReadOptions(const storage::client::ReadOptions &source,
                                                         bool allowReadUncommitted) {
    // Assignment preserves the per-instance TLS caches. This worker owns the
    // snapshot until its awaited IO finishes, even when it resumes on another thread.
    readOptions_ = source;
    if (allowReadUncommitted) readOptions_.set_allowReadUncommitted(true);
    return readOptions_;
  }

  void addDistinctIds(uint64_t file, const Uuid &buf) {
    if (distinctFiles.empty() || lastFile_ != file) {
      distinctFiles.insert(file);
      lastFile_ = file;
    }
    if (distinctBufs.empty() || lastBuf_ != buf) {
      distinctBufs.insert(buf);
      lastBuf_ = buf;
    }
  }

  std::pair<size_t, size_t> distinctCounts() const { return {distinctFiles.size(), distinctBufs.size()}; }

  // The job's IO args, copied out of the ring once: the client can change the ring at any time.
  std::vector<IoArgs> ioArgs;
  std::vector<ssize_t> res;
  std::vector<std::shared_ptr<RcInode>> inodes;
  std::vector<Result<lib::ShmBufForIO>> bufs;
  // Empty where preparation failed before the write could be submitted.
  std::vector<WriteTicket> writeTickets;
  std::vector<std::shared_ptr<InodeWithTime>> inodeWithTimes;
  std::vector<PiovArgs> piovArgsVec;
  std::vector<PiovArgs> piovArgsRetry;
  std::vector<bool> hasChunkNotFound;
  // Direct reads: each one's sample, the reads of the first pass, and those read again under the IO gate.
  std::vector<DirectReadSample> readSamples;
  std::vector<PiovArgs> readArgs;
  std::vector<PiovArgs> slowReads;
  folly::F14FastSet<uint64_t> distinctFiles;
  folly::F14FastSet<Uuid> distinctBufs;

 private:
  storage::client::ReadOptions readOptions_;
  uint64_t lastFile_ = 0;
  Uuid lastBuf_ = Uuid::zero();

  void clear() {
    auto release = [](auto &v) {
      // Release request-owned references even while this worker is idle. Large
      // batches are accepted, but must not permanently grow every worker's cache.
      v.clear();
      if (v.capacity() > kMaxRetainedIos) {
        std::decay_t<decltype(v)>().swap(v);
      }
    };
    // Tickets point into the inodes.
    release(writeTickets);
    release(ioArgs);
    release(res);
    release(inodes);
    release(bufs);
    release(inodeWithTimes);
    release(piovArgsVec);
    release(piovArgsRetry);
    release(hasChunkNotFound);
    release(readSamples);
    release(readArgs);
    release(slowReads);
    auto releaseIds = [](auto &ids) {
      ids.clear();
      if (ids.bucket_count() > kMaxRetainedIos) {
        std::decay_t<decltype(ids)>().swap(ids);
      }
    };
    releaseIds(distinctFiles);
    releaseIds(distinctBufs);
  }
};

// we allow multiple io workers to process the same ioring, but different ranges
// so 1 ioring can be used to submit ios processed in parallel
// howoever, we don't allow multiple threads to prepare ios in the same ioring
// or batches may be mixed and things may get ugly
class IoRing : public std::enable_shared_from_this<IoRing> {
 public:
  static int ringMarkerSize() {
    auto n = std::atomic_ref<int32_t>::required_alignment;
    return (4 + n - 1) / n * n;
  }
  // allocate 1 more slot for queue emptiness/fullness checking
  static int ioRingEntries(size_t bufSize) {
    auto n = ringMarkerSize();
    // too small for even one usable entry, also keeps the subtraction below from wrapping
    if (bufSize < bytesRequired(1)) {
      return 0;
    }
    // n * 4 for sqe/cqe head/tail markers
    return (int)std::min((size_t)std::numeric_limits<int>::max(),
                         (bufSize - 4096 - n * 4 - sizeof(sem_t)) / (sizeof(IoArgs) + sizeof(IoCqe) + sizeof(IoSqe))) -
           1;
  }
  static size_t bytesRequired(int entries) {
    auto n = ringMarkerSize();
    // n * 4 for sqe/cqe head/tail markers
    return n * 4 + sizeof(sem_t) + (sizeof(IoArgs) + sizeof(IoCqe) + sizeof(IoSqe)) * ((size_t)entries + 1) + 4096;
  }

 public:
  using std::enable_shared_from_this<IoRing>::shared_from_this;

  // the shm arg is used to keep it from being destroyed when the iov link is removed
  IoRing(std::shared_ptr<lib::ShmBuf> shm,
         std::string_view nm,
         const meta::UserInfo &ui,
         bool read,
         uint8_t *buf,
         size_t size,
         int iod,
         Duration to,
         uint64_t flags,
         bool owner = true)
      : name(nm),
        entries(ioRingEntries(size) + 1),
        ioDepth(iod),
        timeout(to),
        flags(flags),
        sqeHead_((int32_t *)buf),
        sqeTail_((int32_t *)(buf + ringMarkerSize())),
        cqeHead_((int32_t *)(buf + ringMarkerSize() * 2)),
        cqeTail_((int32_t *)(buf + ringMarkerSize() * 3)),
        sqeHead(*sqeHead_),
        sqeTail(*sqeTail_),
        cqeHead(*cqeHead_),
        cqeTail(*cqeTail_),
        ringSection((IoArgs *)(buf + ringMarkerSize() * 4)),
        cqeSection((IoCqe *)(ringSection + entries)),
        sqeSection((IoSqe *)(cqeSection + entries)),
        slots(entries - 1),
        shm_(std::move(shm)),
        userInfo_(ui),
        forRead_(read) {
    XLOGF_IF(FATAL,
             (uintptr_t)(sqeSection + entries + sizeof(sem_t)) > (uintptr_t)(buf + size),
             "sem has a bad address {}, after whole shm starts at {} with {} bytes",
             (void *)(sqeSection + entries + sizeof(sem_t)),
             (void *)buf,
             size);
    auto sem = (sem_t *)(sqeSection + entries);
    if (owner) {
      sem_init(sem, 1, 0);
    }
    cqeSem.reset(sem);
  }
  std::vector<IoRingJob> jobsToProcStrict(int maxJobs);
  // holdIfQueued: don't claim from an io_depth-0 ring while it has a claimed job not yet
  // started by a worker, startJob folds the sqes into that job instead
  std::vector<IoRingJob> jobsToProc(int maxJobs,
                                    int maxOutstanding = 0,
                                    int minClaimIos = 0,
                                    bool holdIfQueued = false);
  // Fold new submissions into the latest claimed job before it starts running,
  // up to maxIos IOs and maxBytes bytes in total (0 = no byte limit).
  void startJob(IoRingJob &job, int maxIos, size_t maxBytes);
  int cqeCount() const { return (cqeHead.load() + entries - cqeTail.load()) % entries; }
  bool hasUnclaimedSqes() const { return sqeCount(sqeTail.load()) > 0; }
  // The markers and the sqes are in memory the client can write, check them before use.
  bool inRing(int32_t i) const { return i >= 0 && i < entries; }

  CoTask<void> process(
      const IoRingJob &job,
      IoRingProcessState &state,
      storage::client::StorageClient &storageClient,
      const storage::client::IoOptions &storageIo,
      UserConfig &userConfig,
      std::function<CoTask<void>(std::vector<std::shared_ptr<RcInode>> &, const std::vector<IoArgs> &)> &&lookupFiles,
      std::function<void(std::vector<Result<lib::ShmBufForIO>> &, const std::vector<IoArgs> &)> &&lookupBufs);

 public:
  bool addSqe(int idx, void *userdata) {
    std::lock_guard lock(sqeMtx_);
    auto h = sqeHead.load();
    XLOGF(DBG, "entries {} sqe head {} tail {}", entries, h, sqeTail.load());
    if ((h + 1) % entries == sqeTail.load()) {
      return false;
    }

    auto &sqe = sqeSection[h];
    sqe.index = idx;
    sqe.userdata = userdata;

    XLOGF(DBG, "to update sqe head from {} to {}", h, (h + 1) % entries);
    sqeHead.store((h + 1) % entries);

    return true;
  }
  bool addSqeOnly(int idx, void *userdata, int submitted) {
    auto h = sqeHead.load();
    XLOGF(DBG, "entries {} sqe head {} tail {}", entries, h, sqeTail.load());
    if ((h + submitted + 1) % entries == sqeTail.load()) {
      return false;
    }

    auto &sqe = sqeSection[(h + submitted) % entries];
    sqe.index = idx;
    sqe.userdata = userdata;

    return true;
  }
  void submit(int n) {
    auto h = sqeHead.load();
    auto idx = (h + n + entries - 1) % entries;
    ringSection[sqeSection[idx].index].setSubmit(true);
    sqeHead.store((h + n) % entries);
  }
  bool sqeTailAfter(int a, int b) {
    auto h = sqeHead.load();
    if (a == h) {  // caught up with head, must be the last
      return true;
    }
    auto ah = a > h, bh = b > h;
    if (ah == bh) {  // both after or before head, bigger is after
      return a > b;
    } else {  // the one before head is after
      return bh;
    }
  }

 public:
  std::string name;
  std::string mountName;
  int entries;
  int ioDepth;
  Duration timeout;
  uint64_t flags;

 private:
  int32_t *sqeHead_;
  int32_t *sqeTail_;
  int32_t *cqeHead_;
  int32_t *cqeTail_;
  std::optional<SteadyTime> lastCheck_;

 public:
  std::atomic_ref<int32_t> sqeHead;
  std::atomic_ref<int32_t> sqeTail;
  std::atomic_ref<int32_t> cqeHead;
  std::atomic_ref<int32_t> cqeTail;
  IoArgs *ringSection;
  IoCqe *cqeSection;
  IoSqe *sqeSection;
  std::unique_ptr<sem_t, std::function<void(sem_t *)>> cqeSem{nullptr, [](sem_t *p) { sem_destroy(p); }};

 public:
  AvailSlots slots;
  IoRingPoll poll;
  // a ring registered by fd keeps its client's doorbell pipe attached
  std::shared_ptr<void> doorbell;
  bool usesShm(const std::shared_ptr<lib::ShmBuf> &shm) const { return shm_ == shm; }

 private:
  friend struct IoRingTestAccess;

  // Called under cqeMtx_; publish SQ consumption only after the job owns the copy.
  IoRingJob claimJob(int spt, int count);
  void appendSqes(IoRingJob &job, int spt, int count);
  void completeSqes(const IoRingJob::Sqes &sqes, const std::vector<ssize_t> &res);
  // Submissions after tail, 0 if a marker is out of the ring.
  int sqeCount(int32_t tail) const {
    auto h = sqeHead.load();
    return inRing(h) && inRing(tail) ? (h + entries - tail) % entries : 0;
  }
  // Completions that can still be promised to new claims, 0 if a marker is out of the ring.
  int availCqes() const {
    auto h = cqeHead.load(), t = cqeTail.load();
    return inRing(h) && inRing(t) ? entries - 1 - processing_ - (h + entries - t) % entries : 0;
  }
  [[nodiscard]] bool addCqe(int idx, ssize_t res, void *userdata) {
    auto h = cqeHead.load(), t = cqeTail.load();
    if (!inRing(h) || !inRing(t) || (h + 1) % entries == t) {
      return false;
    }

    auto &cqe = cqeSection[h];
    cqe.index = idx;
    cqe.result = res;
    cqe.userdata = userdata;

    cqeHead.store((h + 1) % entries);
    return true;
  }

 private:  // for fuse
  std::shared_ptr<lib::ShmBuf> shm_;
  meta::UserInfo userInfo_;
  bool forRead_;
  std::mutex sqeMtx_;        // serializes the submitter threads of a process, never taken by the daemon
  std::mutex cqeMtx_;        // serializes submission claims and completion publication
  uint64_t lastJobId_ = 0;   // distinguishes jobs across SQ wraparound
  int processing_ = 0;       // claimed IOs reserving CQ capacity until completion publication
  int outstandingJobs_ = 0;  // queued and running jobs, independent of SQ consumption
  std::atomic<int> queuedJobs_{0};
};

struct IoRingTable {
  void init(int cap) {
    auto sp = "/" + semOpenPath();
    sem = {sem_open(sp.c_str(), O_CREAT, 0666, 0), [sp](sem_t *p) {
             sem_close(p);
             sem_unlink(sp.c_str());
           }};
    chmod(semPath().c_str(), 0666);
    ioRings = std::make_unique<AtomicSharedPtrTable<IoRing>>(cap);
  }
  Result<int> addIoRing(const Path &mountName,
                        std::shared_ptr<lib::ShmBuf> shm,
                        std::string_view name,
                        const meta::UserInfo &ui,
                        bool forRead,
                        uint8_t *buf,
                        size_t size,
                        int ioDepth,
                        const hf3fs::lib::IorAttrs &attrs,
                        std::shared_ptr<void> doorbell = {}) {
    auto idxRes = ioRings->alloc();
    if (!idxRes) {
      return makeError(ClientAgentCode::kTooManyOpenFiles, "too many io rings");
    }

    auto idx = *idxRes;

    auto ior =
        std::make_shared<IoRing>(std::move(shm), name, ui, forRead, buf, size, ioDepth, attrs.timeout, attrs.flags);
    ior->mountName = mountName.native();
    ior->doorbell = std::move(doorbell);
    ioRings->table[idx].store(ior);

    return idx;
  }
  void rmIoRing(int idx) {
    if (idx < 0 || idx >= (int)ioRings->table.size()) return;
    if (auto ring = ioRings->table[idx].load()) ring->poll.shutdown();
    ioRings->remove(idx);
  }
  std::unique_ptr<sem_t, std::function<void(sem_t *)>> sem;
  std::unique_ptr<AtomicSharedPtrTable<IoRing>> ioRings;

 private:
  static std::string semOpenPath() {
    static Uuid semId = Uuid::random();
    return fmt::format("hf3fs-submit-ios.{}", semId.toHexString());
  }

 public:
  // ring priorities are gone, but released clients still look up the per-priority names
  // (".ph" high, ".pl" low): keep them as aliases of the one semaphore
  static std::string semName(int alias) {
    return fmt::format("submit-ios{}", alias == 1 ? "" : alias == 0 ? ".ph" : ".pl");
  }
  static Path semPath() { return Path("/dev/shm") / ("sem." + semOpenPath()); }
  static VirtAttrs lookupSem(int alias) {
    return makeVirtSymlink(meta::InodeId::iovSem(alias), semPath().native(), 0666);
  }
};
}  // namespace hf3fs::fuse
