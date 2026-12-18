#include <folly/Benchmark.h>
#include <folly/init/Init.h>

#include "common/utils/FaultInjection.h"

void FaultInjectionSet(unsigned iters, bool enable) {
  uint32_t prob = enable ? 10 : 0;
  for (unsigned i = 0; i < iters; i++) {
    FAULT_INJECTION_SET(prob, 10);
  }
}

void FaultInjectionSetFactor(unsigned iters, bool enable) {
  uint32_t prob = enable ? 10 : 0;
  FAULT_INJECTION_SET(prob, 10);
  for (unsigned i = 0; i < iters; i++) {
    FAULT_INJECTION_SET_FACTOR(10);
  }
}

void FaultInjectionInject(unsigned iters, uint32_t prob) {
  FAULT_INJECTION_SET(prob, -1);
  for (unsigned i = 0; i < iters; i++) {
    auto inject = FAULT_INJECTION();
    folly::doNotOptimizeAway(inject);
  }
}

BENCHMARK_NAMED_PARAM(FaultInjectionSet, DISABLE, false)
BENCHMARK_NAMED_PARAM(FaultInjectionSet, ENABLE, true)
BENCHMARK_NAMED_PARAM(FaultInjectionSetFactor, DISABLE, false)
BENCHMARK_NAMED_PARAM(FaultInjectionSetFactor, ENABLE, true)
BENCHMARK_NAMED_PARAM(FaultInjectionInject, DISABLE, 0)
BENCHMARK_NAMED_PARAM(FaultInjectionInject, 1_percent, 1)
BENCHMARK_NAMED_PARAM(FaultInjectionInject, 5_percent, 5)
BENCHMARK_NAMED_PARAM(FaultInjectionInject, 10_percent, 10)

int main(int argc, char **argv) {
  folly::init(&argc, &argv, true);
  folly::runBenchmarks();
  return 0;
}