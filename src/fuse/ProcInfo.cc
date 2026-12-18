#include "fuse/ProcInfo.h"

#include <cstdlib>
#include <fstream>
#include <sstream>

namespace hf3fs::fuse {

pid_t proc_tgid(pid_t tid) {
  std::ifstream f("/proc/" + std::to_string(tid) + "/status");
  std::string line;
  while (std::getline(f, line)) {
    if (line.starts_with("Tgid:")) {
      return atoi(line.c_str() + 5);
    }
  }
  return tid;
}

uint64_t proc_starttime(pid_t pid) {
  if (pid <= 0) {
    return 0;
  }
  std::ifstream f("/proc/" + std::to_string(pid) + "/stat");
  std::string line;
  if (!std::getline(f, line)) {
    return 0;
  }
  auto rp = line.rfind(')');  // comm field may contain spaces, parse from past it
  if (rp == std::string::npos) {
    return 0;
  }
  std::istringstream iss(line.substr(rp + 1));
  std::string tok;
  for (int field = 3; field <= 21; ++field) {  // state is field 3, starttime is field 22
    iss >> tok;
  }
  uint64_t startTime = 0;
  iss >> startTime;
  return startTime;
}

std::string proc_cmdline(pid_t pid) {
  std::ifstream f("/proc/" + std::to_string(pid) + "/cmdline");
  std::stringstream buffer;
  buffer << f.rdbuf();
  auto name = buffer.str();
  for (auto &c : name) {
    if (c == 0) {
      c = ' ';
    }
  }
  return name;
}

}  // namespace hf3fs::fuse
