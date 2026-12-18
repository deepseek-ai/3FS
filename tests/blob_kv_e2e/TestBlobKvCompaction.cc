#include <algorithm>
#include <chrono>
#include <fmt/core.h>
#include <folly/ScopeGuard.h>
#include <folly/executors/GlobalExecutor.h>
#include <folly/experimental/Bits.h>
#include <folly/experimental/coro/Sleep.h>
#include <limits>
#include <map>
#include <stdexcept>

#include "common/utils/Duration.h"
#include "tests/blob_kv_e2e/BlobKvE2EFixture.h"

namespace hf3fs::testing {
using namespace hf3fs::blob_kv;
using namespace hf3fs::blob_kv::maintenance;
using Source = CompactionOptions::Source;

class BlobKvCompactionTest : public BlobKvE2EFixture {
 protected:
  // Tagged, so relocation is seen to keep every KeyRecord field but the locations.
  Result<Void> putValue(const std::string &key, const std::vector<uint8_t> &data) {
    PutReq request{.key = key, .data = data.data(), .size = data.size(), .tags = {{"source", key}}};
    auto written = putAll({&request, 1});
    RETURN_ON_ERROR(written.front());
    return Void{};
  }

  CompactionOptions options(Source source) {
    CompactionOptions result;
    result.source = source;
    result.scan.pageSize = 1;
    result.scan.chainConcurrency = 1;  // The packing window must span pages and chains.
    result.minChunkAge = 0_s;
    result.windowBytes = bkvConfig_.chunk_size();
    result.reclaim = true;
    return result;
  }

  Result<CompactionResult> compact(const CompactionOptions &options) {
    return folly::coro::blockingWait(bkvClient_->compactTable(table_, bkvConfig_, options, stop_, {}, statsDelta_));
  }

  // Values readable through the shared Client.
  void expectValues(size_t count, const std::vector<uint8_t> &data) {
    for (size_t i = 0; i < count; ++i) {
      auto actual = get(std::to_string(i));
      ASSERT_OK(actual);
      ASSERT_TRUE(actual->has_value());
      EXPECT_EQ((**actual).data, data);
    }
  }

  static CoTryTask<void> waitForSecondOutput(const std::atomic<size_t> &arrived) {
    const auto deadline = SteadyClock::now() + std::chrono::seconds(5);
    while (arrived.load() < 2) {
      if (SteadyClock::now() >= deadline) co_return makeError(StatusCode::kIOError, "Outputs did not run concurrently");
      co_await folly::coro::sleep(std::chrono::milliseconds(1));
    }
    co_return Void{};
  }

  void countOwnerReads(std::atomic<size_t> &reads) {
    keys().TEST_setBeforeBatchRead([&](std::span<const ChunkId> ids) {
      for (const auto &key : ids) {
        if (key.data().front() == KeyStoreChunkType::MetaChunk) ++reads;
      }
    });
  }

  bool hasAllocation() {
    auto pending = scanPending();
    EXPECT_TRUE(pending);
    return pending && std::any_of(pending->items.begin(), pending->items.end(), [](const auto &item) {
             return item.record.kind == PendingKind::kAllocation;
           });
  }
};

TEST_F(BlobKvCompactionTest, RejectsInvalidSelectionOptions) {
  auto opts = options(Source::kCandidates);
  for (double threshold :
       {-0.1, 0.0, 1.1, std::numeric_limits<double>::infinity(), std::numeric_limits<double>::quiet_NaN()}) {
    opts.sourceUtilizationThreshold = threshold;
    auto result = compact(opts);
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().code(), StatusCode::kInvalidArg);
  }
  opts.sourceUtilizationThreshold = 0.5;
  opts.minChunkAge = Duration{-std::chrono::seconds(1)};
  auto result = compact(opts);
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error().code(), StatusCode::kInvalidArg);
  opts.minChunkAge = 0_s;
  // Inventory relocates nothing, so it takes no source limit.
  opts.source = Source::kHddInventory;
  opts.maxSourceChunks = 1;
  auto limited = compact(opts);
  ASSERT_FALSE(limited);
  EXPECT_EQ(limited.error().code(), StatusCode::kInvalidArg);
  opts.maxSourceChunks = 0;
  // Retiring old sources' entries is for Candidate scans, from a non-negative age.
  for (const auto &[source, age] :
       {std::pair{Source::kHddRelocate, 0_s}, std::pair{Source::kCandidates, Duration{-std::chrono::seconds(1)}}}) {
    opts.source = source;
    opts.retireUnreferencedAfter = age;
    auto rejected = compact(opts);
    ASSERT_FALSE(rejected);
    EXPECT_EQ(rejected.error().code(), StatusCode::kInvalidArg);
  }
}

TEST_F(BlobKvCompactionTest, FooterLimitedSourcesSkipRelocation) {
  bkvConfig_.set_footer_reserved(8_KB);
  const std::vector<uint8_t> data(1024, 'v');
  std::vector<PutReq> puts;
  for (size_t i = 0; i < 4; ++i) {
    puts.push_back({.key = std::to_string(i),
                    .data = data.data(),
                    .size = data.size(),
                    .tags = {{"padding", std::string(bkvConfig_.footer_reserved() / 4 - 256, 'x')}}});
  }
  bkvClient_->TEST_setAbortBeforeStep(BlobKvStepType::kClose);
  auto written = folly::coro::blockingWait(bkvClient_->batchPut(table_, puts, true, std::nullopt));
  bkvClient_->TEST_setAbortBeforeStep(std::nullopt);
  for (const auto &put : written) ASSERT_OK(put);
  ASSERT_OK(pass(CandidatePassOptions::Mode::kCollect));
  std::atomic<size_t> ownerReads{0};
  countOwnerReads(ownerReads);
  for (int sweep = 0; sweep < 2; ++sweep) {
    auto skipped = compact(options(Source::kCandidates));
    ASSERT_OK(skipped);
    EXPECT_EQ(skipped->selected, 0);
    EXPECT_EQ(skipped->keysMoved, 0);
  }
  EXPECT_EQ(ownerReads, 0);  // The saved Footer length rules the pack out without a full check.

  // A saved length beyond the table's Footer budget cannot be real; it must not silently skip the source.
  {
    auto got = getMeta("0");
    ASSERT_OK(got);
    ASSERT_TRUE(got->has_value());
    const auto id = candidateId((**got).meta.locations.front().chunkUuid);
    auto current = readCandidate(id);
    ASSERT_OK(current);
    current->record.footerLength = bkvConfig_.footer_reserved() + 1;
    ASSERT_LT(current->record.footerLength, current->record.blobLength);
    ASSERT_OK(casRecord(id, serde::serialize(current->record), current->etag));
  }
  ownerReads = 0;
  auto distrusted = compact(options(Source::kCandidates));
  ASSERT_OK(distrusted);
  EXPECT_EQ(distrusted->selected, 0);
  EXPECT_GT(ownerReads, 0);  // The full check still rules out the Footer-bound pack.

  // Actual deletions free Footer space; the same old pack can become eligible again.
  const DeleteReq deletes[] = {{.key = "0"}, {.key = "1"}, {.key = "2"}};
  for (const auto &item : deleteAll(deletes)) ASSERT_OK(item);
  ASSERT_OK(pass(CandidatePassOptions::Mode::kCollect));
  ownerReads = 0;  // Deletes read KeyRecords too.
  auto sparse = compact(options(Source::kCandidates));
  ASSERT_OK(sparse);
  EXPECT_EQ(sparse->selected, 1);
  EXPECT_GT(ownerReads, 0);
  auto remaining = get("3");
  ASSERT_OK(remaining);
  ASSERT_TRUE(remaining->has_value());
}

