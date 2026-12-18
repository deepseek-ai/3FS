#pragma once

#include "analytics/SerdeObjectWriter.h"

namespace hf3fs::client::cli {

// io profile for offline admin dumps: a large user-space write buffer coalesces
// page/footer writes into big sequential writes (which matters on HDDs), stronger
// compression and bigger pages than the online defaults, and no dictionary encoding
// for byte arrays (ids are mostly unique: the hash lookups just burn cpu and then
// fall back to plain anyway)
inline analytics::SerdeWriterOptions dumpWriterOptions() {
  analytics::SerdeWriterOptions options;
  options.writeBufferSize = 32 << 20;
  options.compressionLevel = 3;  // the zstd library default; arrow's own default is level 1
  options.dataPageSize = 4 << 20;
  options.writeBatchSize = 64 << 10;
  options.byteArrayDictionary = false;
  return options;
}

}  // namespace hf3fs::client::cli
