#include "FuseBuildInfo.h"

namespace hf3fs::fuse {
namespace {

#ifdef FUSE_READ_ONLY
__attribute__((used, retain, section(".hf3fs.build"))) const char kBuildMetadata[] =
    "HF3FS_FUSE_BUILD_V1\nkind=fuse\nmode=readonly\n";
constexpr std::string_view kBuildMode = "readonly";
#else
__attribute__((used, retain, section(".hf3fs.build"))) const char kBuildMetadata[] =
    "HF3FS_FUSE_BUILD_V1\nkind=fuse\nmode=readwrite\n";
constexpr std::string_view kBuildMode = "readwrite";
#endif

}  // namespace

std::string_view fuseBuildMode() { return kBuildMode; }

std::string_view fuseBuildMetadata() { return std::string_view(kBuildMetadata, sizeof(kBuildMetadata) - 1); }

}  // namespace hf3fs::fuse
