#include "GcAccessStats.h"

#include <cmath>
#include <folly/stats/DigestBuilder.h>
#include <folly/stats/TDigest.h>

namespace hf3fs::gc_worker::server {
namespace {

using DigestBuilder = folly::DigestBuilder<folly::TDigest>;
constexpr size_t kDigestBufferSize = 512_KB;
constexpr size_t kDigestSize = 512;

double reuseAgeSeconds(UtcTime accessTime, UtcTime createTime) {
  if (createTime == UtcTime{} || accessTime <= createTime) {
    return 0.0;
  }
  return static_cast<double>(accessTime.toSeconds() - createTime.toSeconds());
}

/// Fill MIN/P25/P50/P75/P90/P99/MAX, rounded to one decimal place.
void fillDistribution(DigestBuilder &builder, gc_worker::Distribution &dist) {
  auto digest = builder.build();
  auto round1 = [](double v) { return std::round(static_cast<float>(v) * 10.0f) / 10.0f; };
  dist.min = round1(digest.min());
  dist.p25 = round1(digest.estimateQuantile(0.25));
  dist.p50 = round1(digest.estimateQuantile(0.5));
  dist.p75 = round1(digest.estimateQuantile(0.75));
  dist.p90 = round1(digest.estimateQuantile(0.9));
  dist.p99 = round1(digest.estimateQuantile(0.99));
  dist.max = round1(digest.max());
}

struct HotspotBuilders {
  DigestBuilder age{kDigestBufferSize, kDigestSize};
  DigestBuilder accessCount{kDigestBufferSize, kDigestSize};
  uint64_t sampleCount = 0;
  uint64_t zeroAccessCount = 0;
};

struct TableBuilders {
  bool hasAccessTime = false;
  std::optional<DigestBuilder> reuseAge;
  std::optional<DigestBuilder> stateReuseAge;
  std::optional<DigestBuilder> accessCount;
  /// Samples for the table-level access-count distribution and its zero share.
  /// Every scanned blob contributes, including blobs never accessed anywhere.
  uint64_t accessCountSamples = 0;
  uint64_t zeroAccessCount = 0;
  std::vector<std::optional<HotspotBuilders>> hotspots;
};

/// Exact ratio of zero samples, avoiding integer division surprises.
float zeroRatio(uint64_t zeroCount, uint64_t sampleCount) {
  return sampleCount == 0 ? 0.0f : static_cast<float>(static_cast<double>(zeroCount) / sampleCount);
}

}  // namespace

void computeAccessStats(const BlobEntries &allBlobs,
                        UtcTime now,
                        Duration secondaryValidDuration,
                        robin_hood::unordered_map<std::string, gc_worker::GcTableStats> &tableAccum) {
  robin_hood::unordered_map<std::string, TableBuilders> builders;
  for (auto &[table, ts] : tableAccum) {
    ts.oldestAccessTime = UtcTime{};
    ts.newestAccessTime = UtcTime{};
    ts.reuseAgeDistribution = {};
    ts.stateReuseAgeDistribution = {};
    ts.accessCountDistribution = {};
    ts.zeroAccessCountRatio = 0;
    ts.accessCountSamples = 0;
    builders[table].hotspots.resize(ts.hotspots.size());
  }

  for (const auto &entry : allBlobs) {
    auto &ts = tableAccum.at(entry.table);
    auto &tb = builders.at(entry.table);
    auto accessTime = latestAccessTime(entry.accessTimestamp, now, secondaryValidDuration);
    if (!tb.hasAccessTime || accessTime < ts.oldestAccessTime) {
      ts.oldestAccessTime = accessTime;
    }
    ts.newestAccessTime = std::max(ts.newestAccessTime, accessTime);
    tb.hasAccessTime = true;

    // The merged access count covers every scanned blob, so blobs never
    // accessed on any queried replica stay in the sample as count 0.
    if (!tb.accessCount) {
      tb.accessCount.emplace(kDigestBufferSize, kDigestSize);
    }
    tb.accessCount->append(static_cast<double>(entry.accessCount));
    ++tb.accessCountSamples;
    if (entry.accessCount == 0) {
      ++tb.zeroAccessCount;
    }

    // Include blobs accessed on any replica, using the merged count. Missing
    // createTime or createTime after the effective access time contributes zero.
    if (entry.accessCount > 0) {
      if (!tb.reuseAge) {
        tb.reuseAge.emplace(kDigestBufferSize, kDigestSize);
      }
      tb.reuseAge->append(reuseAgeSeconds(accessTime, entry.createTime));

      if (entry.blobType == BlobType::STATE) {
        if (!tb.stateReuseAge) {
          tb.stateReuseAge.emplace(kDigestBufferSize, kDigestSize);
        }
        auto primaryAccessTime = UtcTime::fromSeconds(entry.accessTimestamp.primaryTs());
        tb.stateReuseAge->append(reuseAgeSeconds(primaryAccessTime, entry.createTime));
      }
    }

    if (entry.hotspotIndex != BlobEntry::kNoHotspot) {
      auto &hb = tb.hotspots.at(entry.hotspotIndex);
      if (!hb) {
        hb.emplace();
      }
      hb->age.append(static_cast<double>(now.toSeconds() - accessTime.toSeconds()));
      hb->accessCount.append(static_cast<double>(entry.accessCount));
      if (entry.accessCount == 0) {
        ++hb->zeroAccessCount;
      }
      auto &hotspot = ts.hotspots[entry.hotspotIndex];
      if (++hb->sampleCount == hotspot.blobCount) {
        fillDistribution(hb->age, hotspot.ageDistribution);
        fillDistribution(hb->accessCount, hotspot.accessCountDistribution);
        hotspot.zeroAccessCountRatio = zeroRatio(hb->zeroAccessCount, hb->sampleCount);
        // Phase 1 lists physical tables contiguously. Release completed roots
        // here instead of keeping all tables' sample buffers until the end.
        hb.reset();
      }
    }
  }

  for (auto &[table, tb] : builders) {
    auto &ts = tableAccum.at(table);
    if (tb.reuseAge) {
      fillDistribution(*tb.reuseAge, ts.reuseAgeDistribution);
    }
    if (tb.stateReuseAge) {
      fillDistribution(*tb.stateReuseAge, ts.stateReuseAgeDistribution);
    }
    if (tb.accessCount) {
      fillDistribution(*tb.accessCount, ts.accessCountDistribution);
    }
    ts.zeroAccessCountRatio = zeroRatio(tb.zeroAccessCount, tb.accessCountSamples);
    ts.accessCountSamples = tb.accessCountSamples;
  }
}

}  // namespace hf3fs::gc_worker::server
