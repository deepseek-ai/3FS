#include <algorithm>

#include "IoRing.h"

namespace hf3fs::fuse {
void IoRing::appendSqes(IoRingJob &job, int spt, int count) {
  auto oldSize = job.sqes.size();
  job.sqes.resize(oldSize + count);
  auto first = std::min(count, entries - spt);
  std::copy_n(sqeSection + spt, first, job.sqes.begin() + oldSize);
  std::copy_n(sqeSection, count - first, job.sqes.begin() + oldSize + first);
  processing_ += count;
  sqeTail.store((spt + count) % entries);
}

IoRingJob IoRing::claimJob(int spt, int count) {
  IoRingJob job;
  job.ior = shared_from_this();
  job.sqeProcTail = spt;
  appendSqes(job, spt, count);
  job.id = ++lastJobId_;
  ++outstandingJobs_;
  ++queuedJobs_;
  return job;
}

std::vector<IoRingJob> IoRing::jobsToProcStrict(int maxJobs) {
  std::vector<IoRingJob> jobs;

  std::lock_guard lock(cqeMtx_);
  auto spt = sqeTail.load();
  auto sqes = sqeCount(spt);

  auto cqeAvail = availCqes();
  auto head = spt, cnt = 0;
  for (int i = 0; i < sqes; i++) {
    int idx = (spt + i) % entries;
    auto sqe = sqeSection[idx];
    cnt++;
    // a bad index has no args to mark the end of its batch, so it ends the batch itself
    if (!inRing(sqe.index) || ringSection[sqe.index].getSubmit()) {
      if (cqeAvail < cnt) break;
      jobs.emplace_back(claimJob(head, cnt));
      head = (spt + i + 1) % entries;
      cqeAvail -= cnt;
      cnt = 0;
      if ((int)jobs.size() == maxJobs) break;
    }
  }

  return jobs;
}

std::vector<IoRingJob> IoRing::jobsToProc(int maxJobs, int maxOutstanding, int minClaimIos, bool holdIfQueued) {
  if (flags & HF3FS_IOR_STRICT_BATCH) {
    return jobsToProcStrict(maxJobs);
  }
  std::vector<IoRingJob> jobs;

  std::lock_guard lock(cqeMtx_);
  auto spt = sqeTail.load();
  auto sqes = sqeCount(spt);

  XLOGF(DBG, "got {} sqes to proc", sqes);

  if (ioDepth == 0 && holdIfQueued && queuedJobs_.load() > 0) {
    return jobs;
  }

  if (ioDepth == 0 && outstandingJobs_ > 0) {
    // adaptive gating: only engages when the ring already has claimed-but-unfinished jobs,
    // i.e. workers are busy and batching helps; an idle ring is always claimed immediately
    // so lightly loaded rings keep baseline latency and parallelism.
    if (maxOutstanding > 0) {
      // cap the claimed-but-unfinished jobs per ring, so under load sqes accumulate
      // in the ring instead of fragmenting into tiny jobs; they are picked up in bulk
      // when a worker finishes a job for this ring or extends one at dequeue
      maxJobs = std::min(maxJobs, maxOutstanding - outstandingJobs_);
      if (maxJobs <= 0) {
        return jobs;
      }
    }
    if (minClaimIos > 0 && sqes < minClaimIos) {
      // don't claim tiny fragments while workers are busy; wait for a decent batch to form,
      // the worker completion path drains the ring unconditionally so nothing starves
      return jobs;
    }
  }

  auto cqeAvail = availCqes();
  while (sqes && (int)jobs.size() < maxJobs) {
    int toProc;
    if (ioDepth > 0) {
      toProc = ioDepth;
      if (toProc > sqes || toProc > cqeAvail) {  // even if we finish the io, we got no place to store the results
        XLOGF(DBG, "io job {} to proc {} sqes {} available cqes {}", (void *)this, toProc, sqes, cqeAvail);
        break;
      }
    } else {
      toProc = std::min(sqes, cqeAvail);
      if (ioDepth < 0) {
        auto iod = -ioDepth;
        if (toProc > iod) {
          toProc = iod;
        } else if (toProc < iod && timeout.count()) {
          auto now = SteadyClock::now();
          if (!lastCheck_) {  // first time to find the (not enough) ios, wait till timeout
            lastCheck_ = now;
            XLOGF(DBG, "io job {} to proc {} sqes {} available cqes {}", (void *)this, toProc, sqes, cqeAvail);
            break;
          } else if (*lastCheck_ + timeout > now) {  // ios not enough to fill a batch, and time has not run out
            XLOGF(DBG, "io job {} to proc {} sqes {} available cqes {}", (void *)this, toProc, sqes, cqeAvail);
            break;
          }
        }

        lastCheck_ = std::nullopt;
      }
    }

    XLOGF(DBG, "to process io job {} with {} ios, available cqe {}, to proc {}", (void *)this, sqes, cqeAvail, toProc);

    if (jobs.empty()) {
      jobs.reserve(ioDepth ? std::min(maxJobs, sqes / abs(ioDepth) + 1) : 1);
    }

    if (toProc <= 0) break;
    jobs.emplace_back(claimJob(spt, toProc));

    spt = (spt + toProc) % entries;
    sqes -= toProc;
    cqeAvail -= toProc;
  }

  return jobs;
}

void IoRing::startJob(IoRingJob &job, int maxIos, size_t maxBytes) {
  auto toProc = job.size();
  // batching semantics are owned by the submitter for these rings
  if (ioDepth != 0 || (flags & HF3FS_IOR_STRICT_BATCH) || toProc >= maxIos) {
    --queuedJobs_;
    return;
  }

  static monitor::CountRecorder extendedIos("fuse_io.extended_ios");

  // decrement under the lock so a concurrent claim can't split off the sqes we're about to fold in
  std::lock_guard lock(cqeMtx_);
  --queuedJobs_;
  // A queued job can outlive many SQ wraps while later jobs finish and resubmit.
  if (job.id != lastJobId_) {
    return;
  }
  auto tail = sqeTail.load();

  auto cqeAvail = availCqes();
  auto ext = std::min({sqeCount(tail), cqeAvail, maxIos - toProc});
  if (maxBytes) {
    size_t bytes = 0;
    auto ioLen = [this](IoSqe sqe) { return inRing(sqe.index) ? ringSection[sqe.index].getIoLen() : 0; };
    for (int i = 0; i < toProc; ++i) {
      bytes += ioLen(job.sqes[i]);
    }
    int n = 0;
    for (; n < ext; ++n) {
      bytes += ioLen(sqeSection[(tail + n) % entries]);
      if (bytes > maxBytes) {
        break;
      }
    }
    ext = n;
  }
  if (ext <= 0) {
    return;
  }

  appendSqes(job, tail, ext);

  extendedIos.addSample(ext, monitor::TagSet{{monitor::TagKey::kMountName, mountName}});
  XLOGF(DBG, "extended io job {} spt {} to proc {} by {}", (void *)this, job.sqeProcTail, toProc, ext);
}

void IoRing::completeSqes(const IoRingJob::Sqes &sqes, const std::vector<ssize_t> &res) {
  auto toProc = static_cast<int>(sqes.size());
  {
    std::lock_guard lock(cqeMtx_);
    for (int i = 0; i < toProc; ++i) {
      const auto &sqe = sqes[i];
      auto r = res[i];
      if (!addCqe(sqe.index, r >= 0 ? r : -static_cast<ssize_t>(StatusCode::toErrno(-r)), sqe.userdata)) {
        // the client moved the cqe markers, there is nowhere to put the result
        XLOGF_EVERY_MS(ERR,
                       1000,
                       "ioring {} failed to add cqe for sqe index {}, cqe head {} tail {} entries {}",
                       name,
                       sqe.index,
                       cqeHead.load(),
                       cqeTail.load(),
                       entries);
      }
    }
    processing_ -= toProc;
    --outstandingJobs_;
  }
  sem_post(cqeSem.get());
}

}  // namespace hf3fs::fuse
