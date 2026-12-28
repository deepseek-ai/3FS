#include "storage/aio/BatchReadJob.h"

#include <folly/hash/Checksum.h>

#include "common/monitor/Recorder.h"
#include "common/utils/Duration.h"
#include "fbs/storage/Common.h"
#include "storage/event/Event.h"
#include "storage/service/HotChunkCache.h"
#include "storage/store/ChunkHolder.h"
#include "storage/store/StorageTarget.h"

namespace hf3fs::storage {

monitor::CountRecorder rdmaWriteCount{"storage.rdma_write.count"};
monitor::CountRecorder rdmaWriteFails{"storage.rdma_write.fails"};
monitor::LatencyRecorder batchReadLatency{"storage.aio.batch_latency"};

monitor::CountRecorder aioChecksumMismatch{"storage.aio.checksum_mismatch"};

monitor::CountRecorder hotChunkCacheServedBytes{"storage.hot_chunk_cache.served_bytes"};

void AioReadJob::reportChecksumMismatch(std::string_view scope,
                                        const ChecksumInfo &expectedChecksum,
                                        const ChecksumInfo &actualChecksum) noexcept {
  if (checksumMismatchReported_) {
    return;
  }
  checksumMismatchReported_ = true;
  ImportantEvent::reportNoexcept(ImportantEvent::Type::ReadChecksumMismatch, "aio_read", [&](ImportantEvent &event) {
    event.addField("operation", "read")
        .addField("scope", std::string(scope))
        .addField("chain_id", readIO_.key.vChainId.chainId.toUnderType())
        .addField("chunk_id", fmt::format("{}", readIO_.key.chunkId))
        .addField("offset", readIO_.offset)
        .addField("length", readIO_.length)
        .addField("expected_checksum", fmt::format("{}", expectedChecksum))
        .addField("actual_checksum", fmt::format("{}", actualChecksum));
    if (state_.storageTarget != nullptr) {
      event.addField("target_id", fmt::format("{}", state_.storageTarget->targetId()))
          .addField("disk_index", state_.storageTarget->diskIndex())
          .addField("target_path", state_.storageTarget->path().string());
    }
    event.addMetricTag(monitor::TagKey::kTag, "read");
  });
}

void AioReadJob::reportChecksumMismatch(std::string_view scope,
                                        uint32_t expectedChecksum,
                                        uint32_t actualChecksum) noexcept {
  if (checksumMismatchReported_) {
    return;
  }
  checksumMismatchReported_ = true;
  ImportantEvent::reportNoexcept(ImportantEvent::Type::ReadChecksumMismatch, "aio_read", [&](ImportantEvent &event) {
    event.addField("operation", "read")
        .addField("scope", std::string(scope))
        .addField("chain_id", readIO_.key.vChainId.chainId.toUnderType())
        .addField("chunk_id", fmt::format("{}", readIO_.key.chunkId))
        .addField("offset", readIO_.offset)
        .addField("length", readIO_.length)
        .addField("expected_checksum", fmt::format("{:08X}", expectedChecksum))
        .addField("actual_checksum", fmt::format("{:08X}", actualChecksum));
    if (state_.storageTarget != nullptr) {
      event.addField("target_id", fmt::format("{}", state_.storageTarget->targetId()))
          .addField("disk_index", state_.storageTarget->diskIndex())
          .addField("target_path", state_.storageTarget->path().string());
    }
    event.addMetricTag(monitor::TagKey::kTag, "read");
  });
}

AioReadJob::AioReadJob(const ReadIO &readIO, IOResult &result, BatchReadJob &batch)
    : readIO_(readIO),
      result_(result),
      batch_(batch) {}

void AioReadJob::updateReadLength() {
  auto rightBound = std::max(readIO_.offset, std::min(state_.chunkLen, readIO_.offset + readIO_.length));
  state_.dataLength = rightBound - readIO_.offset;

  if (batch_.checkFragmentChecksums() && hasFragmentChecksums()) {
    state_.headLength = readIO_.offset % kFragmentSize;
    state_.tailLength = (kFragmentSize - (readIO_.offset + state_.dataLength) % kFragmentSize) % kFragmentSize;
  } else {
    state_.headLength = readIO_.offset % kAIOAlignSize;
    state_.tailLength = (kAIOAlignSize - (readIO_.offset + state_.dataLength) % kAIOAlignSize) % kAIOAlignSize;
  }
}

Result<Void> AioReadJob::prepareReadSegments() {
  if (!state_.readSegments.empty()) {
    return Void{};
  }
  state_.finishedReadSegments = 0;
  state_.readResult = Void{};
  const uint64_t begin = alignedOffset();
  const uint64_t end = begin + alignedLength();
  const uint64_t requiredEnd = std::min<uint64_t>(end, state_.chunkLen);
  const auto *chunk = state_.chunkHolder.chunk();
  if (UNLIKELY(!chunk)) {
    return makeError(StorageCode::kChunkMetadataGetError, "missing chunk for extent read");
  }
  uint64_t logicalOffset = 0;
  for (const auto &extent : chunk->read_extents()) {
    const uint64_t extentEnd = logicalOffset + extent.length;
    const uint64_t segmentBegin = std::max(begin, logicalOffset);
    const uint64_t segmentEnd = std::min(end, extentEnd);
    if (segmentBegin < segmentEnd && segmentBegin < requiredEnd) {
      state_.readSegments.push_back(
          ReadSegment{.job = this,
                      .fd = state_.useBufferIO ? extent.normal_fd : extent.direct_fd,
                      .offset = extent.offset + segmentBegin - logicalOffset,
                      .bufferOffset = static_cast<uint32_t>(segmentBegin - begin),
                      .length = static_cast<uint32_t>(segmentEnd - segmentBegin),
                      .requiredLength = static_cast<uint32_t>(std::min(segmentEnd, requiredEnd) - segmentBegin)});
    }
    logicalOffset = extentEnd;
    if (logicalOffset >= end) {
      break;
    }
  }
  if (logicalOffset < requiredEnd || state_.readSegments.empty()) {
    state_.readSegments.clear();
    return makeError(StorageCode::kChunkMetadataGetError, "chunk extents do not cover the read range");
  }
  return Void{};
}

std::string_view AioReadJob::buffer() const {
  if (state_.cacheEntry) {
    if (state_.dataLength == 0) {
      return {};
    }
    return std::string_view(state_.cacheEntry->data).substr(readIO_.offset, state_.dataLength);
  }
  if (state_.localbuf.valid()) {
    return std::string_view{reinterpret_cast<const char *>(state_.localbuf.ptr()) + state_.headLength,
                            state_.dataLength};
  } else {
    return result_.allocatedBuf;
  }
}

std::string_view AioReadJob::alignedBuffer() const {
  if (state_.cacheEntry) {
    if (state_.dataLength == 0) {
      return {};
    }
    return std::string_view(state_.cacheEntry->data).substr(alignedOffset(), alignedLength());
  }
  return {reinterpret_cast<const char *>(state_.localbuf.ptr()), state_.localbuf.size()};
}

net::RDMABuf AioReadJob::rdmaBuffer(uint32_t length) const {
  return state_.localbuf.subrange(state_.cacheEntry ? 0 : state_.headLength, length);
}

void AioReadJob::expandForCachePopulate() {
  const uint32_t align =
      (batch_.checkFragmentChecksums() && hasFragmentChecksums()) ? uint32_t{kFragmentSize} : uint32_t{kAIOAlignSize};
  const uint32_t alignedChunkLen = (state_.chunkLen + align - 1) / align * align;
  state_.headLength = readIO_.offset;
  state_.tailLength = alignedChunkLen - state_.headLength - state_.dataLength;
  state_.cachePopulate = true;
}

void AioReadJob::setResult(Result<uint32_t> lengthInfo) {
  if (UNLIKELY(lengthInfo && !state_.chunkHolder.has_chunk())) {
    lengthInfo = makeError(StorageCode::kChunkMetadataGetError, "read completed without a chunk");
  }
  if (lengthInfo && state_.cachePopulate) {
    // the read was expanded to the whole chunk for hot chunk cache population: verify the
    // full content against the committed whole-chunk checksum (the per-fragment verification
    // below does not support the expanded geometry; this check is strictly stronger).
    auto realChecksum =
        state_.localbuf.valid()
            ? ChecksumInfo::create(
                  state_.chunkChecksum.type,
                  std::string_view{reinterpret_cast<const char *>(state_.localbuf.ptr()), state_.chunkLen})
            : ChecksumInfo{};
    if (UNLIKELY(realChecksum != state_.chunkChecksum)) {
      aioChecksumMismatch.addSample(1);
      state_.cachePopulate = false;  // must not be cached.
      reportChecksumMismatch("cache_populate_full_chunk", state_.chunkChecksum, realChecksum);
      auto msg = fmt::format("aio full chunk checksum mismatch, read: {}, state: {}, checksum: {}",
                             readIO(),
                             state(),
                             realChecksum.value);
      XLOG(CRITICAL, msg);
      lengthInfo = makeError(StorageCode::kChecksumMismatch, std::move(msg));
    }
  }

  if (lengthInfo) {
    auto checksumType = batch_.checksumType();
    auto needVerify = batch_.verifyAllFragments() || batch_.recalculateChecksum();
    auto fullChunkRead = (readIO_.offset == 0 && *lengthInfo == state_.chunkLen);
    // Without a checksum the client cannot verify the data, so verify every fragment here.
    // Hot chunk cache entries were already verified when they were cached.
    auto verifyForClient = checksumType == ChecksumType::NONE && !state_.cacheEntry;

    if ((checksumType == ChecksumType::CRC32C || verifyForClient) && (state_.localbuf.valid() || state_.cacheEntry) &&
        batch_.checkFragmentChecksums() && !state_.cachePopulate && hasFragmentChecksums()) {
      checkFragmentChecksums(lengthInfo, needVerify || verifyForClient, alignedBuffer());
      if (verifyForClient) {
        result_.checksum = ChecksumInfo{};
      }
    } else {
      if (fullChunkRead && needVerify && !state_.cachePopulate) {
        auto realChecksum = ChecksumInfo::create(state_.chunkChecksum.type, buffer());
        if (UNLIKELY(realChecksum != state_.chunkChecksum)) {
          aioChecksumMismatch.addSample(1);
          reportChecksumMismatch("recalculate_full_chunk", state_.chunkChecksum, realChecksum);
          auto msg = fmt::format("aio checksum mismatch, read: {}, state: {}, checksum: {}",
                                 readIO(),
                                 state(),
                                 realChecksum.value);
          XLOG(CRITICAL, msg);
          lengthInfo = makeError(StorageCode::kChecksumMismatch, std::move(msg));
        }
      }

      if (fullChunkRead && checksumType == state_.chunkChecksum.type) {
        result_.checksum = state_.chunkChecksum;
      } else {
        result_.checksum = ChecksumInfo::create(checksumType, buffer());
      }
    }
  }

  if (!lengthInfo && lengthInfo.error().code() != StorageCode::kChunkMetadataNotFound) {
    XLOGF(ERR, "Read job failed, result: {}, read io: {}, state: {}", lengthInfo, readIO_, state_);
  }
  XLOGF(DBG7, "Read job completed, result: {}, read io: {}, state: {}", lengthInfo, readIO_, state_);

  result_.lengthInfo = std::move(lengthInfo);
  batch_.finish(this);
}

void AioReadJob::checkFragmentChecksums(Result<uint32_t> &lengthInfo, bool verifyAllFragments, std::string_view buf) {
  // 1. calculate length of head/data/tail.
  const auto headLength = state_.headLength;
  const auto dataLength = state_.dataLength;
  const auto fragmentCount = alignedLength() / kFragmentSize;
  if (fragmentCount == 0 || dataLength == 0) {
    result_.checksum = ChecksumInfo{.type = ChecksumType::CRC32C, .value = ~0u};
    return;
  }
  const auto tailLength = std::min(state_.tailLength, state_.chunkLen - (readIO_.offset + dataLength));

  // 2. calculate checksums of head and tail.
  const auto headChecksum = ChecksumInfo::create(ChecksumType::CRC32C, buf.substr(0, headLength));
  const auto tailChecksum = ChecksumInfo::create(ChecksumType::CRC32C, buf.substr(headLength + dataLength, tailLength));

  // 3. get fragment checksums.
  const auto fragmentOffset = alignedOffset() / kFragmentSize;
  const auto fragmentChecksums = state_.chunkHolder.chunk()->raw_fragment_checksums();

  // 4. check fragment checksums.
  if (fragmentCount == 1) {
    // single fragment.
    const auto contentChecksum = ChecksumInfo::create(ChecksumType::CRC32C, buf.substr(headLength, dataLength));
    result_.checksum = contentChecksum;

    auto combinedChecksum = headChecksum;
    combinedChecksum.combine(contentChecksum, dataLength);
    combinedChecksum.combine(tailChecksum, tailLength);

    const auto combinedCrc32c = ~combinedChecksum.value;
    const auto expectedCrc32c = fragmentChecksums[fragmentOffset];
    if (combinedCrc32c != expectedCrc32c) {
      aioChecksumMismatch.addSample(1);
      reportChecksumMismatch("single_fragment", expectedCrc32c, combinedCrc32c);
      auto msg = fmt::format("aio fragment checksum mismatch, read: {}, state: {}, checksum: {:08X}",
                             readIO(),
                             state(),
                             expectedCrc32c);
      XLOG(CRITICAL, msg);
      lengthInfo = makeError(StorageCode::kChecksumMismatch, std::move(msg));
    }
  } else {
    // multi fragment.
    auto combinedChecksum = ChecksumInfo{.type = ChecksumType::CRC32C, .value = ~0u};
    auto idx = 0ul;

    // 1. handle head.
    if (headLength) {
      const auto expectedCrc32c = fragmentChecksums[fragmentOffset + idx];

      const auto remainLength = kFragmentSize - headLength;
      const auto remainChecksum = ChecksumInfo::create(ChecksumType::CRC32C, buf.substr(headLength, remainLength));

      auto firstFragmentChecksum = headChecksum;
      firstFragmentChecksum.combine(remainChecksum, remainLength);

      const auto actualCrc32c = ~firstFragmentChecksum.value;
      if (expectedCrc32c != actualCrc32c) {
        aioChecksumMismatch.addSample(1);
        reportChecksumMismatch("head_fragment", expectedCrc32c, actualCrc32c);
        auto msg = fmt::format("aio fragment checksum mismatch, read: {}, state: {}, checksum: {:08X}",
                               readIO(),
                               state(),
                               expectedCrc32c);
        XLOG(CRITICAL, msg);
        lengthInfo = makeError(StorageCode::kChecksumMismatch, std::move(msg));
      }

      idx += 1;
      combinedChecksum = remainChecksum;
    }

    // 2. handle data.
    const auto bound = tailLength == 0 ? fragmentCount : fragmentCount - 1;
    for (; idx < bound; ++idx) {
      const auto length = std::min(kFragmentSize * 1, headLength + dataLength - idx * kFragmentSize);
      auto checksum = ChecksumInfo{.type = ChecksumType::CRC32C, .value = ~fragmentChecksums[fragmentOffset + idx]};
      combinedChecksum.combine(checksum, length);

      if (verifyAllFragments) {
        auto realChecksum = ChecksumInfo::create(ChecksumType::CRC32C, buf.substr(kFragmentSize * idx, length));
        if (checksum != realChecksum) {
          aioChecksumMismatch.addSample(1);
          reportChecksumMismatch("full_fragment", checksum, realChecksum);
          auto msg = fmt::format("aio fragment checksum mismatch, read: {}, state: {}, checksum: {}",
                                 readIO(),
                                 state(),
                                 realChecksum);
          XLOG(CRITICAL, msg);
          lengthInfo = makeError(StorageCode::kChecksumMismatch, std::move(msg));
        }
      }
    }

    // 3. handle tail.
    if (tailLength) {
      const auto expectedCrc32c = fragmentChecksums[fragmentOffset + idx];

      const auto offset = idx * kFragmentSize;
      const auto remainLength = headLength + dataLength - offset;
      const auto remainChecksum = ChecksumInfo::create(ChecksumType::CRC32C, buf.substr(offset, remainLength));

      auto lastChecksum = remainChecksum;
      lastChecksum.combine(tailChecksum, tailLength);

      const auto actualCrc32c = ~lastChecksum.value;
      if (expectedCrc32c != actualCrc32c) {
        aioChecksumMismatch.addSample(1);
        reportChecksumMismatch("tail_fragment", expectedCrc32c, actualCrc32c);
        auto msg = fmt::format("aio fragment checksum mismatch, read: {}, state: {}, checksum: {:08X}",
                               readIO(),
                               state(),
                               expectedCrc32c);
        XLOG(CRITICAL, msg);
        lengthInfo = makeError(StorageCode::kChecksumMismatch, std::move(msg));
      }

      combinedChecksum.combine(remainChecksum, remainLength);
    }

    result_.checksum = combinedChecksum;
  }
}

void AioReadJob::setInlineResult(std::string_view inlineData) {
  if (state_.dataLength != 0) {
    auto ptr = inlineData.data() + readIO_.offset;
    if (state_.localbuf.valid()) {
      memcpy(state_.localbuf.ptr() + state_.headLength, ptr, state_.dataLength);
    } else {
      result_.allocatedBuf.data.assign(ptr, ptr + state_.dataLength);
    }
  }
  setResult(state_.dataLength);
}

void AioReadJob::setCachedResult() {
  // Checksums can use the aligned range in the entry. The RDMA buffer only needs
  // the payload bytes, and inline replies copy those bytes directly from the entry.
  if (state_.localbuf.valid()) {
    auto data = buffer();
    memcpy(state_.localbuf.ptr(), data.data(), data.size());
  }
  if (state_.dataLength != 0) {
    hotChunkCacheServedBytes.addSample(state_.dataLength);
  }
  setResult(state_.dataLength);
}

BatchReadJob::BatchReadJob(std::span<const ReadIO> readIOs, std::span<IOResult> results, ChecksumType checksumType)
    : checksumType_(checksumType) {
  auto batchSize = readIOs.size();
  jobs_.reserve(batchSize);
  for (auto i = 0ul; i < batchSize; ++i) {
    jobs_.emplace_back(readIOs[i], results[i], *this);
  }
}

void BatchReadJob::copyToAllocatedBuffers() {
  for (auto &job : jobs_) {
    if (job.result().lengthInfo && (job.state().localbuf.valid() || job.state().cacheEntry) &&
        !job.readIO().rdmabuf.valid() && !job.readIO().useRDMAPull() && !job.inlineData()) {
      auto length = *job.result().lengthInfo;
      if (job.state().cacheEntry) {
        if (length != 0) {
          auto *begin = reinterpret_cast<const uint8_t *>(job.buffer().data());
          job.result().allocatedBuf.data.assign(begin, begin + length);
        }
      } else {
        auto localbuf = job.rdmaBuffer(length);
        job.result().allocatedBuf.data.assign(localbuf.ptr(), localbuf.ptr() + length);
      }
    }
  }
}

size_t BatchReadJob::addBufferToBatch(serde::CallContext::RDMATransmission &batch) {
  copyToAllocatedBuffers();

  size_t writeCount = 0;
  size_t writeBytes = 0;
  for (auto &job : jobs_) {
    if (job.result().lengthInfo && job.state().localbuf.valid() && job.readIO().rdmabuf.valid()) {
      auto length = *job.result().lengthInfo;
      auto localbuf = job.rdmaBuffer(length);

      auto result = batch.add(job.readIO().rdmabuf, localbuf);
      if (UNLIKELY(!result)) {
        rdmaWriteFails.addSample(1);
        job.result().lengthInfo = makeError(std::move(result.error()));
      } else {
        ++writeCount;
        writeBytes += length;
      }
    }
  }
  rdmaWriteCount.addSample(writeCount);
  return writeBytes;
}

void BatchReadJob::releaseCacheEntries() {
  for (auto &job : jobs_) {
    job.state().cacheEntry.reset();
  }
}

void BatchReadJob::finish(AioReadJob *job) {
  (void)job;
  if (++finishedCount_ == jobs_.size()) {
    batchReadLatency.addSample(RelativeTime::now() - startTime());
    baton_.post();
  }
}

}  // namespace hf3fs::storage