TEST_F(BlobKvCompactionTest, FooterLimitedOutputsFinishAllocation) {
  bkvConfig_.set_footer_reserved(8_KB);
  const std::vector<uint8_t> data(1024, 'v');
  for (size_t i = 0; i < 8; ++i) {
    PutReq put{.key = std::to_string(i),
               .data = data.data(),
               .size = data.size(),
               .tags = {{"padding", std::string(bkvConfig_.footer_reserved() / 4 - 256, 'x')}}};
    bkvClient_->TEST_setAbortBeforeStep(BlobKvStepType::kClose);
    auto written = folly::coro::blockingWait(bkvClient_->batchPut(table_, {&put, 1}, true, std::nullopt));
    bkvClient_->TEST_setAbortBeforeStep(std::nullopt);
    ASSERT_OK(written.front());
  }
  ASSERT_OK(pass(CandidatePassOptions::Mode::kCollect));
  const auto before = statsDelta_;
  auto packed = compact(options(Source::kCandidates));
  ASSERT_OK(packed);
  EXPECT_EQ(packed->keysMoved, 8);
  EXPECT_EQ(packed->chunksWritten, 2);
  // Every source had a Candidate: the moved entries were retired there directly, with no RemoveRef, and counted as
  // consuming those RemoveRefs would (each output's Allocation adds them back once consumed).
  EXPECT_EQ(packed->movedRetired, 8);
  EXPECT_EQ(packed->movedFallback, 0);
  EXPECT_EQ(statsDelta_.liveKeys - before.liveKeys, -8);
  EXPECT_EQ(statsDelta_.logicalBytes - before.logicalBytes, -8 * int64_t(data.size()));
  auto pending = scanPending();
  ASSERT_OK(pending);
  // Only each output's Allocation, closed fully published.
  ASSERT_EQ(pending->items.size(), 2);
  uint32_t outputKeys = 0;
  for (const auto &item : pending->items) {
    ASSERT_EQ(item.record.kind, PendingKind::kAllocation);
    ASSERT_TRUE(item.record.outcome.has_value());
    EXPECT_TRUE(item.record.outcome->unpublishedBitmap.empty());
    outputKeys += item.record.outcome->publishedKeys;
  }
  EXPECT_EQ(outputKeys, 8);
  expectValues(8, data);
}

TEST_F(BlobKvCompactionTest, InventoryThenDispatchCompactAndDelayedDrop) {
  const std::vector<uint8_t> data(1024 * 1024, 'v');
  const std::vector<size_t> sizes{10_MB, 10_MB, 5_MB, 5_MB};
  std::vector<KeyRecord> originals;
  for (size_t i = 0; i < sizes.size(); ++i) {
    const auto key = std::to_string(i);
    ASSERT_OK(putValue(key, std::vector<uint8_t>(sizes[i], 'a' + i)));
    auto before = get(key);
    ASSERT_OK(before);
    ASSERT_TRUE(before->has_value());
    originals.push_back((**before).meta);
  }
  auto agedOnly = options(Source::kHddRelocate);
  agedOnly.windowBytes = 64_MB;
  agedOnly.sourceUtilizationThreshold = 1.0;
  agedOnly.minChunkAge = CompactionOptions{}.minChunkAge;
  EXPECT_EQ(agedOnly.minChunkAge, 20_min);
  auto fresh = compact(agedOnly);
  ASSERT_OK(fresh);
  EXPECT_EQ(fresh->selected, 0);
  EXPECT_EQ(fresh->chunksWritten, 0);
  agedOnly.minChunkAge = 0_s;
  agedOnly.source = Source::kHddInventory;
  for (int round = 0; round < 2; ++round) {
    auto registered = compact(agedOnly);
    ASSERT_OK(registered);
    EXPECT_EQ(registered->candidatesUpdated, sizes.size());
    EXPECT_EQ(registered->chunksWritten, 0);
    EXPECT_EQ(registered->keysMoved, 0);
    EXPECT_EQ(registered->blobsRemoved, 0);
    EXPECT_EQ(registered->errors, 0);
    for (size_t i = 0; i < sizes.size(); ++i) {
      auto unchanged = get(std::to_string(i));
      ASSERT_OK(unchanged);
      ASSERT_TRUE(unchanged->has_value());
      EXPECT_EQ(serde::serialize((**unchanged).meta), serde::serialize(originals[i]));
    }
  }
  agedOnly.source = Source::kHddRelocate;
  auto first = compact(agedOnly);
  ASSERT_OK(first);
  EXPECT_EQ(first->selected, sizes.size());
  EXPECT_EQ(first->chunksWritten, 2);  // Backfill packs 10+5 MiB twice; sorted next-fit would need three.
  EXPECT_EQ(first->keysMoved, sizes.size());
  EXPECT_EQ(first->bytesMoved, 30_MB);
  EXPECT_EQ(first->errors, 0);
  EXPECT_EQ(first->blobsRemoved, 0);
  ASSERT_OK(pass(CandidatePassOptions::Mode::kCollect));
  ASSERT_OK(pass(CandidatePassOptions::Mode::kCheck));
  auto young = compact(options(Source::kCandidates));
  ASSERT_OK(young);
  EXPECT_EQ(young->blobsRemoved, 0);
  for (const auto &record : originals) ASSERT_OK(ageCandidate(candidateId(record.locations.front().chunkUuid)));
  auto online = options(Source::kCandidates);
  online.reclaim = false;
  auto checked = compact(online);
  ASSERT_OK(checked);
  EXPECT_EQ(checked->blobsRemoved, 0);
  EXPECT_EQ(checked->candidatesRemoved, 0);

  // Add live candidates so the same pass dispatches both relocation and reclamation.
  bkvClient_->TEST_setAbortBeforeStep(BlobKvStepType::kClose);
  ASSERT_OK(putValue("extra-a", data));
  ASSERT_OK(putValue("extra-b", data));
  bkvClient_->TEST_setAbortBeforeStep(std::nullopt);
  ASSERT_OK(pass(CandidatePassOptions::Mode::kCollect));
  auto combined = compact(options(Source::kCandidates));
  ASSERT_OK(combined);
  EXPECT_EQ(combined->blobsRemoved, sizes.size());
  EXPECT_EQ(combined->candidatesRemoved, sizes.size());
  EXPECT_EQ(combined->keysMoved, 2);
  EXPECT_EQ(combined->chunksWritten, 1);
  EXPECT_EQ(combined->errors, 0);
  std::map<std::string, uint64_t> payloads;
  for (size_t i = 0; i < originals.size(); ++i) {
    auto after = get(std::to_string(i));
    ASSERT_OK(after);
    ASSERT_TRUE(after->has_value());
    EXPECT_EQ((**after).data, std::vector<uint8_t>(sizes[i], 'a' + i));
    const auto &record = (**after).meta;
    EXPECT_NE(record.locations.front().chunkUuid, originals[i].locations.front().chunkUuid);
    auto expected = originals[i];
    expected.locations = record.locations;
    EXPECT_EQ(serde::serialize(record), serde::serialize(expected));
    payloads[record.locations.front().chunkUuid] += sizes[i];
  }
  ASSERT_EQ(payloads.size(), 2);
  for (const auto &[uuid, bytes] : payloads) EXPECT_EQ(bytes, 15_MB);
  auto retry = compact(options(Source::kCandidates));
  ASSERT_OK(retry);
  EXPECT_EQ(retry->keysMoved, 0);
  EXPECT_EQ(retry->blobsRemoved, 0);
}

