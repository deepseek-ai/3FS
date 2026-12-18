#include "common/monitor/ThreadCpuUsage.h"

#include <cerrno>
#include <charconv>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <fcntl.h>
#include <fmt/format.h>
#include <folly/ScopeGuard.h>
#include <folly/logging/xlog.h>
#include <optional>
#include <string_view>
#include <unistd.h>

namespace hf3fs::monitor {
namespace {

// The CPU-time clock of a thread of this process, encoded from its tid as glibc's pthread_getcpuclockid does
// (CPUCLOCK_PERTHREAD_MASK | CPUCLOCK_SCHED). Unlike that function it needs no pthread_t, so it covers every thread
// listed in /proc, whoever created it. The clock counts the nanoseconds the thread ran, user and system.
clockid_t threadCpuClock(pid_t tid) {
  constexpr unsigned kPerThread = 4;
  constexpr unsigned kSched = 2;
  return static_cast<clockid_t>((~static_cast<unsigned>(tid) << 3) | kPerThread | kSched);
}

std::optional<std::string> readThreadName(int taskDirFd, pid_t tid) {
  char path[32];
  auto end = fmt::format_to_n(path, sizeof(path) - 1, "{}/comm", tid).out;
  *end = '\0';
  int fd = ::openat(taskDirFd, path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    return std::nullopt;
  }
  SCOPE_EXIT { ::close(fd); };
  // At most 15 bytes and a newline.
  char buf[64];
  auto n = ::read(fd, buf, sizeof(buf));
  if (n <= 0) {
    return std::nullopt;
  }
  std::string_view name(buf, n);
  if (name.ends_with('\n')) {
    name.remove_suffix(1);
  }
  return std::string(name);
}

}  // namespace

void collectThreadCpuUsage(ThreadCpuBaseline &previous,
                           bool enabled,
                           const TagSet &hostTags,
                           std::vector<Sample> &samples) {
  if (!enabled) {
    previous.cpuTimes.clear();
    return;
  }
  auto *dir = ::opendir("/proc/self/task");
  if (!dir) {
    XLOGF_EVERY_MS(WARN, 60'000, "opendir /proc/self/task failed: {}", std::strerror(errno));
    previous.cpuTimes.clear();
    return;
  }
  SCOPE_EXIT { ::closedir(dir); };

  ThreadCpuBaseline current{std::chrono::steady_clock::now(), {}};
  auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(current.scanTime - previous.scanTime).count();
  auto now = UtcClock::now();
  while (auto *entry = ::readdir(dir)) {
    std::string_view entryName(entry->d_name);
    pid_t tid = 0;
    auto [ptr, ec] = std::from_chars(entryName.data(), entryName.data() + entryName.size(), tid);
    if (ec != std::errc{} || ptr != entryName.data() + entryName.size() || tid <= 0) {
      continue;  // "." and ".."
    }
    timespec ts{};
    if (::clock_gettime(threadCpuClock(tid), &ts) != 0) {
      continue;  // exited
    }
    auto cpuTime = std::chrono::seconds(ts.tv_sec) + std::chrono::nanoseconds(ts.tv_nsec);
    current.cpuTimes.emplace(tid, cpuTime);
    auto it = previous.cpuTimes.find(tid);
    if (it == previous.cpuTimes.end() || cpuTime <= it->second || elapsed <= 0) {
      continue;
    }
    auto used = (cpuTime - it->second).count();
    auto millicores = (used * 1000 + elapsed / 2) / elapsed;
    if (millicores == 0) continue;
    auto name = readThreadName(::dirfd(dir), tid);
    if (!name) continue;
    auto tags = hostTags;
    tags.addTag(TagKey::kThread, *name);
    tags.addTag(TagKey::kTag, std::to_string(tid));
    samples.emplace_back(Sample{"common.thread.cpu_usage", std::move(tags), now, millicores});
  }
  previous = std::move(current);
}

}  // namespace hf3fs::monitor
