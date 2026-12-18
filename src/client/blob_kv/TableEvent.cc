#include "client/blob_kv/TableEvent.h"

#include <cstring>
#include <deque>

#include "client/blob_kv/BlobKVClient.h"
#include "client/blob_kv/TableCatalog.h"
#include "common/utils/SysResource.h"

namespace hf3fs::blob_kv {

namespace {
constexpr char kTableEventPrefix[] = {static_cast<char>(storage::ChunkIdPrefix::BlobKvCatalog),
                                      static_cast<char>(CatalogKeyKind::TableEvent)};
constexpr size_t kTableEventKeyBytes = sizeof(kTableEventPrefix) + sizeof(Uuid);
constexpr uint64_t kEventMaxWriteTimeoutUs = 3'000'000;
}  // namespace

Result<std::string> TableEventRecord::encode() const {
  RETURN_ON_ERROR(validateTableName(tableName));
  if (timestampUs == 0 || !UuidV7::isValid(eventId) || tableId.is_nil() || tableEventKindName(kind) == "unknown" ||
      !TableEventLog::isSingleLineText(actor) || !TableEventLog::isSingleLineText(detail)) {
    return makeError(StatusCode::kInvalidArg, "Invalid table event record");
  }
  auto bytes = serde::serialize(*this);
  if (bytes.size() > kInlineValueMaxSize) {
    return makeError(StatusCode::kInvalidArg, "Table event record exceeds inline limit");
  }
  return bytes;
}

Result<TableEventRecord> TableEventRecord::decode(std::string_view bytes) {
  if (bytes.size() > kInlineValueMaxSize) {
    return makeError(StatusCode::kDataCorruption, "Table event record exceeds inline limit");
  }
  TableEventRecord record;
  if (auto decoded = serde::deserialize(record, bytes); !decoded) {
    return makeError(StatusCode::kDataCorruption, fmt::format("Unreadable table event record: {}", decoded.error()));
  }
  if (auto valid = record.encode(); !valid) {
    return makeError(StatusCode::kDataCorruption, valid.error().message());
  }
  return record;
}

TableEventLog::TableEventLog(KeyStore &store)
    : store_(store),
      callerHostPid_(detectCallerHostPid()) {}

std::string TableEventLog::detectCallerHostPid() {
  auto host = SysResource::hostname();
  const std::string_view hostView =
      (host && !host->empty() && isSingleLineText(*host)) ? std::string_view(*host) : std::string_view("unknown");
  return fmt::format("{}:{}", hostView, SysResource::pid());
}

Result<ChunkId> TableEventLog::makeKey(Uuid eventId) {
  if (!UuidV7::isValid(eventId)) {
    return makeError(StatusCode::kInvalidArg, "Table event ID must be an RFC 9562 version 7 UUID");
  }
  std::string key;
  key.reserve(kTableEventKeyBytes);
  key.append(kTableEventPrefix, sizeof(kTableEventPrefix));
  key.append(eventId.asStringView());
  return ChunkId(std::move(key));
}

Result<Uuid> TableEventLog::parseKey(const ChunkId &key) {
  const std::string_view bytes = key.data();
  if (bytes.size() != kTableEventKeyBytes ||
      !bytes.starts_with(std::string_view(kTableEventPrefix, sizeof(kTableEventPrefix)))) {
    return makeError(StatusCode::kInvalidArg, "Not a table event key");
  }
  Uuid eventId;
  std::memcpy(eventId.data, bytes.data() + sizeof(kTableEventPrefix), sizeof(eventId.data));
  if (!UuidV7::isValid(eventId)) {
    return makeError(StatusCode::kInvalidArg, "Invalid table event UUIDv7");
  }
  return eventId;
}

std::pair<ChunkId, ChunkId> TableEventLog::keyRange() {
  ChunkId begin(std::string(kTableEventPrefix, sizeof(kTableEventPrefix)));
  return {begin, begin.incrementedAsBigEndian()};
}

CoTask<void> TableEventLog::append(TableEventKind kind,
                                   Uuid tableId,
                                   std::string_view tableName,
                                   const flat::UserInfo &user,
                                   std::string detail,
                                   Deadline deadline) {
  uint64_t budgetUs = kEventMaxWriteTimeoutUs;
  if (deadline.expired()) {
    XLOGF(WARN,
          "Skip {} event for table {} ({}): caller deadline expired",
          tableEventKindName(kind),
          tableName,
          tableId);
    co_return;
  }
  if (const auto remaining = deadline.remaining()) {
    const auto remUs = remaining->asUs().count();
    if (remUs <= 0) {
      XLOGF(WARN,
            "Skip {} event for table {} ({}): caller deadline expired",
            tableEventKindName(kind),
            tableName,
            tableId);
      co_return;
    }
    if (static_cast<uint64_t>(remUs) < budgetUs) {
      budgetUs = static_cast<uint64_t>(remUs);
    }
  }
  const flat::UserInfo effectiveUser = (user.uid == 0 && user.gid == 0) ? Client::makeUserInfo() : user;
  const UtcTime now = UtcTime::now();
  const uint64_t timestampUs = now.toMicroseconds() > 0 ? static_cast<uint64_t>(now.toMicroseconds()) : uint64_t{1};
  TableEventRecord event{.timestampUs = timestampUs,
                         .eventId = idGen_.next(now),
                         .kind = kind,
                         .tableId = tableId,
                         .tableName = std::string(tableName),
                         .uid = effectiveUser.uid,
                         .actor = callerHostPid_,
                         .detail = std::move(detail)};
  auto key = makeKey(event.eventId);
  auto bytes = event.encode();
  if (!key || !bytes) {
    XLOGF(WARN,
          "Skip invalid {} event for table {} ({}): {}",
          tableEventKindName(kind),
          tableName,
          tableId,
          !key ? key.error() : bytes.error());
    co_return;
  }
  KeyStore::WriteOp op{.chunkId = std::move(*key),
                       .data = {reinterpret_cast<const uint8_t *>(bytes->data()), bytes->size()},
                       .failIfExists = true};
  auto written =
      co_await store_.batchWrite(kCatalogTableRouting, {&op, 1}, effectiveUser, Deadline::fromTimeout(budgetUs));
  const auto &status = written ? op.result : written.error();
  XLOGF_IF(WARN,
           !status,
           "Failed to record {} event for table {} ({}): {}",
           tableEventKindName(kind),
           tableName,
           tableId,
           status);
}

CoTryTask<std::vector<TableEventRecord>> TableEventLog::list(const TableEventFilter &filter,
                                                             const flat::UserInfo &user,
                                                             Deadline deadline) const {
  if (filter.concurrency == 0) {
    co_return makeError(StatusCode::kInvalidArg, "Invalid table event concurrency");
  }
  if (!filter.tableName.empty()) {
    CO_RETURN_ON_ERROR(validateTableName(filter.tableName));
  }
  if (filter.tableId && filter.tableId->is_nil()) {
    co_return makeError(StatusCode::kInvalidArg, "Table UUID filter cannot be nil");
  }
  const auto [begin, end] = keyRange();
  const bool filtered = !filter.tableName.empty() || filter.tableId.has_value();
  const uint32_t pageSize =
      (filtered || filter.limit == 0 || filter.limit > kMaxCatalogPageSize) ? kMaxCatalogPageSize : filter.limit;

  struct ChainStream {
    flat::ChainId chain{};
    ChunkId nextEnd;
    bool more = true;
    std::deque<std::pair<ChunkId, TableEventRecord>> ready{};
  };
  std::vector<ChainStream> streams;
  streams.reserve(store_.chains().size());
  for (auto chain : store_.chains()) {
    streams.push_back({.chain = chain, .nextEnd = end});
  }

  const auto matches = [&](const TableEventRecord &event) {
    return (filter.tableName.empty() || event.tableName == filter.tableName) &&
           (!filter.tableId || event.tableId == *filter.tableId);
  };

  std::vector<TableEventRecord> events;
  if (filter.limit != 0) {
    events.reserve(filter.limit < kMaxCatalogPageSize ? filter.limit : kMaxCatalogPageSize);
  }
  while (filter.limit == 0 || events.size() < filter.limit) {
    while (true) {
      std::vector<size_t> needPage;
      for (size_t i = 0; i < streams.size() && needPage.size() < filter.concurrency; ++i) {
        if (streams[i].ready.empty() && streams[i].more) {
          needPage.push_back(i);
        }
      }
      if (needPage.empty()) {
        break;
      }
      std::vector<KeyStore::ListOp> ops;
      ops.reserve(needPage.size());
      for (size_t idx : needPage) {
        ops.push_back({.chainId = streams[idx].chain,
                       .chunkIdBegin = begin,
                       .chunkIdEnd = streams[idx].nextEnd,
                       .maxResults = pageSize});
      }
      CO_RETURN_ON_ERROR(co_await store_.listChunks(ops, user, deadline));
      std::vector<ChunkId> fallbackIds;
      std::vector<std::pair<size_t, size_t>> fallbackPositions;
      for (size_t k = 0; k < ops.size(); ++k) {
        if (!ops[k].status) {
          co_return makeError(ops[k].status);
        }
        for (size_t entryIdx = 0; entryIdx < ops[k].results.size(); ++entryIdx) {
          const auto &meta = ops[k].results[entryIdx];
          if (meta.inlineData.empty() || meta.inlineData.size() != meta.length) {
            fallbackIds.push_back(meta.chunkId);
            fallbackPositions.emplace_back(k, entryIdx);
          }
        }
      }
      std::vector<KeyStore::ReadResult> fallbackReads;
      if (!fallbackIds.empty()) {
        auto reads = co_await store_.batchRead(kCatalogTableRouting, fallbackIds, user, deadline);
        CO_RETURN_ON_ERROR(reads);
        fallbackReads = std::move(*reads);
      }
      size_t fallbackCursor = 0;
      for (size_t k = 0; k < ops.size(); ++k) {
        auto &stream = streams[needPage[k]];
        auto &op = ops[k];
        stream.more = op.moreChunksInRange && !op.results.empty();
        if (!op.results.empty()) {
          stream.nextEnd = op.results.back().chunkId;
        }
        for (size_t entryIdx = 0; entryIdx < op.results.size(); ++entryIdx) {
          auto &meta = op.results[entryIdx];
          std::string_view payload = meta.inlineData;
          if (fallbackCursor < fallbackPositions.size() &&
              fallbackPositions[fallbackCursor] == std::pair{k, entryIdx}) {
            const auto &read = fallbackReads[fallbackCursor++];
            if (!read.found) {
              if (read.status.code() != StorageClientCode::kChunkNotFound) {
                co_return makeError(read.status);
              }
              continue;
            }
            payload = {reinterpret_cast<const char *>(read.data.data()), read.data.size()};
          }
          auto keyEventId = parseKey(meta.chunkId);
          if (!keyEventId) {
            XLOGF(WARN, "Skipping invalid table event key {}: {}", meta.chunkId, keyEventId.error());
            continue;
          }
          auto decoded = TableEventRecord::decode(payload);
          if (!decoded) {
            XLOGF(WARN, "Skipping unreadable table event {}: {}", meta.chunkId, decoded.error());
            continue;
          }
          if (decoded->eventId != *keyEventId) {
            XLOGF(WARN, "Skipping mismatched table event {}", meta.chunkId);
            continue;
          }
          stream.ready.emplace_back(std::move(meta.chunkId), std::move(*decoded));
        }
      }
    }

    size_t newestStream = streams.size();
    for (size_t i = 0; i < streams.size(); ++i) {
      if (!streams[i].ready.empty() && (newestStream == streams.size() ||
                                        streams[i].ready.front().first > streams[newestStream].ready.front().first)) {
        newestStream = i;
      }
    }
    if (newestStream == streams.size()) {
      break;
    }
    TableEventRecord popped = std::move(streams[newestStream].ready.front().second);
    streams[newestStream].ready.pop_front();
    if (matches(popped)) {
      events.push_back(std::move(popped));
    }
  }
  co_return events;
}

}  // namespace hf3fs::blob_kv