TEST_F(BlobKvCompactionTest, ClosedSmallAllocationsFeedCompaction) {
  const std::vector<uint8_t> small(1_MB, 's');
  const std::vector<uint8_t> boundary(bkvConfig_.chunkDataCapacity() / 2, 'b');
  const std::vector<uint8_t> multipart(bkvConfig_.chunkDataCapacity() + 1, 'm');
  ASSERT_OK(putValue("small-a", small));
  ASSERT_OK(putValue("small-b", small));
  ASSERT_OK(putValue("boundary", boundary));
  ASSERT_OK(putValue("multipart", multipart));
  auto pending = scanPending();
  ASSERT_OK(pending);
  ASSERT_EQ(pending->items.size(), 4);
  for (const auto &item : pending->items) {
    EXPECT_EQ(item.record.kind, PendingKind::kAllocation);
    EXPECT_TRUE(item.record.keys.empty());
    ASSERT_TRUE(item.record.outcome.has_value());
    EXPECT_TRUE(item.record.outcome->unpublishedBitmap.empty());
  }
  // Only the two small single-chunk groups are registered.
  auto collected = pass(CandidatePassOptions::Mode::kCollect);
  ASSERT_OK(collected);
  EXPECT_EQ(collected->pendingFinished, 4);
  EXPECT_EQ(collected->updated, 2);
  auto result = compact(options(Source::kCandidates));
  ASSERT_OK(result);
  EXPECT_EQ(result->keysMoved, 2);
  EXPECT_EQ(result->chunksWritten, 1);
  EXPECT_EQ(result->errors, 0);
  for (const auto &key : {"small-a", "small-b", "boundary", "multipart"}) {
    auto got = get(key);
    ASSERT_OK(got);
    ASSERT_TRUE(got->has_value());
    EXPECT_EQ((**got).data,
              key == std::string_view("boundary")    ? boundary
              : key == std::string_view("multipart") ? multipart
                                                     : small);
  }
}

TEST_F(BlobKvCompactionTest, InventoryRechecksRegisteredFullChunks) {
  const std::vector<uint8_t> original(10_MB, 'o');
  bkvClient_->TEST_setAbortBeforeStep(BlobKvStepType::kClose);
  ASSERT_OK(putValue("overwritten", original));
  bkvClient_->TEST_setAbortBeforeStep(std::nullopt);
  auto before = get("overwritten");
  ASSERT_OK(before);
  ASSERT_TRUE(before->has_value());
  const std::string oldChunk = (**before).meta.locations.front().chunkUuid;
  ASSERT_OK(pass(CandidatePassOptions::Mode::kCollect));
  const std::vector<uint8_t> replacement(1024, 'n');
  ASSERT_OK(putValue("overwritten", replacement));
  // Leave RemoveRef unconsumed: the registered source still looks more than half full.
  auto skipped = compact(options(Source::kCandidates));
  ASSERT_OK(skipped);
  EXPECT_EQ(skipped->selected, 0);
  auto inventory = compact(options(Source::kHddRelocate));
  ASSERT_OK(inventory);
  EXPECT_EQ(inventory->errors, 0);
  EXPECT_EQ(inventory->blobsRemoved, 0);
  ASSERT_OK(ageCandidate(candidateId(oldChunk)));
  auto reclaimed = compact(options(Source::kCandidates));
  ASSERT_OK(reclaimed);
  EXPECT_EQ(reclaimed->blobsRemoved, 1);  // Inventory observations use the same grace and fresh check.
  ASSERT_OK(pass(CandidatePassOptions::Mode::kCollect));
  reclaimed = compact(options(Source::kCandidates));
  ASSERT_OK(reclaimed);
  EXPECT_EQ(reclaimed->blobsRemoved, 0);
  auto after = get("overwritten");
  ASSERT_OK(after);
  ASSERT_TRUE(after->has_value());
  EXPECT_EQ((**after).data, replacement);
}

TEST_F(BlobKvCompactionTest, InventoryRetiresUnreferencedEntries) {
  // One pack holds a live, a deleted and an overwritten key. Their RemoveRefs stay unconsumed, like lost hints.
  const std::vector<uint8_t> data(1024, 'u');
  const std::vector<std::string> names{"live", "deleted", "overwritten"};
  std::vector<PutReq> puts;
  for (const auto &name : names) puts.push_back({.key = name, .data = data.data(), .size = data.size()});
  for (const auto &put : putAll(puts)) ASSERT_OK(put);
  std::vector<uint64_t> offsets;
  std::optional<Uuid> uuid;
  for (const auto &name : names) {
    auto got = get(name);
    ASSERT_OK(got);
    ASSERT_TRUE(got->has_value());
    const auto &location = (**got).meta.locations.front();
    auto chunk = uuidFromLocation(location);
    ASSERT_OK(chunk);
    if (!uuid) uuid = *chunk;
    ASSERT_EQ(*chunk, *uuid);
    offsets.push_back(uint64_t(location.offset));
  }
  const ChunkId id = makeCandidateChunkId(table_, *uuid);
  // Two multipart values, one Blob per part; one is later overwritten, so its parts lose their only reference.
  const std::vector<uint8_t> large(bkvConfig_.chunkDataCapacity() + 1, 'L');
  std::map<std::string, std::vector<Uuid>> parts;
  for (const auto &name : {"large-live", "large-overwritten"}) {
    ASSERT_OK(putValue(name, large));
    auto got = get(name);
    ASSERT_OK(got);
    ASSERT_TRUE(got->has_value());
    ASSERT_EQ((**got).meta.locations.size(), 2);
    for (const auto &location : (**got).meta.locations) {
      auto part = uuidFromLocation(location);
      ASSERT_OK(part);
      parts[name].push_back(*part);
    }
  }
  ASSERT_OK(del("deleted"));
  ASSERT_OK(putValue("overwritten", std::vector<uint8_t>(data.size(), 'n')));
  ASSERT_OK(putValue("large-overwritten", data));
  // Whether each part Blob of `name` has a Candidate whose single entry is retired.
  const auto partsRetired = [&](const std::string &name) -> Result<std::vector<bool>> {
    std::vector<bool> retired;
    for (const auto &part : parts.at(name)) {
      CHECK_RESULT(read, readRecord(makeCandidateChunkId(table_, part)));
      if (!read.found) {
        retired.push_back(false);
        continue;
      }
      CHECK_RESULT(record, decodeCandidate(read));
      retired.push_back(record.fullyRetired());
    }
    return retired;
  };
  // Retirement bits of the three entries, in `names` order.
  const auto retiredBits = [&]() -> Result<std::vector<bool>> {
    CHECK_RESULT(current, readCandidate(id));
    const auto &record = current.record;
    std::vector<bool> bits;
    for (const auto offset : offsets) {
      const auto entry = std::lower_bound(record.offsets.begin(), record.offsets.end(), offset);
      bits.push_back(folly::Bits<uint64_t>::test(record.retired.data(), entry - record.offsets.begin()));
    }
    return bits;
  };

  auto inventory = options(Source::kHddReconcile);
  inventory.minChunkAge = CompactionOptions{}.minChunkAge;
  auto young = compact(inventory);
  ASSERT_OK(young);
  EXPECT_EQ(young->candidatesUpdated, 0);
  EXPECT_EQ(young->entriesRetired, 0);
  EXPECT_FALSE(retiredBits());

  inventory.minChunkAge = 0_s;
  inventory.source = Source::kHddInventory;
  auto observed = compact(inventory);
  ASSERT_OK(observed);
  EXPECT_EQ(observed->entriesRetired, 0);
  auto bits = retiredBits();
  ASSERT_OK(bits);
  EXPECT_EQ(*bits, (std::vector<bool>{false, false, false}));

  inventory.source = Source::kHddReconcile;
  // The first pass runs in one-page steps over the inventory chains, as a leak sweep does: two pack entries and two
  // parts. A repeated whole pass finds the bits already set.
  const auto sweepInSteps = [&]() -> Result<CompactionResult> {
    auto chains = bkvClient_->chunkStore().allVersionChains(bkvConfig_.chunk_chain_table_id());
    RETURN_ON_ERROR(chains);
    std::vector<ChainScanCursor> cursors(chains->size());
    auto stepped = inventory;
    stepped.scan.pagesPerChain = 1;
    CompactionResult total;
    for (size_t steps = 0; !scanComplete(cursors); ++steps) {
      if (steps > 64) return makeError(StatusCode::kFoundBug, "Leak sweep steps did not finish");
      CHECK_RESULT(step,
                   folly::coro::blockingWait(
                       bkvClient_->compactTable(table_, bkvConfig_, stepped, stop_, cursors, statsDelta_)));
      total += step;
    }
    return total;
  };
  for (const bool stepped : {true, false}) {
    const uint64_t expected = stepped ? 4 : 0;
    auto reconciled = stepped ? sweepInSteps() : compact(inventory);
    ASSERT_OK(reconciled);
    EXPECT_GT(reconciled->entriesChecked, expected);
    EXPECT_EQ(reconciled->errors, 0);
    EXPECT_EQ(reconciled->blobsRemoved, 0);
    EXPECT_EQ(reconciled->entriesRetired, expected);
    bits = retiredBits();
    ASSERT_OK(bits);
    EXPECT_EQ(*bits, (std::vector<bool>{false, true, true}));
    auto overwrittenParts = partsRetired("large-overwritten");
    ASSERT_OK(overwrittenParts);
    EXPECT_EQ(*overwrittenParts, (std::vector<bool>{true, true}));
    auto liveParts = partsRetired("large-live");  // Referenced parts get no Candidate at all.
    ASSERT_OK(liveParts);
    EXPECT_EQ(*liveParts, (std::vector<bool>{false, false}));
  }
  for (const auto &[name, expected] : {std::pair{"live", data}, std::pair{"large-live", large}}) {
    auto after = get(name);
    ASSERT_OK(after);
    ASSERT_TRUE(after->has_value());
    EXPECT_EQ((**after).data, expected);
  }
}

