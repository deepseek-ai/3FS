#pragma once

#include <span>
#include <vector>

#include "meta_cache_directory/client/ControlView.h"
#include "meta_cache_directory/client/Directory.h"

namespace hf3fs::meta_cache_directory::client {

// One cached value to validate: the bucket of its dependency and the read
// version at which the value was loaded.
struct Probe {
  uint64_t bucket = 0;
  uint64_t readVersion = 0;
};

enum class Verdict : uint8_t {
  Valid,        // every write that may have touched the bucket is visible at readVersion
  Stale,        // a later write committed, or the value predates the shard's cache floor
  Locked,       // a write is in flight; reload now and do not cache the result
  Unavailable,  // the shard is not readable now, or the read failed
};

// An unlocked bucket's conservative stamp, including its shard incarnation's
// floor. Only Valid carries a stamp. A value loaded after this observation may
// be cached at cacheStamp if its actual read version is at least cacheStamp;
// subsequent use must still validate against the directory.
struct Observation {
  Verdict verdict = Verdict::Unavailable;
  uint64_t cacheStamp = 0;
};

// Read side of the directory protocol. A probe is Valid when its shard is
// ACTIVE, readVersion >= floor, and the published word is a
// version <= readVersion. Probes are independent: nothing here relates two
// probes to one snapshot. Directory and ControlView must outlive this object.
//
// Each call pins one control snapshot and borrows its permits and descriptors
// until the reads complete. A batch looks up each shard's permit once, reads
// each distinct bucket once in one directory call, and treats a shard with any
// failed read as unavailable.
class Validator {
 public:
  Validator(Directory &directory, ControlView &view)
      : directory_(directory),
        view_(view) {}

  // Whether a value loaded now from `shard` could ever validate; callers skip
  // caching when this is false.
  bool readable(uint32_t shard) const { return view_.snapshot()->readPermitRef(shard) != nullptr; }
  // One probe. Never fails: every problem is a verdict.
  CoTask<Verdict> validateOne(Probe probe);
  // Aligned with `probes`. Never fails as a whole: every problem is a verdict.
  CoTask<std::vector<Verdict>> validate(std::vector<Probe> probes);
  // Observe one bucket before loading data. Returns Valid, Locked or Unavailable.
  CoTask<Observation> observe(uint64_t bucket);
  // observe() for many buckets in one directory call, aligned with `buckets`.
  // A probe at readVersion R is Valid exactly when the observation is Valid
  // and cacheStamp <= R, so one read can judge several versions of a value.
  CoTask<std::vector<Observation>> observe(std::span<const uint64_t> buckets);
  // The verdict validate() would give a probe at `readVersion`, judged from an
  // observation already made.
  static Verdict verdictOf(const Observation &observed, uint64_t readVersion) {
    if (observed.verdict != Verdict::Valid) return observed.verdict;
    return observed.cacheStamp <= readVersion ? Verdict::Valid : Verdict::Stale;
  }

 private:
  // observe() for several buckets. With `readVersions` (aligned), one below its
  // shard's floor is observed as the floor without a read.
  CoTask<std::vector<Observation>> observeMany(std::span<const uint64_t> buckets,
                                               std::span<const uint64_t> readVersions);

  Directory &directory_;
  ControlView &view_;
};

}  // namespace hf3fs::meta_cache_directory::client
