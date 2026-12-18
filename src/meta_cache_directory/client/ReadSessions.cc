#include "meta_cache_directory/client/ReadSessions.h"

#include <algorithm>
#include <array>
#include <fmt/format.h>
#include <folly/logging/xlog.h>

#include "common/monitor/Recorder.h"

namespace hf3fs::meta_cache_directory::client {
namespace {
monitor::CountRecorder reportFailed("meta_cache_directory.client.read_session_report_failed");
monitor::CountRecorder queryUnanswered("meta_cache_directory.client.read_session_query_unanswered");
}  // namespace

std::vector<ReadSessionClient::Group> ReadSessionClient::group(std::span<const uint64_t> inodes,
                                                               std::vector<size_t> &missing,
                                                               std::vector<size_t> &bypassed) const {
  // One snapshot names every owner, so a batch never mixes generations.
  const auto snapshot = view_.snapshot();
  // Per shard: a group index, or one of the states below.
  constexpr int32_t kUnseen = -1, kMissing = -2, kBypassed = -3;
  std::array<int32_t, Layout::shardCount()> slot;
  slot.fill(kUnseen);
  std::vector<Group> groups;
  for (size_t position = 0; position < inodes.size(); ++position) {
    const auto shard = ReadSessionLayout::shardOf(inodes[position]);
    if (slot[shard] == kUnseen) {
      auto permit = snapshot->permit(shard);
      if (!permit) {
        slot[shard] = kMissing;
      } else if (permit->bypass()) {
        slot[shard] = kBypassed;
      } else {
        slot[shard] = static_cast<int32_t>(groups.size());
        groups.push_back(Group{*permit->writeTarget(), {}, {}});
      }
    }
    if (slot[shard] == kMissing) {
      missing.push_back(position);
    } else if (slot[shard] == kBypassed) {
      bypassed.push_back(position);
    } else {
      auto &target = groups[slot[shard]];
      target.inodes.push_back(inodes[position]);
      target.positions.push_back(position);
    }
  }
  return groups;
}

CoTryTask<void> ReadSessionClient::report(std::span<const uint64_t> inodes) {
  std::vector<size_t> missing, bypassed;
  auto groups = group(inodes, missing, bypassed);
  std::optional<Status> firstError;
  if (!missing.empty())
    firstError = Status(MetaCode::kReadSessionNotReady, "no current cache directory control record");
  if (!groups.empty()) {
    std::vector<ReadSessionBatch> batches;
    batches.reserve(groups.size());
    for (auto &group : groups) batches.push_back({group.descriptor, std::move(group.inodes)});
    auto results = co_await directory_.reportReadSessions(std::move(batches));
    if (!results && !firstError) firstError = results.error();
    for (size_t index = 0; results && index < results->size(); ++index) {
      if (!(*results)[index] && !firstError) firstError = (*results)[index].error();
    }
  }
  if (firstError) {
    reportFailed.addSample(1);
    // Reports are idempotent: the sender may retry through another Meta or later.
    co_return makeError(MetaCode::kReadSessionNotReady, fmt::format("read-session report failed: {}", *firstError));
  }
  co_return Void{};
}

CoTask<ReadSessionClient::Answers> ReadSessionClient::query(std::span<const uint64_t> inodes, uint32_t ttlSeconds) {
  Answers answers;
  answers.states.resize(inodes.size());
  std::vector<size_t> missing, bypassed;
  auto groups = group(inodes, missing, bypassed);
  if (!missing.empty() || !bypassed.empty())
    answers.firstError = Status(MetaCode::kReadSessionNotReady, "read-session shard has no serving directory");

  if (!groups.empty()) {
    std::vector<ReadSessionBatch> batches;
    batches.reserve(groups.size());
    for (auto &group : groups) batches.push_back({group.descriptor, group.inodes});
    auto results = co_await directory_.queryReadSessions(std::move(batches));
    for (size_t index = 0; index < groups.size(); ++index) {
      std::optional<Status> error;
      if (!results) {
        error = results.error();
      } else if (!(*results)[index]) {
        error = (*results)[index].error();
      } else if ((*results)[index]->ttlSeconds != ttlSeconds) {
        error = Status(MetaCode::kInconsistent, "read-session TTL differs between Meta and the cache directory");
      } else if ((*results)[index]->states.size() != groups[index].positions.size()) {
        error = Status(StatusCode::kDataCorruption, "read-session reply size mismatch");
      } else if (!std::ranges::all_of((*results)[index]->states, [](ReadSessionState state) {
                   return state == ReadSessionState::kIdle || state == ReadSessionState::kHeld;
                 })) {
        error = Status(StatusCode::kDataCorruption, "unknown read-session state");
      }
      if (error) {
        if (!answers.firstError) answers.firstError = std::move(error);
        continue;
      }
      const auto &states = (*results)[index]->states;
      for (size_t i = 0; i < states.size(); ++i) answers.states[groups[index].positions[i]] = states[i];
    }
  }
  if (answers.firstError) {
    queryUnanswered.addSample(1);
    const auto unanswered = std::count(answers.states.begin(), answers.states.end(), std::nullopt);
    XLOGF_EVERY_MS(WARN,
                   60000,
                   "read-session query left {} of {} inodes unanswered, first error {}",
                   unanswered,
                   inodes.size(),
                   *answers.firstError);
  }
  co_return answers;
}

}  // namespace hf3fs::meta_cache_directory::client
