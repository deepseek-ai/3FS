#include "common/app/TwoPhaseApplication.h"
#include "fdb/FDBContext.h"
#include "memory/common/OverrideCppNewDelete.h"
#include "meta/service/MetaServer.h"

int main(int argc, char *argv[]) {
  hf3fs::kv::fdb::FDBNetworkGuard fdbNetwork;
  using namespace hf3fs;
  meta::server::MetaServer::abandonCacheOnStop();
  return TwoPhaseApplication<meta::server::MetaServer>().run(argc, argv);
}
