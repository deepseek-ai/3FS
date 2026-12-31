#pragma once

#include <array>
#include <cstdint>
#include <iterator>
#include <parquet/exception.h>
#include <parquet/file_reader.h>
#include <parquet/stream_reader.h>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "analytics/SerdeObjectReader.h"
#include "common/utils/Path.h"
#include "common/utils/Result.h"
#include "gc_worker/protocol/EventLog.h"

namespace hf3fs::gc_worker::server {

/// Read one StructuredTraceLog file outside the CHECK lock. Writers use the
/// final name from open onwards. A missing footer must be retried on rotation.
/// Stage one file so a malformed later row cannot cause partial invalidation.
inline Result<std::vector<GcWorkerEventTrace>> readGcDeleteTrace(const Path &file) {
  if (file.extension() != ".parquet") return makeError(StatusCode::kInvalidArg, "expected a Parquet trace");

  std::vector<GcWorkerEventTrace> events;
  try {
    auto input = parquet::ParquetFileReader::OpenFile(file.string());
    const auto *schema = input->metadata()->schema();
    // StreamReader reads by position. Confirm the flattened names as well as
    // the physical types checked by operator>>. Legacy files lack only etag.
    constexpr std::array<std::string_view, 8> fields{"tracemeta_timestamp",
                                                     "tracemeta_hostname",
                                                     "nodeId",
                                                     "eventType",
                                                     "chainId",
                                                     "blobId",
                                                     "numDeleted",
                                                     "etag"};
    const auto columns = schema->num_columns();
    const bool legacy = columns == std::ssize(fields) - 1;
    if ((!legacy && columns != std::ssize(fields)) || schema->group_node()->field_count() != columns) {
      return makeError(StatusCode::kInvalidFormat, "unexpected GC trace schema");
    }
    for (int i = 0; i < columns; ++i) {
      const auto &field = schema->group_node()->field(i);
      if (!field->is_primitive() || field->name() != fields[i]) {
        return makeError(StatusCode::kInvalidFormat, "unexpected GC trace column");
      }
    }
    if (legacy) return events;

    // Only an opaque BINARY version is authoritative. Do not guess which
    // encoding a string column in an experimental schema used.
    if (schema->Column(columns - 1)->converted_type() != parquet::ConvertedType::NONE) return events;
    analytics::detail::BinaryAwareStreamReader reader{parquet::StreamReader(std::move(input))};
    while (!reader.eof()) {
      int64_t timestamp{};
      int32_t type{};
      std::string host, blob, tag;
      GcWorkerEventTrace event;
      reader >> timestamp >> host >> event.nodeId.toUnderType() >> type >> event.chainId.toUnderType() >> blob >>
          event.numDeleted;
      reader.ReadBinary(tag);
      reader >> parquet::EndRow;
      // close() appends a zero-count marker. Never treat unknown enum values
      // as the default GC_DELETE or use an unversioned row to evict a key.
      if (type != static_cast<int32_t>(GcEventType::GC_DELETE) || event.numDeleted != 1 || tag.empty()) continue;
      auto id = storage::ChunkId::fromString(blob);
      // Reject non-canonical or partially parsed chunk IDs.
      if (!id || id->data().empty() || id->describe() != blob) {
        return makeError(StatusCode::kDataCorruption, "invalid GC delete identity");
      }
      event.blobId = std::move(*id);
      event.etag = std::move(tag);
      events.push_back(std::move(event));
    }
    if (reader.current_row() != reader.num_rows()) {
      return makeError(StatusCode::kDataCorruption, "incomplete GC trace");
    }
  } catch (const parquet::ParquetException &ex) {
    return makeError(StatusCode::kIOError, ex.what());
  }
  return events;
}

/// Deliver validated deletions synchronously in file order. The consumer
/// must compare both blobId and etag so replays are safe.
template <typename Consumer>
Result<size_t> consumeGcDeleteTrace(const Path &file, Consumer &&consume) {
  auto events = readGcDeleteTrace(file);
  RETURN_ON_ERROR(events);
  for (const auto &event : *events) consume(event);
  return events->size();
}

}  // namespace hf3fs::gc_worker::server
