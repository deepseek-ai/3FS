#pragma once

#include <optional>
#include <span>
#include <vector>

#include "meta_cache_directory/client/Directory.h"

namespace hf3fs::meta_cache_directory::test {

// Test seam over the batch-only production interface: doubles implement one
// item at a time (which is where faults are injected) and inherit batch forms
// that issue one call per item (for reads: per run of one descriptor).
class ItemwiseDirectory : public client::Directory {
 public:
  virtual CoTryTask<Void> begin(const ShardDescriptor &descriptor,
                                const AttemptId &attempt,
                                const std::vector<uint64_t> &buckets,
                                const CommitFence &commitFence) = 0;
  virtual CoTryTask<Void> finish(const ShardDescriptor &descriptor,
                                 const AttemptId &attempt,
                                 std::optional<uint64_t> upperBound) = 0;
  virtual CoTryTask<std::vector<uint64_t>> read(const ShardDescriptor &descriptor, std::vector<uint64_t> buckets) = 0;
  virtual CoTryTask<Void> probe(const ShardDescriptor &descriptor) = 0;

  CoTryTask<std::vector<client::BeginResult>> beginBatch(std::vector<client::Registration> requests) final {
    std::vector<client::BeginResult> results;
    results.reserve(requests.size());
    for (const auto &request : requests)
      results.emplace_back(co_await begin(request.descriptor, request.attempt, request.buckets, request.commitFence));
    co_return results;
  }
  CoTryTask<std::vector<Result<Void>>> finishBatch(std::vector<client::Completion> requests) final {
    std::vector<Result<Void>> results;
    results.reserve(requests.size());
    for (const auto &request : requests)
      results.push_back(co_await finish(request.descriptor, request.attempt, request.upperBound));
    co_return results;
  }
  // Consecutive reads of one descriptor form one item-level read.
  CoTask<void> readWords(std::span<const client::WordRead> reads, std::span<Result<uint64_t>> words) final {
    for (size_t begin = 0; begin < reads.size();) {
      auto end = begin + 1;
      while (end < reads.size() && reads[end].descriptor == reads[begin].descriptor) ++end;
      std::vector<uint64_t> buckets;
      for (auto index = begin; index < end; ++index) buckets.push_back(reads[index].bucket);
      auto result = co_await read(*reads[begin].descriptor, std::move(buckets));
      for (auto index = begin; index < end; ++index) {
        if (!result)
          words[index] = makeError(result.error());
        else if (result->size() != end - begin)
          words[index] = makeError(StatusCode::kDataCorruption, "directory read size mismatch");
        else
          words[index] = (*result)[index - begin];
      }
      begin = end;
    }
  }
  CoTryTask<std::vector<Result<Void>>> probeBatch(std::vector<ShardDescriptor> descriptors) final {
    std::vector<Result<Void>> results;
    results.reserve(descriptors.size());
    for (const auto &descriptor : descriptors) results.push_back(co_await probe(descriptor));
    co_return results;
  }
};

// Single-item calls on any Directory (the production RpcDirectory included):
// one-item batches whose single result is unwrapped. A batch of the wrong shape
// is a protocol violation.
namespace detail {
template <typename T>
Result<T> single(Result<std::vector<Result<T>>> results) {
  RETURN_ON_ERROR(results);
  if (results->size() != 1) return makeError(StatusCode::kDataCorruption, "directory batch size mismatch");
  return std::move(results->front());
}
}  // namespace detail

inline CoTryTask<Void> beginOne(client::Directory &directory,
                                const ShardDescriptor &descriptor,
                                const AttemptId &attempt,
                                std::vector<uint64_t> buckets,
                                CommitFence commitFence = CommitFence::token(0)) {
  auto results = co_await directory.beginBatch({{descriptor, attempt, std::move(buckets), commitFence}});
  CO_RETURN_ON_ERROR(results);
  if (results->size() != 1) co_return makeError(StatusCode::kDataCorruption, "directory batch size mismatch");
  co_return std::move(results->front().status);
}
inline CoTryTask<Void> finishOne(client::Directory &directory,
                                 const ShardDescriptor &descriptor,
                                 const AttemptId &attempt,
                                 std::optional<uint64_t> upperBound) {
  co_return detail::single(co_await directory.finishBatch({{descriptor, attempt, upperBound}}));
}
// Reads `buckets` of one shard in one call; the first failed word fails it.
inline CoTryTask<std::vector<uint64_t>> readOne(client::Directory &directory,
                                                const ShardDescriptor &descriptor,
                                                std::vector<uint64_t> buckets) {
  std::vector<client::WordRead> reads;
  reads.reserve(buckets.size());
  for (auto bucket : buckets) reads.push_back({&descriptor, bucket});
  std::vector<Result<uint64_t>> words(reads.size(), uint64_t{0});
  co_await directory.readWords(reads, words);
  std::vector<uint64_t> values;
  values.reserve(words.size());
  for (auto &word : words) {
    CO_RETURN_ON_ERROR(word);
    values.push_back(*word);
  }
  co_return values;
}
inline CoTryTask<uint64_t> readWord(client::Directory &directory, const ShardDescriptor &descriptor, uint64_t bucket) {
  auto values = co_await readOne(directory, descriptor, {bucket});
  CO_RETURN_ON_ERROR(values);
  if (values->size() != 1) co_return makeError(StatusCode::kDataCorruption, "directory read size mismatch");
  co_return values->front();
}
inline CoTryTask<Void> probeOne(client::Directory &directory, const ShardDescriptor &descriptor) {
  co_return detail::single(co_await directory.probeBatch({descriptor}));
}

}  // namespace hf3fs::meta_cache_directory::test
