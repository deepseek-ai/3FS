#include <csignal>
#include <folly/ScopeGuard.h>
#include <folly/experimental/TestUtil.h>
#include <gtest/gtest.h>
#include <sys/resource.h>

#include "tests/lib/Cluster.h"

namespace hf3fs::testing {
namespace {

// The subprocess entry point rejects unknown service names with a normal exit.
class UnknownClusterService : public mgmtd::MgmtdServer {
 public:
  using mgmtd::MgmtdServer::MgmtdServer;
};

TEST(ClusterAppTest, ExitedStartupReportsStatusAndCleansUp) {
  folly::test::TemporaryDirectory directory;
  App<UnknownClusterService> app;
  auto result = app.wait_start_subprocess("", "", (directory.path() / "unknown").string(), 5);

  ASSERT_FALSE(result);
  EXPECT_NE(result.error().message().find("exited with status 255"), std::string::npos);
  EXPECT_NO_THROW(app.stop_and_join());
  EXPECT_NO_THROW(app.stop_and_join());
}

TEST(ClusterAppTest, SignaledStartupReportsStatusAndCleansUp) {
  // A missing configuration makes the real service abort before it opens any
  // network connections. Do not leave a core dump for this expected failure.
  rlimit originalLimit{};
  ASSERT_EQ(getrlimit(RLIMIT_CORE, &originalLimit), 0);
  auto noCoreDump = originalLimit;
  noCoreDump.rlim_cur = 0;
  ASSERT_EQ(setrlimit(RLIMIT_CORE, &noCoreDump), 0);
  SCOPE_EXIT { EXPECT_EQ(setrlimit(RLIMIT_CORE, &originalLimit), 0); };

  folly::test::TemporaryDirectory directory;
  App<mgmtd::MgmtdServer> app;
  auto missingConfig = (directory.path() / "missing.toml").string();
  auto result = app.wait_start_subprocess(missingConfig, missingConfig, (directory.path() / "mgmtd").string(), 5);

  ASSERT_FALSE(result);
  EXPECT_NE(result.error().message().find(fmt::format("killed by signal {}", SIGABRT)), std::string::npos);
  EXPECT_NO_THROW(app.stop_and_join());
  EXPECT_NO_THROW(app.stop_and_join());
}

}  // namespace
}  // namespace hf3fs::testing