TEST_F(BlobKvCompactionTest, OldSourcesRetireUnreferencedEntriesWhileRelocating) {
  // Packs of a live and two deleted keys. The deletes' RemoveRefs stay unconsumed, like lost hints.
  const std::vector<uint8_t> data(1024, 'r');
  struct Pack {
    ChunkId candidate;
    std::vector<uint64_t> offsets;  // Live first.
  };
  const auto writePack = [&](const std::string &prefix) -> Result<Pack> {
    const std::vector<std::string> names{prefix + "live", prefix + "gone-1", prefix + "gone-2"};
    std::vector<PutReq> puts;
    for (const auto &name : names) puts.push_back({.key = name, .data = data.data(), .size = data.size()});
    for (auto &put : putAll(puts)) RETURN_ON_ERROR(put);
    Pack pack;
    std::optional<Uuid> uuid;
    for (const auto &name : names) {
      CHECK_RESULT(got, get(name));
      if (!got) return makeError(StatusCode::kFoundBug, "Missing value");
      const auto &location = got->meta.locations.front();
      CHECK_RESULT(chunk, uuidFromLocation(location));
      if (uuid && chunk != *uuid) return makeError(StatusCode::kFoundBug, "Not one pack");
      uuid = chunk;
      pack.offsets.push_back(uint64_t(location.offset));
    }
    pack.candidate = makeCandidateChunkId(table_, *uuid);
    RETURN_ON_ERROR(del(names[1]));
    RETURN_ON_ERROR(del(names[2]));
    return pack;
  };
  const auto retiredBits = [&](const Pack &pack) -> Result<std::vector<bool>> {
    CHECK_RESULT(current, readCandidate(pack.candidate));
    const auto &record = current.record;
    std::vector<bool> bits;
    for (const auto offset : pack.offsets) {
      const auto entry = std::lower_bound(record.offsets.begin(), record.offsets.end(), offset);
      bits.push_back(folly::Bits<uint64_t>::test(record.retired.data(), entry - record.offsets.begin()));
    }
    return bits;
  };
  auto inventory = options(Source::kHddInventory);
  auto opts = options(Source::kCandidates);
  opts.reclaim = false;

  // Old enough: each pack retires its two deleted entries, and its live key moves and is retired with them.
  std::vector<Pack> packs;
  for (const auto *prefix : {"a-", "b-"}) {
    auto pack = writePack(prefix);
    ASSERT_OK(pack);
    packs.push_back(std::move(*pack));
  }
  ASSERT_OK(compact(inventory));  // Registers both packs without retiring anything.
  opts.retireUnreferencedAfter = 0_s;
  auto old = compact(opts);
  ASSERT_OK(old);
  EXPECT_EQ(old->errors, 0);
  EXPECT_EQ(old->keysMoved, 2);
  EXPECT_EQ(old->entriesChecked, 6);
  EXPECT_EQ(old->entriesRetired, 4);
  EXPECT_EQ(old->movedRetired, 2);
  EXPECT_EQ(old->blobsRemoved, 0);
  for (const auto &pack : packs) {
    auto bits = retiredBits(pack);
    ASSERT_OK(bits);
    EXPECT_EQ(*bits, (std::vector<bool>{true, true, true}));
  }
  // The deletes' RemoveRefs, consumed late, find the bits set already.
  ASSERT_OK(pass(CandidatePassOptions::Mode::kCollect));
  for (const auto &pack : packs) {
    auto current = readCandidate(pack.candidate);
    ASSERT_OK(current);
    EXPECT_TRUE(current->record.fullyRetired());
  }

  // Too young: a new pack only has its moved key retired, together with the output of the pass above.
  auto young = writePack("c-");
  ASSERT_OK(young);
  ASSERT_OK(compact(inventory));
  opts.retireUnreferencedAfter = 1_h;
  auto moved = compact(opts);
  ASSERT_OK(moved);
  EXPECT_EQ(moved->errors, 0);
  EXPECT_EQ(moved->keysMoved, 3);
  EXPECT_EQ(moved->entriesChecked, 0);
  EXPECT_EQ(moved->entriesRetired, 0);
  EXPECT_EQ(moved->movedRetired, 3);
  auto bits = retiredBits(*young);
  ASSERT_OK(bits);
  EXPECT_EQ(*bits, (std::vector<bool>{true, false, false}));
  for (const auto *name : {"a-live", "b-live", "c-live"}) {
    auto after = get(name);
    ASSERT_OK(after);
    ASSERT_TRUE(after->has_value());
    EXPECT_EQ((**after).data, data);
  }

  // Without a Candidate loop (candidate.interval=0) Compaction is the only reclaimer; for such tables it deletes full
  // bitmaps only. The new pack, observed empty but not full, stays.
  for (const auto &pack : packs) ASSERT_OK(ageCandidate(pack.candidate));
  opts.reclaim = true;
  opts.reclaimFullyRetiredOnly = true;
  auto reclaimed = compact(opts);
  ASSERT_OK(reclaimed);
  EXPECT_EQ(reclaimed->blobsRemoved, 2);
  for (const auto &pack : packs) {
    auto removed = readRecord(pack.candidate);
    ASSERT_OK(removed);
    EXPECT_FALSE(removed->found);
  }
  auto kept = readCandidate(young->candidate);
  ASSERT_OK(kept);
  EXPECT_FALSE(kept->record.fullyRetired());
}

