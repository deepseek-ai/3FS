#include "meta_cache_directory/client/Writer.h"

#include <algorithm>
#include <folly/Random.h>
#include <folly/experimental/coro/Sleep.h>
#include <map>

#include "common/monitor/Recorder.h"
#include "common/utils/MagicEnum.hpp"

namespace hf3fs::meta_cache_directory::client {
namespace {

monitor::CountRecorder beginFailed("meta_cache_directory.client.begin_failed");
monitor::CountRecorder bypassCommits("meta_cache_directory.client.bypass_commit");
monitor::CountRecorder registeredCommits("meta_cache_directory.client.registered_commit");
monitor::CountRecorder permitMissing("meta_cache_directory.client.permit_missing");
monitor::CountRecorder finishFailed("meta_cache_directory.client.finish_failed");
monitor::CountRecorder finishAbandoned("meta_cache_directory.client.finish_abandoned");

}  // namespace

const Writer::Config Writer::kDefaultConfig;

Writer::Writer(Directory &directory, ControlView &view, const Config &config)
    : directory_(directory),
      view_(view),
      config_(config) {}

Writer::~Writer() {
  XLOGF_IF(DFATAL, activeCommits_, "Writer destroyed with active attempts; call co_await stop() first");
}

CoTask<void> Writer::stop() {
  // Accepted attempts and foreground RPCs must reach a terminal outcome before
  // their dependencies can be destroyed, even if the caller is cancelled.
  return folly::coro::co_withCancellation(folly::CancellationToken{}, stopImpl());
}

CoTask<void> Writer::stopImpl() {
  {
    std::lock_guard lock(mutex_);
    accepting_ = false;
  }
  while (true) {
    {
      std::lock_guard lock(mutex_);
      if (activeCommits_ == 0) break;
    }
    co_await folly::coro::sleep(std::chrono::milliseconds(1));
  }
  co_return;
}

Writer::Attempt &Writer::Attempt::operator=(Attempt &&other) noexcept {
  if (this != &other) {
    if (writer_) writer_->release(*this);
    writer_ = std::exchange(other.writer_, nullptr);
    completions_ = std::move(other.completions_);
    permits_ = std::move(other.permits_);
  }
  return *this;
}

Writer::Attempt::~Attempt() {
  if (writer_) writer_->release(*this);
}

bool Writer::Attempt::permitsValid() const {
  return std::all_of(permits_.begin(), permits_.end(), [](const Permit &permit) { return permit.valid(); });
}

bool Writer::Attempt::allowsCommitValueCache() const {
  return !permits_.empty() && std::all_of(permits_.begin(), permits_.end(), [](const Permit &permit) {
    const auto *target = permit.writeTarget();
    return target && target->commitValueCache && permit.canCacheRead();
  });
}

void Writer::release(Attempt &attempt) {
  std::lock_guard lock(mutex_);
  --activeCommits_;
  attempt.writer_ = nullptr;
}

CoTask<void> Writer::finish(Attempt &attempt) {
  const auto count = attempt.completions_.size();
  if (!count) co_return;
  // Each request belongs to this transaction. A failure leaves only server
  // recovery responsible for the affected registrations; there is no retry.
  auto tried = co_await folly::coro::co_awaitTry(directory_.finishBatch(std::move(attempt.completions_)));
  size_t failed = count;
  if (tried.hasException()) {
    XLOGF_EVERY_MS(WARN, 1000, "Cache finish threw: {}", tried.exception().what());
  } else {
    auto &finished = tried.value();
    if (finished && finished->size() == count) {
      failed = std::count_if(finished->begin(), finished->end(), [](const auto &item) { return !item; });
    }
  }
  if (!failed) co_return;
  finishFailed.addSample(1);
  finishAbandoned.addSample(failed, {{monitor::TagKey::kTag, "finish_failed"}});
  XLOGF_EVERY_MS(WARN, 1000, "Leaving {} cache registrations to server recovery after finish failure", failed);
}

CoTryTask<Writer::Attempt> Writer::prepare(kv::IReadWriteTransaction &transaction,
                                           std::span<const Dependency> dependencies) {
  {
    std::lock_guard lock(mutex_);
    if (!accepting_) co_return makeError(RPCCode::kRequestRefused, "cache writer is stopped");
    ++activeCommits_;
  }
  Attempt attempt;
  attempt.writer_ = this;
  // Own begin through its terminal outcome, including a lost ACK. The caller
  // checks cancellation again before starting the business commit.
  auto prepared = co_await folly::coro::co_awaitTry(
      folly::coro::co_withCancellation(folly::CancellationToken{}, prepareImpl(transaction, dependencies, attempt)));
  if (prepared.hasException()) {
    // An exception also leaves already-submitted begins uncertain, while this
    // business transaction is known not to have reached commit yet.
    co_await abandon(std::move(attempt));
    prepared.exception().throw_exception();
  }
  auto &result = prepared.value();
  if (!result) {
    co_await abandon(std::move(attempt));
    co_return makeError(std::move(result).error());
  }
  co_return std::move(attempt);
}

CoTryTask<void> Writer::prepareImpl(kv::IReadWriteTransaction &transaction,
                                    std::span<const Dependency> dependencies,
                                    Attempt &attempt) {
  const auto buckets = Dependency::buckets(dependencies);
  // Read once per attempt: the fences declared below and the commit fence
  // carried by registrations must agree with the FATAL check further down.
  const bool skipFences = config_.unsafe_skip_bypass_write_fences();

  // Fix the commit fence once per attempt. A hot configuration change must
  // not replace the fence of an already registered transaction. The read
  // version is fixed first so that the fences declared below cover every
  // registration or activation from here on. With the fences skipped nothing
  // can be registered (a non-BYPASS permit is fatal), so neither the read
  // version nor a commit fence is needed and no FDB request is made here.
  CommitFence commitFence;
  if (!skipFences) {
    auto readVersion = co_await transaction.getReadVersion();
    CO_RETURN_ON_ERROR(readVersion);
    if (*readVersion < 0) co_return makeError(StatusCode::kInvalidArg, "invalid transaction read version");
    const auto gap = config_.max_write_transaction_life_versions();
    if (gap) {
      if (gap >= kVersionLimit || uint64_t(*readVersion) >= kVersionLimit - gap)
        co_return makeError(StatusCode::kInvalidArg,
                            "cache write commit version bound exceeds the cache version range");
      commitFence = CommitFence::version(uint64_t(*readVersion) + gap);
    } else {
      commitFence = CommitFence::token(folly::Random::rand32(kFenceTokenCount));
    }
  }

  // Every write path, including BYPASS, declares the lifecycle fence (the
  // control key) of each shard before any registration; a token fence adds its
  // own key from the independent fence keyspace. The unsafe switch drops both.
  std::map<uint32_t, std::vector<uint64_t>> shards;
  for (auto bucket : buckets) shards[Layout::shardFor(bucket)].push_back(bucket);
  if (!skipFences) {
    for (const auto &[shard, changed] : shards)
      CO_RETURN_ON_ERROR(co_await transaction.addReadConflict(ControlKeys::control(shard)));
    if (!shards.empty() && !commitFence.isVersion())
      CO_RETURN_ON_ERROR(co_await transaction.addReadConflict(ControlKeys::fence(commitFence.value)));
  }

  // Each shard gets its own attempt id for independent completion. The server
  // also supports sharing an attempt id across shards via (attempt, shard).
  auto nextId = [this]() -> Result<AttemptId> {
    std::lock_guard lock(mutex_);
    if (nextAttempt_ == UINT64_MAX) return makeError(RPCCode::kRequestRefused, "attempt sequence exhausted");
    return AttemptId{clientId_, ++nextAttempt_};
  };

  // Collect every registration first, then send once as a batch (the RPC
  // client splits it per server). No failure retries begin in this attempt.
  std::vector<Registration> registrations;
  for (auto &[shard, changed] : shards) {
    // The permit is the only authorization source; never read F in the
    // business transaction. Wait for the next refresh instead.
    auto permit = view_.permit(shard);
    if (!permit) {
      permitMissing.addSample(1);
      co_return makeError(TransactionCode::kRetryable, "no valid cache write permit; refresh pending");
    }
    attempt.permits_.push_back(*permit);
    const auto *descriptor = permit->writeTarget();
    // Skipped fences leave nothing to fence an activation against this write,
    // and registration also needs the token a BYPASS write never declares.
    XLOGF_IF(FATAL,
             skipFences && descriptor,
             "unsafe_skip_bypass_write_fences is enabled but cache shard {} is {}",
             shard,
             magic_enum::enum_name(permit->control->mode));
    if (!descriptor) continue;  // BYPASS: commit directly
    auto id = nextId();
    CO_RETURN_ON_ERROR(id);
    registrations.push_back(Registration{*descriptor, *id, std::move(changed), commitFence});
  }
  if (registrations.empty()) co_return Void{};

  // Preserve every possible registration until the response identifies items
  // that never reached a transport. Lost ACKs still require completion.
  for (const auto &registration : registrations)
    attempt.completions_.push_back(Completion{registration.descriptor, registration.attempt, std::nullopt});
  const auto count = registrations.size();
  auto begun = co_await directory_.beginBatch(std::move(registrations));
  if (!begun) {
    beginFailed.addSample(1);
    co_return makeError(begun.error());
  }
  if (begun->size() != count) {
    beginFailed.addSample(1);
    co_return makeError(StatusCode::kDataCorruption, "cache directory begin batch size mismatch");
  }

  std::optional<Status> beginError;
  size_t pending = 0;
  for (size_t index = 0; index < count; ++index) {
    const auto &item = (*begun)[index];
    if (item.mayHaveRegistered) {
      if (pending != index) attempt.completions_[pending] = std::move(attempt.completions_[index]);
      ++pending;
    }
    if (item.status && item.mayHaveRegistered) continue;
    beginFailed.addSample(1);
    if (!beginError) {
      beginError = item.status ? Status(StatusCode::kDataCorruption, "unsent cache registration reported success")
                               : item.status.error();
    }
  }
  attempt.completions_.resize(pending);
  if (beginError) co_return makeError(*beginError);
  co_return Void{};
}

CoTask<CommitOutcome> Writer::complete(Attempt attempt,
                                       kv::IReadWriteTransaction &transaction,
                                       const Result<Void> &committed) {
  auto outcome = kv::classifyCommitOutcome(committed, true);
  if (outcome == CommitOutcome::Committed) {
    auto version = transaction.getCommittedVersionResult();
    if (version && *version >= 0) {
      for (auto &completion : attempt.completions_) completion.upperBound = uint64_t(*version);
    } else if (!attempt.completions_.empty()) {
      XLOGF(DFATAL, "Committed cache write has no version: {}", version ? "negative" : version.error().describe());
      outcome = CommitOutcome::Unknown;
    }
    (attempt.completions_.empty() ? bypassCommits : registeredCommits).addSample(1);
  }
  if (outcome != CommitOutcome::Unknown) {
    co_await folly::coro::co_withCancellation(folly::CancellationToken{}, finish(attempt));
  } else {
    // No client-side barrier or guessed upper bound: only the server can
    // recover this registration using the fence recorded by begin.
    finishAbandoned.addSample(attempt.completions_.size(), {{monitor::TagKey::kTag, "unknown"}});
  }
  co_return outcome;
}

CoTask<void> Writer::abandon(Attempt attempt) {
  co_await folly::coro::co_withCancellation(folly::CancellationToken{}, finish(attempt));
}

}  // namespace hf3fs::meta_cache_directory::client
