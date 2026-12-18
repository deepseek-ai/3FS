#include "meta_cache_directory/client/Validator.h"

#include <algorithm>
#include <limits>
#include <optional>

#include "common/monitor/Recorder.h"

namespace hf3fs::meta_cache_directory::client {
namespace {

monitor::CountRecorder validated("meta_cache_directory.client.validated");
monitor::CountRecorder readFailed("meta_cache_directory.client.read_failed");
monitor::CountRecorder readBufferBypassed("meta_cache_directory.client.read_bypassed",
                                          monitor::TagSet{{monitor::TagKey::kTag, "buffer"}});
monitor::CountRecorder readConnectionBypassed("meta_cache_directory.client.read_bypassed",
                                              monitor::TagSet{{monitor::TagKey::kTag, "connection"}});

// Accounts for one failed shard lookup. No connection or no staging slot is a
// normal bypass, not a directory failure.
void countFailure(const Status &error) {
  if (error.code() == RPCCode::kRDMANoBuf)
    readBufferBypassed.addSample(1);
  else if (error.code() == RPCCode::kConnectRetryable)
    readConnectionBypassed.addSample(1);
  else
    readFailed.addSample(1);
}

// A malformed public word is Unavailable.
std::optional<Word> decode(uint64_t raw) {
  auto word = Word::decode(raw);
  return word ? std::optional<Word>(*word) : std::nullopt;
}

// Accounts for a single-word read; the decoded word, or nullopt if the read
// failed or the word is malformed.
std::optional<Word> accept(const Result<uint64_t> &raw) {
  if (!raw) {
    countFailure(raw.error());
    return std::nullopt;
  }
  validated.addSample(1);
  return decode(*raw);
}

Verdict judge(const Word &word, uint64_t readVersion) {
  if (word.isLocked()) return Verdict::Locked;
  return word.raw <= readVersion ? Verdict::Valid : Verdict::Stale;
}

// The permit authorizing a cache read of `bucket`, borrowed from `snapshot`;
// null when the bucket is invalid or its shard is not readable now.
const Permit *permitFor(const ControlView::Snapshot &snapshot, uint64_t bucket) {
  return bucket < Layout::bucketCount() ? snapshot.readPermitRef(Layout::shardFor(bucket)) : nullptr;
}

}  // namespace

CoTask<Verdict> Validator::validateOne(Probe probe) {
  const auto snapshot = view_.snapshot();
  const auto *permit = permitFor(*snapshot, probe.bucket);
  if (!permit) co_return Verdict::Unavailable;
  const auto &control = *permit->control;
  // A value older than the shard's floor is stale without a read.
  if (probe.readVersion < control.floorVersion) co_return Verdict::Stale;

  const WordRead read{&control.descriptor, probe.bucket};
  Result<uint64_t> raw = uint64_t{0};
  co_await directory_.readWords({&read, 1}, {&raw, 1});
  const auto word = accept(raw);
  co_return word ? judge(*word, probe.readVersion) : Verdict::Unavailable;
}

CoTask<std::vector<Verdict>> Validator::validate(std::vector<Probe> probes) {
  std::vector<Verdict> verdicts(probes.size(), Verdict::Unavailable);
  if (probes.size() <= 1) {
    if (!probes.empty()) verdicts.front() = co_await validateOne(probes.front());
    co_return verdicts;
  }
  std::vector<uint64_t> buckets, versions;
  buckets.reserve(probes.size());
  versions.reserve(probes.size());
  for (const auto &probe : probes) {
    buckets.push_back(probe.bucket);
    versions.push_back(probe.readVersion);
  }
  const auto observations = co_await observeMany(buckets, versions);
  for (size_t index = 0; index < probes.size(); ++index)
    verdicts[index] = verdictOf(observations[index], probes[index].readVersion);
  co_return verdicts;
}

CoTask<Observation> Validator::observe(uint64_t bucket) {
  const auto snapshot = view_.snapshot();
  const auto *permit = permitFor(*snapshot, bucket);
  if (!permit) co_return Observation{};
  const auto &control = *permit->control;

  const WordRead read{&control.descriptor, bucket};
  Result<uint64_t> raw = uint64_t{0};
  co_await directory_.readWords({&read, 1}, {&raw, 1});
  const auto word = accept(raw);
  if (!word) co_return Observation{};
  if (word->isLocked()) co_return Observation{Verdict::Locked};
  co_return Observation{Verdict::Valid, std::max(word->raw, control.floorVersion)};
}

CoTask<std::vector<Observation>> Validator::observe(std::span<const uint64_t> buckets) {
  if (buckets.size() == 1) co_return std::vector<Observation>{co_await observe(buckets.front())};
  co_return co_await observeMany(buckets, {});
}

CoTask<std::vector<Observation>> Validator::observeMany(std::span<const uint64_t> buckets,
                                                        std::span<const uint64_t> readVersions) {
  std::vector<Observation> observations(buckets.size());
  // Buckets in order: each shard becomes one run (one permit lookup), and equal
  // buckets become adjacent (one read, shared by their observations).
  constexpr auto kNoRead = std::numeric_limits<uint32_t>::max();
  struct Entry {
    uint64_t bucket;
    uint32_t index;
    uint32_t read;
    const Permit *permit;
  };
  std::vector<Entry> entries;
  entries.reserve(buckets.size());
  for (uint32_t index = 0; index < buckets.size(); ++index)
    if (buckets[index] < Layout::bucketCount()) entries.push_back(Entry{buckets[index], index, kNoRead, nullptr});
  std::sort(entries.begin(), entries.end(), [](const Entry &a, const Entry &b) { return a.bucket < b.bucket; });

  const auto snapshot = view_.snapshot();
  std::vector<WordRead> reads;
  reads.reserve(entries.size());
  const Permit *permit = nullptr;
  auto permitShard = std::numeric_limits<uint32_t>::max();
  for (auto &entry : entries) {
    const auto shard = Layout::shardFor(entry.bucket);
    if (shard != permitShard) {
      permitShard = shard;
      permit = snapshot->readPermitRef(shard);
    }
    if (!permit) continue;
    const auto floor = permit->control->floorVersion;
    // A version older than the shard's floor is stale without a read: the
    // floor alone is a stamp above it.
    if (!readVersions.empty() && readVersions[entry.index] < floor) {
      observations[entry.index] = Observation{Verdict::Valid, floor};
      continue;
    }
    entry.permit = permit;
    // An equal bucket belongs to the same shard, hence to the same descriptor.
    if (reads.empty() || reads.back().bucket != entry.bucket)
      reads.push_back(WordRead{&permit->control->descriptor, entry.bucket});
    entry.read = reads.size() - 1;
  }
  if (reads.empty()) co_return observations;

  std::vector<Result<uint64_t>> words(reads.size(), uint64_t{0});
  co_await directory_.readWords(reads, words);

  // Each shard counts as one lookup: a failed word fails all of its shard's
  // observations, and the shard is counted once. A shard's reads are
  // contiguous and share its descriptor.
  std::vector<bool> usable(reads.size(), true);
  for (size_t begin = 0, end = 0; begin < reads.size(); begin = end) {
    for (end = begin + 1; end < reads.size() && reads[end].descriptor == reads[begin].descriptor;) ++end;
    const auto failed = std::find_if(words.begin() + begin, words.begin() + end, [](const auto &w) { return !w; });
    if (failed == words.begin() + end) continue;
    countFailure(failed->error());
    std::fill(usable.begin() + begin, usable.begin() + end, false);
  }

  size_t observed = 0;
  for (const auto &entry : entries) {
    if (entry.read == kNoRead || !usable[entry.read]) continue;
    ++observed;
    const auto word = decode(*words[entry.read]);
    if (!word) continue;
    observations[entry.index] =
        word->isLocked() ? Observation{Verdict::Locked}
                         : Observation{Verdict::Valid, std::max(word->raw, entry.permit->control->floorVersion)};
  }
  if (observed) validated.addSample(observed);
  co_return observations;
}

}  // namespace hf3fs::meta_cache_directory::client
