#include "FileUtils.h"

#include <fstream>
#include <sstream>

namespace hf3fs {
Result<std::string> loadFile(const Path &path) {
  try {
    std::ifstream file(path);
    std::stringstream buffer;
    buffer << file.rdbuf();
    return buffer.str();
  } catch (const std::exception &e) {
    return makeError(StatusCode::kIOError, fmt::format("Error when read {}: {}", path, e.what()));
  }
}

Result<Void> storeToFile(const Path &path, const std::string &content) {
  try {
    std::ofstream file(path);
    file << content;
    return Void{};
  } catch (const std::exception &e) {
    return makeError(StatusCode::kIOError, fmt::format("Error when write to {}: {}", path, e.what()));
  }
}

}  // namespace hf3fs
