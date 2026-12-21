// Also builds out of tree against the packaged SDK. Use a dedicated test table.
#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cuda_runtime_api.h>
#include <iostream>
#include <numeric>
#include <random>
#include <string_view>
#include <vector>

#include "KvCacheLib.h"

using namespace hf3fs::kvcache::lib;
using Clock = std::chrono::steady_clock;

namespace {

bool cudaOk(cudaError_t error) {
  if (error == cudaSuccess) return true;
  std::cerr << cudaGetErrorString(error) << '\n';
  return false;
}

bool parse(std::string_view arg, size_t &value, size_t max) {
  auto [end, ec] = std::from_chars(arg.data(), arg.data() + arg.size(), value);
  return ec == std::errc{} && end == arg.data() + arg.size() && value && value <= max;
}

struct Pool {
  cudaStream_t stream = nullptr;
  uint8_t *device = nullptr;
  uint8_t *host = nullptr;
  std::shared_ptr<IoBufHandle> handle;

  ~Pool() {
    handle.reset();
    if (host) cudaFreeHost(host);
    if (device) cudaFree(device);
    if (stream) cudaStreamDestroy(stream);
  }

  bool stage(size_t bytes, size_t stride, size_t batch, bool upload) {
    if (!host) return true;
    auto result = upload ? cudaMemcpy2DAsync(device, bytes, host, stride, bytes, batch, cudaMemcpyHostToDevice, stream)
                         : cudaMemcpy2DAsync(host, stride, device, bytes, bytes, batch, cudaMemcpyDeviceToHost, stream);
    return cudaOk(result) && cudaOk(cudaStreamSynchronize(stream));
  }
};

void report(const char *label, std::vector<double> &samples, size_t bytes) {
  double seconds = std::accumulate(samples.begin(), samples.end(), 0.0) / 1e6;
  std::sort(samples.begin(), samples.end());
  auto pct = [&](size_t p) { return samples[(p * samples.size() + 99) / 100 - 1]; };
  std::cout << label << " GiB/s=" << bytes * samples.size() / seconds / (1ull << 30) << " batch_us p50=" << pct(50)
            << " p99=" << pct(99) << '\n';
}

}  // namespace

int main(int argc, char **argv) {
  size_t bytes, batch, iterations;
  if (argc != 7 || (std::string_view(argv[3]) != "gdr" && std::string_view(argv[3]) != "host") ||
      !parse(argv[4], bytes, 64u << 20) || !parse(argv[5], batch, 4096) || !parse(argv[6], iterations, 1000000)) {
    std::cerr << "usage: benchmark_kvcache_gdr LAUNCHER TEST_TABLE gdr|host BYTES BATCH ITERATIONS\n";
    return 2;
  }
  bool gdr = std::string_view(argv[3]) == "gdr";
  const size_t total = bytes * batch;
  const size_t stride = gdr ? bytes : 2 * (bytes + 256);  // includes host EC tail for m <= k
  init();
  auto created = KvCacheLibClient::createFromMgmtd(argv[1], RuntimeConfigType::KVCACHE, std::nullopt);
  if (!created) {
    std::cerr << created.error().describe() << '\n';
    return 1;
  }
  auto &client = *created;
  auto opened = client->open_table(argv[2]);
  if (!opened) {
    std::cerr << opened.error().describe() << '\n';
    return 1;
  }
  auto &table = *opened;
  Pool pool;
  auto capacity = (total + 65535) & ~size_t(65535);
  if (!cudaOk(cudaStreamCreateWithFlags(&pool.stream, cudaStreamNonBlocking)) ||
      !cudaOk(cudaMalloc(reinterpret_cast<void **>(&pool.device), capacity)))
    return 1;
  if (gdr) {
    auto registered = client->register_cuda_buf(pool.device, capacity);
    if (!registered) {
      std::cerr << registered.error().describe() << '\n';
      return 1;
    }
    pool.handle = std::move(*registered);
  } else {
    if (!cudaOk(cudaMallocHost(reinterpret_cast<void **>(&pool.host), batch * stride))) return 1;
    pool.handle = client->register_io_buf(pool.host, batch * stride, -1);
    if (!pool.handle) return 1;
  }

  std::mt19937_64 random(std::random_device{}());
  std::vector<uint8_t> expected(total), received(total);
  std::vector<WriteRequest> writes(batch);
  std::vector<ReadRequest> reads(batch);
  std::vector<BlobKey> keys(batch);
  std::vector<double> writeUs, readUs;
  for (size_t i = 0; i < batch; ++i) {
    auto slice = client->sub_slice(*pool.handle, i * stride, stride);
    if (!slice) return 1;
    writes[i].buf = reads[i].buf = slice;
    writes[i].dataLength = reads[i].dataLength = bytes;
  }
  for (size_t round = 0; round <= iterations; ++round) {
    for (size_t i = 0; i < batch; ++i) {
      std::array<uint64_t, 2> id{random(), random()};
      SmallBytesKey key(reinterpret_cast<const uint8_t *>(id.data()), sizeof(id));
      writes[i].key = reads[i].key = keys[i] = BlobKey{key, key};
    }
    for (auto &byte : expected) byte = random();
    if (!cudaOk(cudaMemcpyAsync(pool.device, expected.data(), total, cudaMemcpyHostToDevice, pool.stream)) ||
        !cudaOk(cudaStreamSynchronize(pool.stream)))
      return 1;
    auto start = Clock::now();
    if (!pool.stage(bytes, stride, batch, false)) return 1;
    auto written = table->write(writes, 0);
    auto endWrite = Clock::now();
    if (written.size() != batch) return 1;
    for (auto &status : written) {
      if (!status) {
        std::cerr << "write: " << status.describe() << '\n';
        return 1;
      }
    }
    if (!cudaOk(cudaMemsetAsync(pool.device, 0, total, pool.stream)) || !cudaOk(cudaStreamSynchronize(pool.stream)))
      return 1;
    // Ensure stale write staging cannot mask a missing host read.
    if (pool.host) std::fill_n(pool.host, stride * batch, uint8_t{0});
    auto startRead = Clock::now();
    auto results = table->read(reads, ReadOptions::withoutTouch(0));
    if (results.size() != batch) return 1;
    for (auto &result : results) {
      if (!result || result->dataLength != bytes) {
        std::cerr << "read: " << (result ? "wrong length" : result.error().describe()) << '\n';
        return 1;
      }
    }
    if (!pool.stage(bytes, stride, batch, true)) return 1;
    auto endRead = Clock::now();
    if (!cudaOk(cudaMemcpy(received.data(), pool.device, total, cudaMemcpyDeviceToHost))) return 1;
    if (received != expected) {
      std::cerr << "payload mismatch at round " << round << '\n';
      return 1;
    }
    for (const auto &status : table->remove(keys, 0)) {
      if (!status) {
        std::cerr << "remove: " << status.describe() << '\n';
        return 1;
      }
    }
    if (round) {
      writeUs.push_back(std::chrono::duration<double, std::micro>(endWrite - start).count());
      readUs.push_back(std::chrono::duration<double, std::micro>(endRead - startRead).count());
    }
  }
  std::cout << argv[3] << " bytes=" << bytes << " batch=" << batch << " iterations=" << iterations << '\n';
  report("write", writeUs, total);
  report("read", readUs, total);
}