TEST_F(BlobKvCompactionTest, SourcesWithoutCandidateFallBackToMergedRemoveRefs) {
  const std::vector<uint8_t> data(5_MB, 'f');
  std::vector<ChunkId> sources;
  for (const auto *name : {"fallback-0", "fallback-1"}) {
    ASSERT_OK(putValue(name, data));
    auto got = get(name);
    ASSERT_OK(got);
    ASSERT_TRUE(got->has_value());
    sources.push_back(candidateId((**got).meta.locations.front().chunkUuid));
  }
  // The HDD scan registers its sources; drop those Candidates before the moves publish.
  auto relocate = options(Source::kHddRelocate);
  relocate.sourceUtilizationThreshold = 1.0;
  relocate.TEST_beforeKeyPublish = [&]() -> CoTryTask<void> {
    std::vector<KeyStore::RemoveOp> removes;
    for (const auto &id : sources) removes.push_back({.chunkId = id, .result = Status::OK});
    CO_RETURN_ON_ERROR(co_await keys().batchRemove(table_, removes, {}, Deadline::infinite()));
    for (auto &op : removes) {
      if (!op.result.isOK()) co_return makeError(std::move(op.result));
    }
    co_return Void{};
  };
  const auto before = statsDelta_;
  auto moved = compact(relocate);
  ASSERT_OK(moved);
  EXPECT_EQ(moved->keysMoved, 2);
  EXPECT_EQ(moved->movedRetired, 0);
  EXPECT_EQ(moved->movedFallback, 2);
  EXPECT_EQ(statsDelta_.liveKeys, before.liveKeys);  // Counted when the RemoveRef is consumed.
  // Both moved keys' hints share one RemoveRef.
  auto pending = scanPending();
  ASSERT_OK(pending);
  size_t removeRefs = 0;
  for (const auto &item : pending->items) {
    if (item.record.kind != PendingKind::kRemoveRef) continue;
    ++removeRefs;
    EXPECT_EQ(item.record.keys.size(), 2u);
    EXPECT_EQ(item.record.refs.size(), 2u);
  }
  EXPECT_EQ(removeRefs, 1u);
  ASSERT_OK(pass(CandidatePassOptions::Mode::kCollect));
  // The two keys once: the puts' and the output's Allocations add four, the RemoveRef takes the moved two back.
  EXPECT_EQ(statsDelta_.liveKeys - before.liveKeys, 2);
  for (const auto &id : sources) {
    auto retired = readCandidate(id);
    ASSERT_OK(retired);
    EXPECT_TRUE(retired->record.fullyRetired());
  }
  for (const auto *name : {"fallback-0", "fallback-1"}) {
    auto got = get(name);
    ASSERT_OK(got);
    ASSERT_TRUE(got->has_value());
    EXPECT_EQ((**got).data, data);
  }
}

TEST_F(BlobKvCompactionTest, EmptySourceObservationAvoidsRepeatedInspectionButKeepsGrace) {
  const std::vector<uint8_t> data(1024, 'z');
  ASSERT_OK(putValue("empty-source", data));
  auto original = get("empty-source");
  ASSERT_OK(original);
  ASSERT_TRUE(original->has_value());
  const auto id = candidateId((**original).meta.locations.front().chunkUuid);
  auto inventory = options(Source::kHddInventory);
  ASSERT_OK(compact(inventory));
  ASSERT_OK(del("empty-source"));

  // Leave RemoveRef unconsumed: the bitmap and positive inventory observation are both stale.
  auto opts = options(Source::kCandidates);
  opts.reclaim = false;
  auto first = compact(opts);
  ASSERT_OK(first);
  EXPECT_EQ(first->candidatesUpdated, 1);
  EXPECT_EQ(first->blobsRemoved, 0);
  auto observed = readCandidate(id);
  ASSERT_OK(observed);
  const auto &record = observed->record;
  EXPECT_TRUE(record.observationComplete);
  EXPECT_EQ(record.liveBytes, 0);
  EXPECT_NE(record.unreferencedSinceUs, 0);
  EXPECT_EQ(record.estimatedLiveBytes(), data.size());  // Observation never rewrites retirement bits.

  std::atomic<size_t> ownerReads{0};
  countOwnerReads(ownerReads);
  auto repeated = compact(opts);
  ASSERT_OK(repeated);
  EXPECT_EQ(repeated->candidatesUpdated, 0);
  EXPECT_EQ(ownerReads, 0);
  auto young = pass(CandidatePassOptions::Mode::kReclaim);
  ASSERT_OK(young);
  EXPECT_EQ(young->blobsRemoved, 0);
  EXPECT_EQ(ownerReads, 0);
  ASSERT_OK(ageCandidate(id));
  {
    const uint64_t defaultTimeoutUs = bkvClientConfig_.default_timeout_us();
    const uint64_t maxTimeoutUs = bkvClientConfig_.max_timeout_us();
    SCOPE_EXIT {
      bkvClientConfig_.set_default_timeout_us(defaultTimeoutUs);
      bkvClientConfig_.set_max_timeout_us(maxTimeoutUs);
    };
    bkvClientConfig_.set_default_timeout_us((100_ms).asUs().count());
    bkvClientConfig_.set_max_timeout_us((100_ms).asUs().count());
    auto expired = options(Source::kCandidates);
    expired.scan.timeoutUs = (1_h).asUs().count();
    expired.TEST_beforeSourceRead = []() -> CoTryTask<void> {
      co_await folly::coro::sleep(std::chrono::milliseconds(100));
      co_return Void{};
    };
    auto timedOut = compact(expired);
    ASSERT_OK(timedOut);
    EXPECT_EQ(timedOut->errors, 1);
    EXPECT_EQ(timedOut->blobsRemoved, 0);
    EXPECT_EQ(ownerReads, 0);  // Reclaim must not renew the expired source deadline.
  }
  auto reclaimed = compact(options(Source::kCandidates));
  ASSERT_OK(reclaimed);
  EXPECT_EQ(reclaimed->blobsRemoved, 1);
  EXPECT_GT(ownerReads, 0);  // Due reclaim must still inspect the current KeyRecord.
}

TEST_F(BlobKvCompactionTest, OriginalEtagRejectsConcurrentDeleteAndOverwrite) {
  const std::vector<uint8_t> data(1024 * 1024, 'o');
  const std::vector<uint8_t> replacement(1024, 'n');
  for (size_t i = 0; i < 6; ++i) ASSERT_OK(putValue(std::to_string(i), data));
  ASSERT_OK(pass(CandidatePassOptions::Mode::kCollect));
  std::vector<std::string> victims;
  bool injected = false;
  keys().TEST_setBeforeBatchRead([&](std::span<const ChunkId> ids) {
    if (injected || ids.empty() || ids.front().data().front() != KeyStoreChunkType::MetaChunk) return;
    if (victims.size() < 2) {
      // These first two singleton sources remain in the packing window at the third read.
      for (size_t i = 0; i < 6; ++i) {
        if (ids.front() == makeMetaChunkId(table_, std::to_string(i))) victims.push_back(std::to_string(i));
      }
      return;
    }
    injected = true;
    ASSERT_OK(del(victims.front()));
    ASSERT_OK(putValue(victims.back(), replacement));
  });
  auto result = compact(options(Source::kCandidates));
  keys().TEST_setBeforeBatchRead({});
  ASSERT_OK(result);
  ASSERT_TRUE(injected);
  EXPECT_EQ(result->conflicts, 2);
  EXPECT_EQ(result->keysMoved, 4);
  EXPECT_EQ(result->errors, 0);
  auto deleted = get(victims.front());
  ASSERT_OK(deleted);
  EXPECT_FALSE(deleted->has_value());
  auto replaced = get(victims.back());
  ASSERT_OK(replaced);
  ASSERT_TRUE(replaced->has_value());
  EXPECT_EQ((**replaced).data, replacement);
  EXPECT_TRUE(hasAllocation());
}

TEST_F(BlobKvCompactionTest, CarryWindowTailsAndMergeWorkers) {
  const std::vector<uint8_t> data(1_MB, 't');
  constexpr size_t kSources = 7;
  constexpr size_t kKeysPerSource = 4;
  for (const size_t workers : {1, 2}) {
    SCOPED_TRACE(workers);
    std::vector<std::string> names;
    for (size_t source = 0; source < kSources; ++source) {
      std::vector<PutReq> requests;
      for (size_t i = 0; i < kKeysPerSource; ++i) {
        names.push_back(fmt::format("{}-{}-{}", workers, source, i));
        requests.push_back({.key = names.back(), .data = data.data(), .size = data.size()});
      }
      for (const auto &result : putAll(requests)) ASSERT_OK(result);
    }
    auto opts = options(Source::kHddRelocate);
    opts.scan.chainConcurrency = workers;
    opts.windowBytes = 20_MB;
    auto result = compact(opts);
    ASSERT_OK(result);
    EXPECT_EQ(result->selected, kSources);
    EXPECT_EQ(result->keysMoved, names.size());
    EXPECT_EQ(result->chunksWritten, 2);  // 28 MiB: two packs, including when a source spans output packs.
    EXPECT_EQ(result->errors, 0);
    for (const auto &name : names) {
      auto actual = get(name);
      ASSERT_OK(actual);
      ASSERT_TRUE(actual->has_value());
      EXPECT_EQ((**actual).data, data);
    }
  }
}

