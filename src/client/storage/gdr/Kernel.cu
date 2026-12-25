#include "Kernel.h"

using namespace hf3fs::gdr;

__device__ const CrcTable table{};

extern "C" __global__ void crc32cBlocks(const __grid_constant__ Batch batch, uint32_t *parts) {
  unsigned tile = blockIdx.x;
  unsigned index = 0;
  while (index + 1 < batch.count && batch.ranges[index + 1].firstBlock <= tile) ++index;
  const Range &range = batch.ranges[index];
  unsigned offset = (tile - range.firstBlock) * kTile;
  unsigned size = min(kTile, range.size - offset);
  unsigned lane = threadIdx.x;
  unsigned full = size / kLaneBytes;
  auto data = range.data + offset;

  __shared__ uint32_t crcs[kThreads];
  uint32_t crc = lane == 0 ? ~0u : 0u;
  if (lane < full) crc = table.extend(crc, data + lane * kLaneBytes, kLaneBytes);
  crcs[lane] = crc;
  __syncthreads();

  // Fold complete power-of-two subtrees. A partial tile has at most
  // eight remaining subtrees and a tail shorter than one lane.
  for (unsigned step = 1, p = 0; step < kThreads; step *= 2, ++p) {
    unsigned i = lane * step * 2;
    if (i + step * 2 <= full) crcs[i] = table.shift(crcs[i], p) ^ crcs[i + step];
    __syncthreads();
  }
  if (lane == 0) parts[tile] = table.finish(crcs, data, size);
}

extern "C" __global__ void linearCombination(const __grid_constant__ Equation equation, uint8_t *out, unsigned length) {
  unsigned pos = blockDim.x * blockIdx.x + threadIdx.x;
  if (pos >= length) return;
  uint8_t sum = 0;
  for (unsigned i = 0; i < equation.count; ++i) {
    sum ^= multiply(equation.inputs[i][pos], equation.coefficients[i]);
  }
  out[pos] = sum;
}
