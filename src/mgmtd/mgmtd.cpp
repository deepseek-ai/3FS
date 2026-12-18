#include "common/app/TwoPhaseApplication.h"
#include "fdb/FDBContext.h"
#include "memory/common/OverrideCppNewDelete.h"
#include "mgmtd/MgmtdServer.h"

int main(int argc, char *argv[]) {
  hf3fs::kv::fdb::FDBNetworkGuard fdbNetwork;
  using namespace hf3fs;
  return TwoPhaseApplication<mgmtd::MgmtdServer>().run(argc, argv);
}