TEST_F(BlobKvCompactionTest, ParallelPublicationWithSmallBufferPool) {
  const std::vector<uint8_t> data(4_MB, 'p');
  constexpr size_t kKeys = 16;
  for (size_t buffers : {1, 2}) {
    SCOPED_TRACE(buffers);
    std::vector<KeyRecord> originals;
    for (size_t i = 0; i < kKeys; ++i) {
      const auto key = std::to_string(i);
      ASSERT_OK(putValue(key, data));
      auto before = get(key);
      ASSERT_OK(before);
      ASSERT_TRUE(before->has_value());
      originals.push_back((**before).meta);
    }
    auto config = bkvClientConfig_.clone();
    config.set_chunk_buf_total(buffers * bkvConfig_.chunk_size());
    auto compactor = startClient(bkvConfig_, config);
    ASSERT_OK(compactor);
    auto opts = options(Source::kHddRelocate);
    opts.scan.chainConcurrency = 2;
    opts.windowBytes = 64_MB;
    std::atomic<size_t> active{0}, peak{0}, written{0};
    opts.TEST_publicationActive = [&](bool entered) {
      if (!entered) {
        --active;
        return;
      }
      const size_t count = ++active;
      size_t previous = peak.load();
      while (previous < count && !peak.compare_exchange_weak(previous, count)) {
      }
    };
    opts.TEST_beforeKeyPublish = [&]() -> CoTryTask<void> {
      const size_t index = written.fetch_add(1);
      if (index == 0) CO_RETURN_ON_ERROR(co_await waitForSecondOutput(written));
      co_return Void{};
    };
    auto result = folly::coro::blockingWait((*compactor)
                                                ->compactTable(table_, bkvConfig_, opts, stop_, {}, statsDelta_)
                                                .scheduleOn(folly::getGlobalCPUExecutor()));
    ASSERT_OK(result);
    EXPECT_EQ(active, 0);
    EXPECT_EQ(peak, 2);  // Across all worker flushes, not two slots per worker.
    // Full windows publish before the sweep ends. The last single-source tail stays in its original Chunk.
    EXPECT_EQ(result->keysMoved, kKeys - 1);
    EXPECT_EQ(result->bytesMoved, (kKeys - 1) * data.size());
    EXPECT_EQ(result->chunksWritten, 5);
    EXPECT_EQ(result->errors, 0);
    size_t moved = 0;
    for (size_t i = 0; i < kKeys; ++i) {
      auto after = get(std::to_string(i));
      ASSERT_OK(after);
      ASSERT_TRUE(after->has_value());
      EXPECT_EQ((**after).data, data);
      moved += (**after).meta.locations.front().chunkUuid != originals[i].locations.front().chunkUuid;
      auto expected = originals[i];
      expected.locations = (**after).meta.locations;
      EXPECT_EQ(serde::serialize((**after).meta), serde::serialize(expected));
    }
    EXPECT_EQ(moved, result->keysMoved);
    ASSERT_OK(cleanupTable(table_));
    table_ = Uuid::random();
  }
}

TEST_F(BlobKvCompactionTest, PublicationFailureDrainsAndCanRescan) {
  const std::vector<uint8_t> data(4_MB, 'f');
  constexpr size_t kKeys = 16;
  auto inventory = options(Source::kHddInventory);

  enum class Failure { kError, kStop, kTimeout, kPublicationTimeout, kException };
  for (Failure failure :
       {Failure::kError, Failure::kStop, Failure::kTimeout, Failure::kPublicationTimeout, Failure::kException}) {
    SCOPED_TRACE(static_cast<int>(failure));
    for (size_t i = 0; i < kKeys; ++i) ASSERT_OK(putValue(std::to_string(i), data));
    ASSERT_OK(compact(inventory));
    auto opts = options(Source::kCandidates);
    opts.scan.chainConcurrency = 2;
    opts.windowBytes = 64_MB;
    if (failure == Failure::kTimeout) opts.scan.timeoutUs = (5_s).asUs().count();
    const uint64_t defaultTimeoutUs = bkvClientConfig_.default_timeout_us();
    const uint64_t maxTimeoutUs = bkvClientConfig_.max_timeout_us();
    if (failure == Failure::kPublicationTimeout) {
      opts.scan.timeoutUs = (1_h).asUs().count();
      bkvClientConfig_.set_default_timeout_us((5_s).asUs().count());
      bkvClientConfig_.set_max_timeout_us((5_s).asUs().count());
    }
    // A sliced failure returns successful sibling counts and source IDs for recovery.
    std::vector<ChainScanCursor> cursors(keys().chains().size());
    std::atomic<size_t> active{0}, arrived{0}, drained{0};
    opts.TEST_publicationActive = [&](bool entered) {
      if (entered)
        ++active;
      else
        --active;
    };
    opts.TEST_beforeKeyPublish = [&]() -> CoTryTask<void> {
      const size_t index = arrived.fetch_add(1);
      if (index == 0) {
        CO_RETURN_ON_ERROR(co_await waitForSecondOutput(arrived));
        if (failure == Failure::kStop) stop_.store(true);
        if (failure == Failure::kException) throw std::runtime_error("injected publication exception");
        if (failure == Failure::kTimeout || failure == Failure::kPublicationTimeout) {
          co_await folly::coro::sleep(std::chrono::seconds(5));
          co_return Void{};  // The real deadline check must reject publication.
        }
        co_return makeError(StatusCode::kIOError, "injected publication failure");
      }
      if (index == 1) {
        SCOPE_EXIT { ++drained; };
        co_await folly::coro::sleep(std::chrono::milliseconds(50));
      }
      co_return Void{};
    };
    const auto run = [&] {
      return folly::coro::blockingWait(bkvClient_->compactTable(table_, bkvConfig_, opts, stop_, cursors, statsDelta_)
                                           .scheduleOn(folly::getGlobalCPUExecutor()));
    };
    if (failure == Failure::kException) {
      EXPECT_THROW(run(), std::runtime_error);
    } else {
      auto result = run();
      if (failure == Failure::kStop) {
        ASSERT_FALSE(result);
        EXPECT_EQ(result.error().code(), StatusCode::kInterrupted);
      } else {
        ASSERT_OK(result);
        EXPECT_GT(result->errors, 0);
        EXPECT_GE(result->chunksWritten, 2);
        EXPECT_GT(result->keysMoved, 0);
        EXPECT_FALSE(result->tailSources.empty());
      }
    }
    stop_.store(false);
    bkvClientConfig_.set_max_timeout_us(maxTimeoutUs);
    bkvClientConfig_.set_default_timeout_us(defaultTimeoutUs);
    EXPECT_EQ(active, 0);
    EXPECT_EQ(drained, 1);
    EXPECT_TRUE(hasAllocation());
    expectValues(kKeys, data);

    auto retried = compact(options(Source::kCandidates));
    ASSERT_OK(retried);
    EXPECT_EQ(retried->errors, 0);
    expectValues(kKeys, data);
    ASSERT_OK(cleanupTable(table_));
    table_ = Uuid::random();
  }
}

