#include <cstddef>
#include <cstdint>
#include <folly/Benchmark.h>
#include <folly/hash/Checksum.h>
#include <folly/init/Init.h>
#include <vector>

#include "common/utils/Crc32c.h"

namespace {

// Reuse a warm buffer; allocation and initialization happen before timing.
std::vector<uint8_t> buffer;

template <typename Compute>
void runChecksum(unsigned iters, size_t size, Compute compute) {
  for (unsigned i = 0; i < iters; ++i) {
    auto checksum = compute(buffer.data(), size);
    folly::doNotOptimizeAway(checksum);
  }
}

void FollyChecksum(unsigned iters, size_t size) {
  runChecksum(iters, size, [](const uint8_t *data, size_t length) { return ~folly::crc32c(data, length); });
}

void PublicChecksum(unsigned iters, size_t size) {
  runChecksum(iters, size, [](const uint8_t *data, size_t length) { return hf3fs::crc32c::checksum(data, length); });
}

void FollyNetworkExtend(unsigned iters, size_t size) {
  runChecksum(iters, size, [](const uint8_t *data, size_t length) { return folly::crc32c(data, length, 0); });
}

void PublicNetworkExtend(unsigned iters, size_t size) {
  // RPC checksums start from raw state 0, equivalent to finalized state ~0U.
  runChecksum(iters, size, [](const uint8_t *data, size_t length) {
    return ~hf3fs::crc32c::extend(~0U, data, length);
  });
}

template <typename Combine>
void runCombine(unsigned iters, size_t size, Combine combine) {
  // A dependent chain measures combining existing checksums without scanning data.
  uint32_t checksum = 0x12345678;
  for (unsigned i = 0; i < iters; ++i) {
    checksum = combine(checksum, 0x87654321, size);
  }
  folly::doNotOptimizeAway(checksum);
}

void FollyCombine(unsigned iters, size_t size) {
  runCombine(iters, size, [](uint32_t first, uint32_t second, size_t length) {
    return folly::crc32c_combine(first, second, length);
  });
}

void PublicCombine(unsigned iters, size_t size) {
  runCombine(iters, size, [](uint32_t first, uint32_t second, size_t length) {
    return hf3fs::crc32c::combine(first, second, length);
  });
}

BENCHMARK_NAMED_PARAM(FollyChecksum, 64B, 64)
BENCHMARK_RELATIVE_NAMED_PARAM(PublicChecksum, 64B, 64)
BENCHMARK_DRAW_LINE();
BENCHMARK_NAMED_PARAM(FollyChecksum, 256B, 256)
BENCHMARK_RELATIVE_NAMED_PARAM(PublicChecksum, 256B, 256)
BENCHMARK_DRAW_LINE();
BENCHMARK_NAMED_PARAM(FollyChecksum, 4KiB, 4096)
BENCHMARK_RELATIVE_NAMED_PARAM(PublicChecksum, 4KiB, 4096)
BENCHMARK_DRAW_LINE();
BENCHMARK_NAMED_PARAM(FollyChecksum, 1MiB, 1048576)
BENCHMARK_RELATIVE_NAMED_PARAM(PublicChecksum, 1MiB, 1048576)
BENCHMARK_DRAW_LINE();

BENCHMARK_NAMED_PARAM(FollyNetworkExtend, 64B, 64)
BENCHMARK_RELATIVE_NAMED_PARAM(PublicNetworkExtend, 64B, 64)
BENCHMARK_DRAW_LINE();
BENCHMARK_NAMED_PARAM(FollyNetworkExtend, 256B, 256)
BENCHMARK_RELATIVE_NAMED_PARAM(PublicNetworkExtend, 256B, 256)
BENCHMARK_DRAW_LINE();
BENCHMARK_NAMED_PARAM(FollyNetworkExtend, 4KiB, 4096)
BENCHMARK_RELATIVE_NAMED_PARAM(PublicNetworkExtend, 4KiB, 4096)
BENCHMARK_DRAW_LINE();
BENCHMARK_NAMED_PARAM(FollyNetworkExtend, 1MiB, 1048576)
BENCHMARK_RELATIVE_NAMED_PARAM(PublicNetworkExtend, 1MiB, 1048576)
BENCHMARK_DRAW_LINE();

BENCHMARK_NAMED_PARAM(FollyCombine, 4KiB, 4096)
BENCHMARK_RELATIVE_NAMED_PARAM(PublicCombine, 4KiB, 4096)
BENCHMARK_DRAW_LINE();
BENCHMARK_NAMED_PARAM(FollyCombine, 64KiB, 65536)
BENCHMARK_RELATIVE_NAMED_PARAM(PublicCombine, 64KiB, 65536)
BENCHMARK_DRAW_LINE();
BENCHMARK_NAMED_PARAM(FollyCombine, 1MiB, 1048576)
BENCHMARK_RELATIVE_NAMED_PARAM(PublicCombine, 1MiB, 1048576)

}  // namespace

int main(int argc, char **argv) {
  folly::init(&argc, &argv, true);
  buffer.resize(1048576);
  for (size_t i = 0; i < buffer.size(); ++i) {
    buffer[i] = static_cast<uint8_t>(i * 37 + i / 251);
  }
  folly::runBenchmarks();
  return 0;
}
