#pragma once

#include <fmt/format.h>
#include <map>
#include <optional>
#include <string_view>
#include <vector>

#include "common/monitor/Monitor.h"
#include "common/utils/String.h"

namespace hf3fs::meta::server {

// The test binary runs no periodic monitor. Draining the default collector
// here gives a phase-local delta without adding any instrumentation to the
// production path: each instance holds the samples recorded since the previous
// one was taken.
class CollectedSamples {
 public:
  CollectedSamples() { monitor::Monitor::getDefaultInstance().getCollector().collectAll(0, samples_, false); }

  // Sum of the numeric samples named `name`, optionally only those whose `tag`
  // equals `tag`.
  int64_t sum(std::string_view name, std::optional<std::string_view> tag = std::nullopt) const {
    int64_t value = 0;
    for (const auto &sample : samples_) {
      if (sample.name != name || !sample.isNumber()) continue;
      if (tag && tagOf(sample) != *tag) continue;
      value += sample.number();
    }
    return value;
  }
  // Numeric samples named `name`, summed per `tag` value.
  std::map<String, int64_t> byTag(std::string_view name) const {
    std::map<String, int64_t> values;
    for (const auto &sample : samples_) {
      if (sample.name != name || !sample.isNumber()) continue;
      if (auto tag = tagOf(sample); !tag.empty()) values[String(tag)] += sample.number();
    }
    return values;
  }
  // Sum of the numeric samples named `name` whose `instance` tag equals
  // `instance`, optionally only those whose `tag` equals `tag` (an empty `tag`
  // selects samples without one); used for the `meta_server.op_*` series.
  int64_t sumInstance(std::string_view name,
                      std::string_view instance,
                      std::optional<std::string_view> tag = std::nullopt) const {
    int64_t value = 0;
    for (const auto &sample : samples_) {
      if (sample.name != name || !sample.isNumber()) continue;
      if (tagValue(sample, "instance") != instance) continue;
      if (tag && tagOf(sample) != *tag) continue;
      value += sample.number();
    }
    return value;
  }

  // Lookups served from validated local entries, per kind: "inode", "dentry",
  // "list", and "negative" for cached absences of directory entries.
  std::map<String, int64_t> cacheHits() const {
    std::map<String, int64_t> hits;
    for (const auto &sample : samples_) {
      if (!sample.isNumber()) continue;
      std::string_view name = sample.name;
      if (!name.starts_with("meta_cache.") || !name.ends_with("_access")) continue;
      const auto kind = name.substr(11, name.size() - 11 - 7);
      const auto outcome = tagOf(sample);
      if (outcome == "hit") hits[String(kind)] += sample.number();
      if (outcome == "negative") hits["negative"] += sample.number();
    }
    return hits;
  }
  // Audits that ran, optionally of one kind: the samples of their latency.
  int64_t audited(std::optional<std::string_view> kind = std::nullopt) const {
    int64_t value = 0;
    for (const auto &sample : samples_) {
      if (sample.name != "meta_cache.audit_latency" || !sample.isDistribution()) continue;
      if (kind && tagOf(sample) != *kind) continue;
      value += int64_t(sample.dist().cnt);
    }
    return value;
  }
  // Lookups of meta_cache.<kind>_access that read the local cache: every
  // outcome except a current client copy.
  int64_t localLookups(std::string_view kind) const {
    const auto name = fmt::format("meta_cache.{}_access", kind);
    return sum(name) - sum(name, "client");
  }

 private:
  static std::string_view tagOf(const monitor::Sample &sample) { return tagValue(sample, "tag"); }

  static std::string_view tagValue(const monitor::Sample &sample, std::string_view key) {
    const auto it = sample.tags.find(String(key));
    return it == sample.tags.end() ? std::string_view{} : std::string_view(it->second);
  }

  std::vector<monitor::Sample> samples_;
};

}  // namespace hf3fs::meta::server