TEST_F(BlobKvCompactionTest, SharedPackingPublishesBeforeScanCompletion) {
  constexpr size_t kKeys = 48;
  const std::vector<uint8_t> data(1_MB, 's');
  for (size_t i = 0; i < kKeys; ++i) ASSERT_OK(putValue(std::to_string(i), data));
  auto inventory = options(Source::kHddInventory);
  ASSERT_OK(compact(inventory));

  auto opts = options(Source::kCandidates);
  opts.scan.chainConcurrency = 2;
  opts.scan.pageSize = 4;  // Each page alone is too small to fill an output Chunk.
  opts.windowBytes = 32_MB;
  opts.reclaim = false;
  std::atomic<size_t> sourceReads{0}, publications{0};
  opts.TEST_beforeSourceRead = [&]() -> CoTryTask<void> {
    ++sourceReads;
    co_return Void{};
  };
  opts.TEST_publicationActive = [&](bool entered) {
    if (entered && publications.fetch_add(1) == 0) EXPECT_LT(sourceReads.load(), kKeys);
  };
  auto result = compact(opts);
  ASSERT_OK(result);
  EXPECT_EQ(result->keysMoved, kKeys);
  EXPECT_EQ(result->errors, 0);
  EXPECT_EQ(result->chunksWritten, 4);  // 15 one-MiB entries per physical Chunk, then the sweep tail.
  expectValues(kKeys, data);
}

TEST_F(BlobKvCompactionTest, SourceReadsShareBudgetAndDrainBeforeRescan) {
  constexpr size_t kKeys = 16;
  constexpr size_t kConcurrency = 4;
  const std::vector<uint8_t> data(1_MB, 'r');
  for (size_t i = 0; i < kKeys; ++i) ASSERT_OK(putValue(std::to_string(i), data));
  auto inventory = options(Source::kHddInventory);
  ASSERT_OK(compact(inventory));

  // Scan only the more populated chain: parallelism must come from within that chain.
  const auto [begin, end] = candidateChunkRangeForTable(table_);
  std::vector<KeyStore::ListOp> lists;
  for (const auto chain : keys().chains()) {
    lists.push_back({.chainId = chain, .chunkIdBegin = begin, .chunkIdEnd = end, .maxResults = kKeys});
  }
  ASSERT_OK(folly::coro::blockingWait(keys().listChunks(lists, {}, Deadline::infinite())));
  size_t chainIndex = 0;
  for (size_t i = 0; i < lists.size(); ++i) {
    ASSERT_TRUE(lists[i].status.isOK());
    if (lists[i].results.size() > lists[chainIndex].results.size()) chainIndex = i;
  }
  ASSERT_GE(lists[chainIndex].results.size(), kConcurrency);

  auto config = bkvClientConfig_.clone();
  config.set_chunk_buf_total(bkvConfig_.chunk_size());  // All reads and publications share just one buffer.
  auto compactor = startClient(bkvConfig_, config);
  ASSERT_OK(compactor);
  auto opts = options(Source::kCandidates);
  opts.scan.pageSize = kKeys;
  opts.scan.pagesPerChain = 1;
  opts.scan.chainConcurrency = kConcurrency;
  opts.scan.timeoutUs = (1_h).asUs().count();
  opts.windowBytes = 64_MB;
  opts.reclaim = false;

  enum class Failure { kException, kTimeout, kNone };
  for (Failure failure : {Failure::kException, Failure::kTimeout, Failure::kNone}) {
    SCOPED_TRACE(static_cast<int>(failure));
    const uint64_t timeoutUs = (failure == Failure::kTimeout ? 100_ms : 5_min).asUs().count();
    config.set_default_timeout_us(timeoutUs);
    config.set_max_timeout_us(timeoutUs);
    std::vector<ChainScanCursor> cursors(keys().chains().size());
    for (auto &cursor : cursors) cursor.done = true;
    cursors[chainIndex].done = false;
    std::atomic<size_t> arrived{0}, active{0}, peak{0};
    opts.TEST_beforeSourceRead = [&]() -> CoTryTask<void> {
      const size_t count = ++active;
      SCOPE_EXIT { --active; };
      size_t previous = peak.load();
      while (previous < count && !peak.compare_exchange_weak(previous, count)) {
      }
      const size_t index = arrived.fetch_add(1);
      if (index < kConcurrency) {
        const auto deadline = SteadyClock::now() + std::chrono::seconds(5);
        while (arrived.load() < kConcurrency) {
          if (SteadyClock::now() >= deadline)
            co_return makeError(StatusCode::kIOError, "Source reads did not run concurrently");
          co_await folly::coro::sleep(std::chrono::milliseconds(1));
        }
        if (failure == Failure::kException && index == 0) throw std::runtime_error("injected source read exception");
        co_await folly::coro::sleep(std::chrono::milliseconds(20));
      }
      if (failure == Failure::kTimeout) {
        // Expire every source's real deadline, while the one-hour scan remains valid.
        co_await folly::coro::sleep(std::chrono::milliseconds(100));
      }
      co_return Void{};
    };
    const auto run = [&] {
      return folly::coro::blockingWait((*compactor)
                                           ->compactTable(table_, bkvConfig_, opts, stop_, cursors, statsDelta_)
                                           .scheduleOn(folly::getGlobalCPUExecutor()));
    };
    if (failure == Failure::kException) {
      EXPECT_THROW(run(), std::runtime_error);
      EXPECT_FALSE(cursors[chainIndex].end.has_value());
      EXPECT_FALSE(cursors[chainIndex].done);
    } else {
      auto result = run();
      ASSERT_OK(result);
      if (failure == Failure::kTimeout) {
        EXPECT_EQ(result->keysMoved, 0);
        EXPECT_EQ(result->chunksWritten, 0);
        EXPECT_EQ(result->errors, lists[chainIndex].results.size());
      } else {
        EXPECT_EQ(result->keysMoved, lists[chainIndex].results.size());
        EXPECT_EQ(result->errors, 0);
      }
      EXPECT_EQ(result->conflicts, 0);
      EXPECT_TRUE(cursors[chainIndex].done);
    }
    EXPECT_EQ(active, 0);
    EXPECT_EQ(peak, kConcurrency);
    expectValues(kKeys, data);
  }
}

TEST_F(BlobKvCompactionTest, ConcurrentRevisionsDoNotDuplicateFooterKeys) {
  const std::vector<uint8_t> data(1024, 'd');
  std::map<ChunkId, std::string> versions;
  for (size_t i = 0; i < 2; ++i) {
    ASSERT_OK(putValue("key", data));
    auto current = get("key");
    ASSERT_OK(current);
    ASSERT_TRUE(current->has_value());
    const auto &record = (**current).meta;
    auto uuid = uuidFromLocation(record.locations.front());
    ASSERT_OK(uuid);
    versions.emplace(makeCandidateChunkId(table_, *uuid), serde::serialize(record));
  }
  ASSERT_OK(putValue("other", data));
  size_t injected = 0;
  // Inventory reads each source Candidate before its owners. Publish that source's
  // revision so the same window observes both versions, regardless of scan order.
  keys().TEST_setBeforeBatchRead([&](std::span<const ChunkId> ids) {
    if (ids.size() != 1) return;
    const auto it = versions.find(ids.front());
    if (it == versions.end()) return;
    ++injected;
    ASSERT_OK(writeRecord(makeMetaChunkId(table_, "key"), it->second));
  });
  auto result = compact(options(Source::kHddRelocate));
  keys().TEST_setBeforeBatchRead({});
  ASSERT_OK(result);
  EXPECT_EQ(injected, 2);
  EXPECT_EQ(result->selected, 3);
  EXPECT_EQ(result->chunksWritten, 1);
  EXPECT_EQ(result->keysMoved, 1);
  EXPECT_EQ(result->conflicts, 1);
  EXPECT_EQ(result->errors, 0);
  // A follow-up pass must accept the new Footer, including its unpublished member.
  ASSERT_OK(pass(CandidatePassOptions::Mode::kCollect));
  auto retry = compact(options(Source::kCandidates));
  ASSERT_OK(retry);
  EXPECT_EQ(retry->errors, 0);
  for (const auto &key : {"key", "other"}) {
    auto actual = get(key);
    ASSERT_OK(actual);
    ASSERT_TRUE(actual->has_value());
    EXPECT_EQ((**actual).data, data);
  }
}

