#include "common/app/TwoPhaseApplication.h"
#include "ec_worker/service/EcWorkerServer.h"
#include "fdb/FDBContext.h"
#include "memory/common/OverrideCppNewDelete.h"

int main(int argc, char *argv[]) {
  hf3fs::kv::fdb::FDBNetworkGuard fdbNetwork;
  using namespace hf3fs;
  return TwoPhaseApplication<ec_worker::server::EcWorkerServer>().run(argc, argv);
}
