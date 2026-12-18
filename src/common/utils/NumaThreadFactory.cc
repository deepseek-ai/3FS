#include "common/utils/NumaThreadFactory.h"

#include <atomic>
#include <cerrno>
#include <cstring>
#include <folly/executors/thread_factory/InitThreadFactory.h>
#include <folly/executors/thread_factory/NamedThreadFactory.h>
#include <folly/logging/xlog.h>
#include <numa.h>
#include <numaif.h>

namespace hf3fs {
namespace {
using Mask = std::shared_ptr<bitmask>;

struct Binding {
  int node;
  Mask cpus;
  Mask memory;
  std::atomic_flag logged = ATOMIC_FLAG_INIT;
  std::atomic_flag failed = ATOMIC_FLAG_INIT;

  void apply(const std::string &name) {
    // Use the startup mask: a resize may create this worker from another bound shard.
    if (numa_sched_setaffinity(0, cpus.get()) != 0) {
      logFailure(name, "CPU affinity", errno);
      return;
    }
    if (set_mempolicy(MPOL_BIND, memory->maskp, memory->size) != 0) {
      logFailure(name, "memory policy (CPU affinity applied)", errno);
      return;
    }
    if (!logged.test_and_set()) {
      XLOGF(INFO,
            "NUMA worker binding {}: node {}, CPUs {}, memory policy MPOL_BIND",
            name,
            node,
            numa_bitmask_weight(cpus.get()));
    }
  }

  void logFailure(const std::string &name, const char *operation, int error) {
    if (!failed.test_and_set()) {
      XLOGF(WARN, "NUMA worker binding {} to node {}: {} failed: {}", name, node, operation, strerror(error));
    }
  }
};

std::vector<std::shared_ptr<Binding>> discoverBindings() {
  if (numa_available() < 0) {
    XLOG(WARN, "NUMA worker binding unavailable; retaining inherited policies");
    return {};
  }
  Mask allowedCpus(numa_allocate_cpumask(), numa_bitmask_free);
  Mask allowedMemory(numa_allocate_nodemask(), numa_bitmask_free);
  if (numa_sched_getaffinity(0, allowedCpus.get()) < 0 ||
      get_mempolicy(nullptr, allowedMemory->maskp, allowedMemory->size, nullptr, MPOL_F_MEMS_ALLOWED) != 0) {
    XLOGF(WARN, "Cannot discover allowed NUMA CPUs/memory: {}; retaining inherited policies", strerror(errno));
    return {};
  }
  std::vector<std::shared_ptr<Binding>> bindings;
  for (int node = 0; node <= numa_max_node(); ++node) {
    if (!numa_bitmask_isbitset(allowedMemory.get(), node)) continue;
    Mask cpus(numa_allocate_cpumask(), numa_bitmask_free);
    if (numa_node_to_cpus(node, cpus.get()) != 0) continue;
    for (unsigned long cpu = 0; cpu < cpus->size; ++cpu) {
      if (!numa_bitmask_isbitset(allowedCpus.get(), cpu)) numa_bitmask_clearbit(cpus.get(), cpu);
    }
    if (!numa_bitmask_weight(cpus.get())) continue;
    auto binding = std::make_shared<Binding>();
    binding->node = node;
    binding->cpus = std::move(cpus);
    binding->memory = Mask(numa_allocate_nodemask(), numa_bitmask_free);
    numa_bitmask_setbit(binding->memory.get(), node);
    bindings.push_back(std::move(binding));
  }
  if (bindings.empty()) {
    XLOG(WARN, "No common allowed NUMA CPU/memory node; retaining inherited policies");
  }
  return bindings;
}
}  // namespace

std::vector<std::shared_ptr<folly::ThreadFactory>>
createNumaThreadFactories(std::string_view name, size_t shards, std::shared_ptr<folly::ThreadFactory> baseFactory) {
  auto bindings = shards > 1 ? discoverBindings() : std::vector<std::shared_ptr<Binding>>{};
  std::vector<std::shared_ptr<folly::ThreadFactory>> factories;
  for (size_t shard = 0; shard < shards; ++shard) {
    auto threadName = shards == 1 ? std::string(name) : fmt::format("{}-{}", name, shard);
    auto factory = baseFactory ? baseFactory : std::make_shared<folly::NamedThreadFactory>(threadName);
    if (!bindings.empty()) {
      auto binding = bindings[shard % bindings.size()];
      XLOGF(INFO, "NUMA shard {} maps to node {}", threadName, binding->node);
      factory =
          std::make_shared<folly::InitThreadFactory>(factory, [binding, threadName] { binding->apply(threadName); });
    }
    factories.push_back(std::move(factory));
  }
  return factories;
}
}  // namespace hf3fs