TEST_F(BlobKvCompactionTest, SourceLimitCancellationAndMultipart) {
  const std::vector<uint8_t> data(1024, 's');
  for (size_t i = 0; i < 6; ++i) ASSERT_OK(putValue(std::to_string(i), data));
  const std::vector<uint8_t> large(bkvConfig_.chunkDataCapacity() + 1, 'l');
  ASSERT_OK(putValue("multipart", large));
  removeClosedAllocations();
  auto limit = options(Source::kHddRelocate);
  limit.maxSourceChunks = 4;
  stop_.store(true);
  auto stopped = compact(limit);
  ASSERT_FALSE(stopped);
  EXPECT_EQ(stopped.error().code(), StatusCode::kInterrupted);
  stop_.store(false);
  auto chains = hddChains(flat::ChainTableVersion(1));
  std::reverse(chains.begin(), chains.end());
  auto appended = appendHddChainTable(chains);
  ASSERT_OK(appended);
  const auto version = *appended;
  auto current = bkvConfig_.clone();
  current.set_chunk_chain_table_version(version);
  auto started = startClient(current, bkvClientConfig_);
  ASSERT_OK(started);
  auto &writer = **started;
  // The table retains its creation version; the output must use the runtime's write route.
  auto result = folly::coro::blockingWait(writer.compactTable(table_, bkvConfig_, limit, stop_, {}, statsDelta_));
  ASSERT_OK(result);
  EXPECT_EQ(result->selected, 4);
  EXPECT_EQ(result->keysMoved, 4);
  EXPECT_EQ(result->chunksWritten, 1);
  EXPECT_EQ(result->errors, 0);
  size_t moved = 0;
  for (size_t i = 0; i < 6; ++i) {
    GetReq request{.key = std::to_string(i)};
    auto reads = folly::coro::blockingWait(writer.batchGet(table_, {&request, 1}, false, std::nullopt));
    auto &actual = reads.front();
    ASSERT_OK(actual);
    ASSERT_TRUE(actual->has_value());
    EXPECT_EQ((**actual).data, data);
    moved += (**actual).meta.chunkChainTableVersion == version.toUnderType();
  }
  EXPECT_EQ(moved, 4);
  auto pending = scanPending();
  ASSERT_OK(pending);
  size_t allocations = 0;
  for (const auto &item : pending->items) {
    if (item.record.kind != PendingKind::kAllocation) continue;
    ++allocations;
    EXPECT_EQ(item.record.chunkChainTableVersion, version.toUnderType());
    EXPECT_TRUE(item.record.outcome.has_value());
  }
  EXPECT_EQ(allocations, 1);  // The output's closed Allocation.
  auto after = get("multipart");
  ASSERT_OK(after);
  ASSERT_TRUE(after->has_value());
  EXPECT_EQ((**after).data, large);
}

TEST_F(BlobKvCompactionTest, MultiPageSlicesResumeAndRetry) {
  constexpr size_t kKeys = 12;
  const std::vector<uint8_t> data(1024, 's');
  bkvClient_->TEST_setAbortBeforeStep(BlobKvStepType::kClose);
  for (size_t i = 0; i < kKeys; ++i) ASSERT_OK(putValue(std::to_string(i), data));
  bkvClient_->TEST_setAbortBeforeStep(std::nullopt);

  std::vector<ChainScanCursor> cursors(keys().chains().size());
  CandidatePassOptions pending;
  pending.pendingMinAge = 0_s;
  pending.scan.pageSize = 1;
  pending.scan.pagesPerChain = 2;
  uint64_t cleaned = 0;
  for (size_t i = 0; i < kKeys && !scanComplete(cursors); ++i) {
    auto result = folly::coro::blockingWait(
        bkvClient_->maintainCandidates(table_, bkvConfig_, pending, stop_, cursors, statsDelta_));
    ASSERT_OK(result);
    EXPECT_LE(result->scanned, cursors.size() * pending.scan.pagesPerChain);
    cleaned += result->pendingFinished;
  }
  EXPECT_TRUE(scanComplete(cursors));
  EXPECT_EQ(cleaned, kKeys);
  std::fill(cursors.begin(), cursors.end(), ChainScanCursor{});
  auto opts = options(Source::kCandidates);
  opts.reclaim = false;
  opts.scan.pagesPerChain = 2;
  opts.scan.timeoutUs = 1;
  auto expired =
      folly::coro::blockingWait(bkvClient_->compactTable(table_, bkvConfig_, opts, stop_, cursors, statsDelta_));
  ASSERT_OK(expired);
  EXPECT_GT(expired->errors, 0);
  for (auto &cursor : cursors) {
    EXPECT_FALSE(cursor.done);
    EXPECT_FALSE(cursor.end);
    cursor.retryAfter = {};
  }
  opts.scan.timeoutUs = 30'000'000;
  uint64_t moved = 0;
  uint64_t written = 0;
  std::vector<ChunkId> tail;
  std::optional<std::string> replaced;
  const std::vector<uint8_t> replacement(data.size(), 'r');
  for (size_t i = 0; i < kKeys && !scanComplete(cursors); ++i) {
    opts.tailSources = tail;
    if (i == 1) {
      keys().TEST_setAfterListChunks(
          [](auto ops) { ops.front().status = Status(StatusCode::kIOError, "compaction slice retry"); });
    }
    auto result =
        folly::coro::blockingWait(bkvClient_->compactTable(table_, bkvConfig_, opts, stop_, cursors, statsDelta_));
    keys().TEST_setAfterListChunks({});
    ASSERT_OK(result);
    if (i == 1) {
      EXPECT_GT(result->errors, 0);
      for (auto &cursor : cursors) cursor.retryAfter = {};
    } else {
      EXPECT_EQ(result->errors, 0);
    }
    EXPECT_LE(result->scanned, opts.scan.chainConcurrency * opts.scan.pagesPerChain);
    EXPECT_EQ(result->blobsRemoved, 0);
    if (!scanComplete(cursors)) EXPECT_EQ(result->chunksWritten, 0);  // A page/slice boundary must not seal this tail.
    moved += result->keysMoved;
    written += result->chunksWritten;
    tail = std::move(result->tailSources);
    if (!replaced && !tail.empty()) {
      for (size_t key = 0; key < kKeys; ++key) {
        auto before = get(std::to_string(key));
        ASSERT_OK(before);
        ASSERT_TRUE(before->has_value());
        auto uuid = uuidFromLocation((**before).meta.locations.front());
        ASSERT_OK(uuid);
        if (makeCandidateChunkId(table_, *uuid) != tail.front()) continue;
        replaced = std::to_string(key);
        ASSERT_OK(putValue(*replaced, replacement));
        break;
      }
    }
  }
  EXPECT_TRUE(scanComplete(cursors));
  ASSERT_TRUE(replaced);
  EXPECT_EQ(moved, kKeys - 1);
  EXPECT_EQ(written, 1);  // All slices share one packing tail; only the full sweep seals it.
  EXPECT_TRUE(tail.empty());
  opts.tailSources = tail;
  auto repeated =
      folly::coro::blockingWait(bkvClient_->compactTable(table_, bkvConfig_, opts, stop_, cursors, statsDelta_));
  ASSERT_OK(repeated);
  EXPECT_EQ(repeated->scanned, 0);
  for (size_t i = 0; i < kKeys; ++i) {
    auto actual = get(std::to_string(i));
    ASSERT_OK(actual);
    ASSERT_TRUE(actual->has_value());
    EXPECT_EQ((**actual).data, std::to_string(i) == *replaced ? replacement : data);
  }
}

}  // namespace hf3fs::testing
