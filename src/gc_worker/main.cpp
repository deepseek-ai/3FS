#include "common/app/TwoPhaseApplication.h"
#include "gc_worker/service/GcWorkerServer.h"
#include "memory/common/OverrideCppNewDelete.h"

int main(int argc, char *argv[]) {
  using namespace hf3fs;
  return TwoPhaseApplication<gc_worker::server::GcWorkerServer>().run(argc, argv);
}
