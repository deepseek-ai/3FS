#pragma once

#include <charconv>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <optional>
#include <string_view>
#include <utility>

#include "common/utils/Result.h"
#define FUSE_USE_VERSION 312
#include "fuse_lowlevel.h"

namespace hf3fs::fuse {
class RootUserMapping {
 public:
  template <typename GetEnv = decltype(&std::getenv)>
  Result<Void> init(GetEnv getEnv = &std::getenv) {
    target_.reset();
    const auto *uidEnv = getEnv("HF3FS_MAP_TO_UID");
    if (!uidEnv) {
      return Void{};
    }

    auto uid = parseId("HF3FS_MAP_TO_UID", uidEnv);
    RETURN_ON_ERROR(uid);
    auto gid = parseId("HF3FS_MAP_TO_GID", getEnv("HF3FS_MAP_TO_GID"));
    RETURN_ON_ERROR(gid);
    target_.emplace(*uid, *gid);
    return Void{};
  }

  fuse_ctx map(fuse_ctx ctx) const {
    if (target_ && ctx.uid == 0 && ctx.gid == 0) {
      ctx.uid = target_->first;
      ctx.gid = target_->second;
    }
    return ctx;
  }

  bool isMappedIdentity(uid_t uid, gid_t gid) const {
    return target_ && target_->first == uid && target_->second == gid;
  }

 private:
  static Result<uint32_t> parseId(const char *name, const char *value) {
    if (!value) {
      return makeError(StatusCode::kInvalidArg, fmt::format("{} is required when HF3FS_MAP_TO_UID is set", name));
    }
    std::string_view text(value);
    uint32_t id = 0;
    auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), id);
    if (error != std::errc{} || end != text.data() + text.size() || id == std::numeric_limits<uint32_t>::max()) {
      return makeError(StatusCode::kInvalidArg, fmt::format("{} must be a decimal ID in [0, 4294967294]", name));
    }
    return id;
  }

  std::optional<std::pair<uid_t, gid_t>> target_;
};

fuse_ctx getRequestContext(fuse_req_t req);
}  // namespace hf3fs::fuse
