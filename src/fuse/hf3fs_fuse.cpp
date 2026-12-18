#ifdef ENABLE_FUSE_APPLICATION

#include "FuseApplication.h"

int main(int argc, char *argv[]) {
  gflags::AllowCommandLineReparsing();
  using namespace hf3fs;
  return fuse::FuseApplication().run(argc, argv);
}
#else
#include <cstdlib>
#include <folly/ScopeGuard.h>

#include "FuseBuildInfo.h"
#include "FuseConfig.h"
#include "FuseMainLoop.h"
#include "FuseOps.h"
#include "common/logging/LogInit.h"

using namespace hf3fs;
using namespace hf3fs::fuse;

int main(int argc, char *argv[]) {
  gflags::AllowCommandLineReparsing();
  FuseConfig hf3fsConfig;
  if (auto res = hf3fsConfig.init(&argc, &argv); !res) {
    XLOGF(ERR, "Init fuse config failed: {}", res.error());
    return EXIT_FAILURE;
  }

  auto ibResult = net::IBManager::start(hf3fsConfig.ib_devices());
  XLOGF_IF(FATAL, !ibResult, "Failed to start IBManager: {}", ibResult.error());
  SCOPE_EXIT { hf3fs::net::IBManager::stop(); };

  auto logConfigStr = logging::generateLogConfig(hf3fsConfig.log(), String("hf3fs_fuse"));
  XLOGF(INFO, "LogConfig: {}", logConfigStr);
  logging::initOrDie(logConfigStr);
  XLOGF(INFO, "{}", VersionInfo::full());
  XLOGF(INFO, "FUSE build mode: {}", fuseBuildMode());

  auto monitorResult = monitor::Monitor::start(hf3fsConfig.monitor());
  XLOGF_IF(FATAL, !monitorResult, "Start monitor failed: {}", monitorResult.error());

  auto physicalHostnameRes = SysResource::hostname(/*physicalMachineName=*/true);
  XLOGF_IF(FATAL, !physicalHostnameRes, "Get physical hostname failed: {}", physicalHostnameRes.error());

  auto containerHostnameRes = SysResource::hostname(/*physicalMachineName=*/false);
  XLOGF_IF(FATAL, !containerHostnameRes, "Get container hostname failed: {}", containerHostnameRes.error());

  flat::AppInfo appInfo;
  appInfo.clusterId = hf3fsConfig.cluster_id();
  appInfo.hostname = *physicalHostnameRes;
  appInfo.podname = *containerHostnameRes;
  appInfo.pid = SysResource::pid();
  appInfo.releaseVersion = flat::ReleaseVersion::fromVersionInfo();

  auto &d = AsyncFuse::getFuseClientsInstance();
  if (auto res = d.init(appInfo, hf3fsConfig.mountpoint(), hf3fsConfig.token_file(), hf3fsConfig); !res) {
    XLOGF(FATAL, "Init fuse clients failed: {}", res.error());
  }
  SCOPE_EXIT { d.stop(); };

  AsyncFuse::getInstance().init(hf3fsConfig);
  SCOPE_EXIT { AsyncFuse::getInstance().stop(); };

  return fuseMainLoop(argv[0],
                      hf3fsConfig.allow_other(),
                      hf3fsConfig.mountpoint(),
                      hf3fsConfig.io_bufs().max_buf_size(),
                      hf3fsConfig.cluster_id(),
                      hf3fsConfig.extra_args());
}

#endif
