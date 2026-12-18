#include "client/blob_kv/PackEngine.h"

#include <algorithm>
#include <bit>
#include <cassert>
#include <cstring>
#include <folly/container/F14Map.h>

#include "client/blob_kv/Metrics.h"
#include "common/serde/Serde.h"
#include "common/utils/Crc32c.h"
#include "common/utils/StatusCode.h"

namespace hf3fs::blob_kv {

namespace {

// An empty map means every key is unique; only duplicate batches need index lookups.
folly::F14FastMap<std::string_view, size_t> lastOccurrencesIfDuplicates(std::span<const PutReq> reqs) {
  folly::F14FastMap<std::string_view, size_t> lastOccurrence;
  if (reqs.size() < 2) return lastOccurrence;
  if (reqs.size() == 2) {
    if (reqs[0].key == reqs[1].key) lastOccurrence.emplace(reqs[1].key, 1);
    return lastOccurrence;
  }
  lastOccurrence.reserve(reqs.size());
  for (size_t i = 0; i < reqs.size(); ++i) lastOccurrence[reqs[i].key] = i;
  if (lastOccurrence.size() == reqs.size()) lastOccurrence.clear();
  return lastOccurrence;
}

}  // namespace

size_t allocationRecordMaxSize(size_t chunks, size_t entries) {
  constexpr size_t kMaxVarint32Bytes = 5;
  constexpr size_t kMaxVarint64Bytes = 10;
  // Kind, check mode, timestamp, two route varints and struct length. Keys/refs are empty.
  constexpr size_t kFixed = sizeof(PendingKind) + sizeof(PendingCheckMode) + sizeof(uint64_t) + 3 * kMaxVarint32Bytes;
  // The closure adds the outcome: presence, struct length, the three arrays with their counts, and the two sums.
  // entryLengths is written only for groups of at most kMaxAllocationEntryLengths entries.
  const size_t outcome = 1 + kMaxVarint32Bytes + 3 * kMaxVarint32Bytes + chunks * sizeof(uint32_t) +
                         std::min<size_t>(entries, kMaxAllocationEntryLengths) * sizeof(uint32_t) +
                         (entries + 63) / 64 * sizeof(uint64_t) + kMaxVarint32Bytes + kMaxVarint64Bytes;
  return kFixed + outcome + chunks * (sizeof(Uuid) + varint32WireSize(sizeof(Uuid)) + 2 * kMaxVarint32Bytes) +
         3 * varint32WireSize(chunks) + 2 * varint32WireSize(0);
}

PackEngine::PackEngine(const TableConfig &config)
    : config_(config) {}

Location PackEntry::buildLocation(const Uuid &chunkUuid) const {
  return Location{
      .chunkUuid = std::string(chunkUuid.asStringView()),
      .offset = Varint64(offset),
      .size = Varint64(size),
  };
}

KeyRecord PackEntry::buildSingleLocationKeyRecord(const Uuid &chunkUuid,
                                                  const std::map<std::string, std::string> &tags,
                                                  flat::ChainTableId chunkChainTableId,
                                                  flat::ChainTableVersion chunkChainTableVersion,
                                                  uint64_t createTimestampUs) const {
  assert(partIndex == 0 && partCount == 1);
  KeyRecord record;
  record.locations.push_back(buildLocation(chunkUuid));
  record.crc32 = crc32c;
  record.tags = tags;
  record.chunkChainTableId = static_cast<uint32_t>(chunkChainTableId);
  record.chunkChainTableVersion = static_cast<uint32_t>(chunkChainTableVersion);
  record.createTimestampUs = createTimestampUs;
  return record;
}

PendingRecord WriteGroupPlan::buildPendingRecord(uint64_t createTimestampUs,
                                                 flat::ChainTableId chunkChainTableId,
                                                 flat::ChainTableVersion chunkChainTableVersion) const {
  PendingRecord pending;
  pending.checkMode = PendingCheckMode::kAllKeys;
  pending.createTimestampUs = createTimestampUs;
  pending.chunkChainTableId = static_cast<uint32_t>(chunkChainTableId);
  pending.chunkChainTableVersion = static_cast<uint32_t>(chunkChainTableVersion);
  pending.chunkUuids.reserve(chunks.size());
  pending.blobLengths.reserve(chunks.size());
  pending.footerLengths.reserve(chunks.size());
  for (const auto &chunk : chunks) {
    pending.chunkUuids.emplace_back(chunk.chunkUuid.asStringView());
    pending.blobLengths.emplace_back(chunk.chunkSize);
    pending.footerLengths.emplace_back(chunk.footerBytes);
  }
  return pending;
}

KeyRecord WriteGroupPlan::buildMultipartKeyRecord(std::span<const uint32_t> partCrcs,
                                                  const std::map<std::string, std::string> &tags,
                                                  flat::ChainTableId chunkChainTableId,
                                                  flat::ChainTableVersion chunkChainTableVersion,
                                                  uint64_t createTimestampUs) const {
  assert(shape == WriteGroupShape::kMultipart);
  assert(!chunks.empty() && partCrcs.size() == chunks.size());
  KeyRecord record;
  record.locations.reserve(chunks.size());
  uint32_t valueCrc = 0;
  for (size_t i = 0; i < chunks.size(); ++i) {
    const auto &chunk = chunks[i];
    record.locations.push_back(Location{
        .chunkUuid = std::string(chunk.chunkUuid.asStringView()),
        .offset = Varint64(0),
        .size = Varint64(chunk.dataBytes),
    });
    valueCrc = i == 0 ? partCrcs[0] : crc32c::combine(valueCrc, partCrcs[i], chunk.dataBytes);
  }
  record.crc32 = valueCrc;
  record.tags = tags;
  record.chunkChainTableId = static_cast<uint32_t>(chunkChainTableId);
  record.chunkChainTableVersion = static_cast<uint32_t>(chunkChainTableVersion);
  record.createTimestampUs = createTimestampUs;
  return record;
}

std::optional<AllocationOutcome> WriteGroupPlan::buildOutcome(std::span<const Publication> publication,
                                                              uint32_t maxEntryLengths) const {
  uint64_t entries = 0;
  for (const auto &chunk : chunks) entries += chunk.entries.size();
  AllocationOutcome outcome;
  outcome.entryCounts.reserve(chunks.size());
  const bool withLengths = entries <= maxEntryLengths;
  if (withLengths) outcome.entryLengths.reserve(entries);
  std::vector<uint64_t> unpublished((entries + 63) / 64, 0);
  bool anyUnpublished = false;
  uint32_t publishedKeys = 0;
  uint64_t publishedBytes = 0;
  uint64_t entry = 0;
  for (const auto &chunk : chunks) {
    outcome.entryCounts.push_back(static_cast<uint32_t>(chunk.entries.size()));
    for (const auto &planned : chunk.entries) {
      switch (publication[planned.reqIndex]) {
        case Publication::kUncertain:
          return std::nullopt;
        case Publication::kUnpublished:
          unpublished[entry / 64] |= uint64_t(1) << (entry % 64);
          anyUnpublished = true;
          break;
        case Publication::kPublished:
          publishedBytes += planned.size;
          if (planned.partIndex == 0) ++publishedKeys;  // A multipart key counts once.
          break;
      }
      if (withLengths) outcome.entryLengths.push_back(static_cast<uint32_t>(planned.size));
      ++entry;
    }
  }
  if (anyUnpublished) outcome.unpublishedBitmap = std::move(unpublished);
  outcome.publishedKeys = publishedKeys;
  outcome.publishedBytes = publishedBytes;
  return outcome;
}

uint64_t PackEngine::sealedChunkSize(uint64_t dataBytes, uint64_t footerBytes, bool adaptiveChunkSize) const {
  const uint64_t chunkSize = config_.chunk_size();
  if (!adaptiveChunkSize) return chunkSize;
  // Preserve the configured maximum, including smaller/non-power-of-two legacy test layouts.
  return std::min(chunkSize, std::bit_ceil(std::max(uint64_t(64_KB), dataBytes + footerBytes)));
}

namespace {

bool fitsInlineMetaChunk(const PutReq &req, uint32_t maxInlineMetaChunkBytes) {
  if (maxInlineMetaChunkBytes == 0 || req.size == 0 || req.size > maxInlineMetaChunkBytes) {
    return false;
  }
  return keyRecordMaxSerdeSize(req.tags, /*numLocations=*/0) <= maxInlineMetaChunkBytes - req.size;
}

}  // namespace

PackPlan PackEngine::planPack(Uuid table, std::span<const PutReq> reqs, bool adaptiveChunkSize) const {
  assert(validateTableId(table));

  // Layout parameters are read from config exactly once, here at plan time,
  // and stamped into every PhysicalChunkPlan. All downstream consumers (fillChunk,
  // writeHddChunks) take them from the plan/packed artifact.
  //
  // Footer budget: the TailRecord (body + trailer) must fit in footer_reserved
  // so that a reader fetching the last footer_reserved bytes always gets the
  // complete record in one tail read. Chunks are padded to their sealed length:
  // the footer sits at the very tail and the gap between data and footer is
  // zero-filled at fill time.
  const uint64_t chunkDataCapacity = config_.chunkDataCapacity();
  const uint64_t maxValueSize = config_.max_value_size();
  const uint64_t footerBudget = config_.footer_reserved();
  const uint32_t effectiveInlineBudget = config_.max_inline_meta_chunk_size();
  const size_t footerBase = ChunkFooter::bodyFixedWireSize(kTableIdSize) + ChunkFooter::TRAILER_SIZE;
  const auto sealedLength = [&](uint64_t dataBytes, uint64_t footerBytes) -> uint64_t {
    return sealedChunkSize(dataBytes, footerBytes, adaptiveChunkSize);
  };

  PackPlan plan;
  const auto lastOccurrence = lastOccurrencesIfDuplicates(reqs);

  // ── Pass 1: validation. This is the single authority for the zero/inline/large/
  // normal split's terminal errors: every request that cannot be stored (bad
  // key, oversize value, tags that don't fit the footer, serde ceilings) is
  // reported here as a per-request `rejected`. Empty, inline, and large values are
  // valid and are NOT rejected — they route to dedicated paths in pass 2.
  std::vector<bool> rejected(reqs.size(), false);
  for (size_t i = 0; i < reqs.size(); i++) {
    if (!lastOccurrence.empty()) {
      const size_t last = lastOccurrence.at(reqs[i].key);
      if (i != last) {
        plan.superseded.emplace_back(i, last);
        rejected[i] = true;
        continue;
      }
    }
    auto status = validateRequestForPacking(reqs[i],
                                            chunkDataCapacity,
                                            maxValueSize,
                                            footerBase,
                                            footerBudget,
                                            effectiveInlineBudget);
    if (!status.isOK()) {
      plan.rejected.push_back(PackReject{i, std::move(status)});
      rejected[i] = true;
    }
  }

  // ── Pass 2: classification + first-fit packing of the valid requests.
  // Validation above guaranteed the invariants the packing arithmetic relies
  // on (entry fits a fresh chunk, part counts in range), so those are debug
  // asserts rather than runtime checks.
  PhysicalChunkPlan current;
  current.dataBytes = 0;
  size_t footerUsed = footerBase;

  auto sealCurrent = [&]() {
    if (!current.entries.empty()) {
      current.footerBytes = footerUsed;
      current.chunkSize = sealedLength(current.dataBytes, footerUsed);
      current.chunkUuid = Uuid::random();
      WriteGroupPlan group{
          .shape = WriteGroupShape::kPacked,
          .pendingGroupId = Uuid::random(),
      };
      group.chunks.push_back(std::move(current));
      plan.writeGroups.push_back(std::move(group));
      current = PhysicalChunkPlan{};
      current.dataBytes = 0;
      footerUsed = footerBase;
    }
  };

  for (size_t i = 0; i < reqs.size(); i++) {
    if (rejected[i]) continue;
    const auto &req = reqs[i];

    if (req.size == 0 || fitsInlineMetaChunk(req, effectiveInlineBudget)) {
      plan.inlineIndices.push_back(i);
      continue;
    }
    if (req.size > chunkDataCapacity) {
      const uint64_t partCount64 = 1 + (req.size - 1) / chunkDataCapacity;
      const auto partCount = static_cast<uint16_t>(partCount64);
      WriteGroupPlan group{
          .shape = WriteGroupShape::kMultipart,
          .pendingGroupId = Uuid::random(),
      };
      group.chunks.reserve(partCount);
      const size_t entryFooterBytes =
          ChunkFooter::entryWireSize(req.key.size(), ChunkFooter::tagsWireSize(req.tags), /*multiPart=*/true);
      assert(footerBase <= footerBudget && entryFooterBytes <= footerBudget - footerBase);
      for (uint16_t partIndex = 0; partIndex < partCount; ++partIndex) {
        const uint64_t valueOffset = static_cast<uint64_t>(partIndex) * chunkDataCapacity;
        const uint64_t partSize = std::min(chunkDataCapacity, req.size - valueOffset);
        PhysicalChunkPlan chunk{
            .chunkUuid = Uuid::random(),
            .dataBytes = partSize,
            .footerBytes = footerBase + entryFooterBytes,
            .chunkSize = sealedLength(partSize, footerBase + entryFooterBytes),
        };
        chunk.entries.push_back(PlannedEntry{
            .reqIndex = i,
            .valueOffset = valueOffset,
            .size = partSize,
            .partIndex = partIndex,
            .partCount = partCount,
        });
        group.chunks.push_back(std::move(chunk));
      }
      plan.writeGroups.push_back(std::move(group));
      continue;
    }

    // Packed small value: validation guaranteed the entry fits in a fresh chunk
    // (footerBase + entry <= footerBudget); here we decide first-fit placement.
    const size_t tagsBytes = ChunkFooter::tagsWireSize(req.tags);
    const size_t entryFooterBytes = ChunkFooter::entryWireSize(req.key.size(), tagsBytes, /*multiPart=*/false);
    assert(entryFooterBytes <= footerBudget - footerBase);
    if (current.dataBytes + req.size > chunkDataCapacity || footerUsed + entryFooterBytes > footerBudget ||
        allocationRecordMaxSize(1, current.entries.size() + 1) > config_.key_max_meta_chunk_size()) {
      sealCurrent();
    }

    current.entries.push_back(PlannedEntry{.reqIndex = i, .valueOffset = 0, .size = req.size});
    current.dataBytes += req.size;
    footerUsed += entryFooterBytes;
  }
  sealCurrent();

  // Preserve the pre-unification scheduling policy: packed groups run first so
  // small objects are not queued behind multipart writes when buffers are
  // scarce. With enough buffers both shapes still share the same round.
  std::stable_partition(plan.writeGroups.begin(), plan.writeGroups.end(), [](const auto &group) {
    return group.shape == WriteGroupShape::kPacked;
  });

  return plan;
}

Status PackEngine::validateRequestForPacking(const PutReq &req,
                                             uint64_t chunkDataCapacity,
                                             uint64_t maxValueSize,
                                             size_t footerBase,
                                             uint64_t footerBudget,
                                             uint32_t maxInlineMetaChunkBytes) const {
  // Validate the KeyRecord serde size against the KeyStore MetaChunk budget so
  // oversized tags or part lists are rejected before any HDD write or publish.
  auto checkKeyRecordSize = [&](size_t numLocations) -> Status {
    const size_t keyRecordSize = keyRecordMaxSerdeSize(req.tags, numLocations);
    if (keyRecordSize > config_.key_max_meta_chunk_size()) {
      return Status(StatusCode::kInvalidArg,
                    fmt::format("estimated KeyRecord serde size {} exceeds key_max_meta_chunk_size {}",
                                keyRecordSize,
                                config_.key_max_meta_chunk_size()));
    }
    return Status::OK;
  };

  // Key validity, non-null payload, and table max_value_size apply to every request before any inline/HDD routing.
  if (auto v = validateKey(req.key, config_.max_key_len()); v.hasError()) {
    return std::move(v.error());
  }
  if (req.size > 0 && req.data == nullptr) {
    return Status(StatusCode::kInvalidArg, fmt::format("non-empty value (size={}) has null data pointer", req.size));
  }
  if (req.size > maxValueSize) {
    return Status(StatusCode::kInvalidArg,
                  fmt::format("value size {} exceeds max_value_size {}", req.size, maxValueSize));
  }
  // Empty values skip HDD packing (0 locations, no footer entry); only the KeyRecord itself (mainly tags) must fit.
  if (req.size == 0) {
    return checkKeyRecordSize(/*numLocations=*/0);
  }
  // Inline values stay in SSD KeyStore (0 HDD locations, no footer entry) and already fit effectiveInlineBudget.
  if (fitsInlineMetaChunk(req, maxInlineMetaChunkBytes)) {
    return Status::OK;
  }
  // Every non-empty value needs a footer entry, so a footer budget that cannot
  // even hold the base record makes the whole request unstorable.
  if (footerBase > footerBudget) {
    return Status(StatusCode::kInvalidArg,
                  fmt::format("TailRecord base {} exceeds footer_reserved {}", footerBase, footerBudget));
  }
  if (req.size > chunkDataCapacity) {
    // Large values still carry their tags in a (multi-part) footer entry, so
    // validate the footer budget here as well — same terminal error the packed
    // path would raise. footerBase <= footerBudget is guaranteed above, so the
    // subtraction cannot underflow.
    if (req.tags.size() > ChunkFooter::MAX_TAG_COUNT ||
        ChunkFooter::entryWireSize(req.key.size(), ChunkFooter::tagsWireSize(req.tags), /*multiPart=*/true) >
            footerBudget - footerBase) {
      return Status(StatusCode::kInvalidArg, "tags do not fit in the chunk footer");
    }
    const uint64_t partCount64 = 1 + (req.size - 1) / chunkDataCapacity;
    if (partCount64 > UINT16_MAX) {
      return Status(StatusCode::kInvalidArg, "multi-location KeyRecord exceeds key_max_meta_chunk_size");
    }
    if (auto s = checkKeyRecordSize(partCount64); !s.isOK()) {
      return s;
    }
    if (allocationRecordMaxSize(partCount64, partCount64) > config_.key_max_meta_chunk_size()) {
      return Status(StatusCode::kInvalidArg, "PendingRecord exceeds key_max_meta_chunk_size");
    }
    return Status::OK;
  }
  // Packing seals a chunk before its closed Allocation would outgrow the limit.
  if (allocationRecordMaxSize(1, 1) > config_.key_max_meta_chunk_size()) {
    return Status(StatusCode::kInvalidArg, "PendingRecord exceeds key_max_meta_chunk_size");
  }
  if (req.tags.size() > ChunkFooter::MAX_TAG_COUNT) {
    return Status(StatusCode::kInvalidArg,
                  fmt::format("tag count {} exceeds TailRecord limit {}", req.tags.size(), ChunkFooter::MAX_TAG_COUNT));
  }
  // Together with the footer_reserved check below, this bounds per-key tags.
  if (auto s = checkKeyRecordSize(/*numLocations=*/1); !s.isOK()) {
    return s;
  }
  if (ChunkFooter::entryWireSize(req.key.size(), ChunkFooter::tagsWireSize(req.tags), /*multiPart=*/false) >
      footerBudget - footerBase) {
    return Status(StatusCode::kInvalidArg,
                  fmt::format("TailRecord base {} plus entry {} exceeds footer_reserved {}",
                              footerBase,
                              ChunkFooter::entryWireSize(req.key.size(), ChunkFooter::tagsWireSize(req.tags), false),
                              footerBudget));
  }
  return Status::OK;
}

Result<PackedChunk> PackEngine::fillChunk(Uuid table,
                                          std::span<const PutReq> reqs,
                                          const PhysicalChunkPlan &plan,
                                          uint64_t batchTimestampUs,
                                          net::RDMABuf buf) const {
  // Layout comes from the plan (stamped at plan time), not from live config —
  // pack and write must see the same layout even if config changes in between.
  if (buf.size() < plan.chunkSize) [[unlikely]] {
    return makeError(StatusCode::kInvalidArg,
                     fmt::format("chunk buffer size {} < planned chunk size {}", buf.size(), plan.chunkSize));
  }

  PackedChunk chunk;
  chunk.chunkUuid = plan.chunkUuid;
  chunk.buf = std::move(buf);
  chunk.usedDataBytes = 0;
  chunk.chunkSize = plan.chunkSize;

  chunk.entries.reserve(plan.entries.size());
  for (const auto &planned : plan.entries) {
    const auto &req = reqs[planned.reqIndex];
    if (planned.size == 0 || planned.valueOffset > req.size || planned.size > req.size - planned.valueOffset) {
      return makeError(StatusCode::kInvalidArg, "planned entry slice is outside its request");
    }

    // Checksum the destination chunk buffer after copying so concurrent caller mutation of req.data
    // cannot desynchronize the stored payload from its recorded CRC32C.
    uint64_t offset = chunk.usedDataBytes;
    std::memcpy(chunk.buf.ptr() + offset, req.data + planned.valueOffset, planned.size);
    uint32_t entryCrc32c = crc32c::checksum(chunk.buf.ptr() + offset, planned.size);

    chunk.entries.push_back(PackEntry{
        .reqIndex = planned.reqIndex,
        .offset = offset,
        .size = planned.size,
        .crc32c = entryCrc32c,
        .partIndex = planned.partIndex,
        .partCount = planned.partCount,
    });
    chunk.usedDataBytes += planned.size;
  }
  if (chunk.usedDataBytes != plan.dataBytes) {
    return makeError(StatusCode::kInvalidArg,
                     fmt::format("chunk used size {} != planned data size {}", chunk.usedDataBytes, plan.dataBytes));
  }

  RETURN_ON_ERROR(finalizeChunk(chunk, table, reqs, plan, batchTimestampUs));
  return chunk;
}

Result<Void> PackEngine::finalizeChunk(PackedChunk &chunk,
                                       Uuid table,
                                       std::span<const PutReq> reqs,
                                       const PhysicalChunkPlan &plan,
                                       uint64_t batchTimestampUs) {
  // Build footer from entries
  ChunkFooter footer;
  footer.tablePrefix = table.asStringView();
  footer.createTimestampUs = batchTimestampUs;
  footer.entries.reserve(chunk.entries.size());
  for (auto &entry : chunk.entries) {
    footer.entries.push_back(FooterEntry{
        .key = reqs[entry.reqIndex].key,
        .offset = entry.offset,
        .size = entry.size,
        .crc32 = entry.crc32c,
        .partIndex = entry.partIndex,
        .partCount = entry.partCount,
        // Tags live in the footer entry; the data region stays pure payload.
        .tags = reqs[entry.reqIndex].tags,
    });
  }

  // Sealed layout: zero-fill the gap between the data region and
  // the TailRecord, then serialize the footer so it ends exactly at chunkSize.
  const size_t footerBytes = footer.wireSize();
  if (footerBytes != plan.footerBytes) [[unlikely]] {
    return makeError(StatusCode::kFoundBug,
                     fmt::format("actual TailRecord size {} != planned size {}", footerBytes, plan.footerBytes));
  }
  if (chunk.usedDataBytes + footerBytes > plan.chunkSize) [[unlikely]] {
    return makeError(
        StatusCode::kInvalidArg,
        fmt::format("data {} + TailRecord {} exceed chunk size {}", chunk.usedDataBytes, footerBytes, plan.chunkSize));
  }
  const uint64_t footerOffset = plan.chunkSize - footerBytes;
  std::memset(chunk.buf.ptr() + chunk.usedDataBytes, 0, footerOffset - chunk.usedDataBytes);
  auto usedBytes = footer.serializeInto(chunk.buf.ptr() + footerOffset, footerBytes);
  RETURN_ON_ERROR(usedBytes);
  assert(*usedBytes == footerBytes);

  footer_used_bytes.addSample(*usedBytes);

  return Void{};
}

}  // namespace hf3fs::blob_kv
