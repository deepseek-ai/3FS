#include "common/app/TwoPhaseApplication.h"
#include "fdb/FDBContext.h"
#include "memory/common/OverrideCppNewDelete.h"
#include "meta_cache_directory/server/MetaCacheDirectoryServer.h"

int main(int argc, char *argv[]) {
  hf3fs::kv::fdb::FDBNetworkGuard fdbNetwork;
  return hf3fs::TwoPhaseApplication<hf3fs::meta_cache_directory::server::MetaCacheDirectoryServer>().run(argc, argv);
}
