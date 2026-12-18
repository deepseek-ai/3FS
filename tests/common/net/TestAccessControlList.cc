#include <fcntl.h>
#include <folly/IPAddressV4.h>
#include <folly/ScopeGuard.h>
#include <folly/experimental/TestUtil.h>
#include <folly/logging/LogCategory.h>
#include <folly/logging/LoggerDB.h>
#include <folly/logging/test/TestLogHandler.h>
#include <fstream>
#include <gtest/gtest.h>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <tuple>
#include <type_traits>
#include <unistd.h>

#include "common/monitor/Monitor.h"
#include "common/net/AccessControlList.h"
#include "common/utils/Reflection.h"
#include "common/utils/StatusCode.h"
#include "common/utils/UtcTime.h"
#include "fbs/core/service/CoreServiceBase.h"
#include "fbs/ec_worker/SerdeService.h"
#include "fbs/gc_worker/SerdeService.h"
#include "fbs/meta/Service.h"
#include "fbs/mgmtd/MgmtdServiceBase.h"
#include "fbs/storage/Service.h"
#include "tests/GtestHelpers.h"
#include "tests/common/net/Echo.h"

namespace hf3fs::net {

namespace {

AccessControlList::Config makeConfig(const std::string &path, bool enable = true) {
  AccessControlList::Config cfg;
  cfg.set_enable(enable);
  cfg.set_file(path);
  return cfg;
}

void writeFile(const std::string &path, std::string_view content) {
  std::ofstream out(path, std::ios::trunc);
  out << content;
  out.close();
}

}  // namespace

TEST(TestAccessControlList, DisabledByDefault) {
  // Default config not enabled -> allow everything (incl. admin methods)
  AccessControlList::Config aclCfg = makeConfig("", false);
  AccessControlList acl(aclCfg);
  EXPECT_EQ(acl.allowed(folly::IPAddressV4("8.8.8.8")), AccessLevel::kAdmin);

  // enable=true but file empty -> also treated as not enabled
  AccessControlList::Config acl2Cfg = makeConfig("", true);
  AccessControlList acl2(acl2Cfg);
  EXPECT_EQ(acl2.allowed(folly::IPAddressV4("8.8.8.8")), AccessLevel::kAdmin);
}

TEST(TestAccessControlList, MatchSubnets) {
  folly::test::TemporaryFile file;
  auto path = file.path().string();
  writeFile(path, R"(
ro = ["10.0.0.0/8", "172.16.0.5"]
rw = ["192.168.1.0/24", "10.20.0.0/16"]
admin = ["10.20.30.0/24"]
)");
  AccessControlList::Config aclCfg = makeConfig(path);
  AccessControlList acl(aclCfg);
  ASSERT_OK(acl.reload());

  // admin takes priority over rw and ro
  EXPECT_EQ(acl.allowed(folly::IPAddressV4("10.20.30.40")), AccessLevel::kAdmin);
  // rw takes priority over ro
  EXPECT_EQ(acl.allowed(folly::IPAddressV4("192.168.1.99")), AccessLevel::kRW);
  EXPECT_EQ(acl.allowed(folly::IPAddressV4("10.20.5.5")), AccessLevel::kRW);
  // ro
  EXPECT_EQ(acl.allowed(folly::IPAddressV4("10.1.2.3")), AccessLevel::kRO);
  // exact /32 match in ro (outside any rw subnet)
  EXPECT_EQ(acl.allowed(folly::IPAddressV4("172.16.0.5")), AccessLevel::kRO);
  EXPECT_EQ(acl.allowed(folly::IPAddressV4("172.16.0.6")), AccessLevel::kDenied);
  // inside rw /24
  EXPECT_EQ(acl.allowed(folly::IPAddressV4("192.168.1.5")), AccessLevel::kRW);
  // not in any list
  EXPECT_EQ(acl.allowed(folly::IPAddressV4("8.8.8.8")), AccessLevel::kDenied);

  EXPECT_EQ(acl.roCount(), 2);
  EXPECT_EQ(acl.rwCount(), 2);
  EXPECT_EQ(acl.adminCount(), 1);
}

TEST(TestAccessControlList, IpModeCombinations) {
  folly::test::TemporaryFile file;
  auto path = file.path().string();
  writeFile(path, R"(
admin = ["10.9.0.0/16"]
rw    = ["10.1.0.0/16"]
ro    = ["10.2.0.0/16"]
)");
  AccessControlList::Config aclCfg = makeConfig(path);
  AccessControlList acl(aclCfg);
  ASSERT_OK(acl.reload());

  const folly::IPAddressV4 adminIP("10.9.0.1");
  const folly::IPAddressV4 rwIP("10.1.0.1");
  const folly::IPAddressV4 roIP("10.2.0.1");
  const folly::IPAddressV4 outIP("8.8.8.8");

  // Default TCP mode must not grant access or elevate privileges from a reported GID.
  ASSERT_EQ(aclCfg.ip_mode(), AclIpMode::TCP);
  for (const auto &gidIP : {adminIP, rwIP, roIP, outIP}) {
    for (const auto &[tcpIP, expected] : {std::pair{adminIP, AccessLevel::kAdmin},
                                          std::pair{rwIP, AccessLevel::kRW},
                                          std::pair{roIP, AccessLevel::kRO},
                                          std::pair{outIP, AccessLevel::kDenied}}) {
      EXPECT_EQ(acl.allowed(tcpIP, gidIP), expected);
      const auto info = acl.explain(tcpIP, gidIP);
      EXPECT_EQ(info.mode, AclIpMode::TCP);
      EXPECT_EQ(info.level, expected);
    }
  }

  // ANY is explicit opt-in: the higher access level of the two IPs wins.
  aclCfg.set_ip_mode(AclIpMode::ANY);
  EXPECT_EQ(acl.allowed(outIP, rwIP), AccessLevel::kRW);  // gid whitelisted, tcp not
  EXPECT_EQ(acl.allowed(rwIP, outIP), AccessLevel::kRW);  // tcp whitelisted, gid not
  EXPECT_EQ(acl.allowed(roIP, rwIP), AccessLevel::kRW);   // rw beats ro
  EXPECT_EQ(acl.allowed(roIP, adminIP), AccessLevel::kAdmin);
  EXPECT_EQ(acl.allowed(outIP, outIP), AccessLevel::kDenied);

  // ALL: the lower access level of the two IPs wins.
  aclCfg.set_ip_mode(AclIpMode::ALL);
  EXPECT_EQ(acl.allowed(outIP, rwIP), AccessLevel::kDenied);
  EXPECT_EQ(acl.allowed(rwIP, outIP), AccessLevel::kDenied);
  EXPECT_EQ(acl.allowed(roIP, rwIP), AccessLevel::kRO);
  EXPECT_EQ(acl.allowed(adminIP, adminIP), AccessLevel::kAdmin);

  // TCP: only the control-plane IP is considered.
  aclCfg.set_ip_mode(AclIpMode::TCP);
  EXPECT_EQ(acl.allowed(rwIP, outIP), AccessLevel::kRW);
  EXPECT_EQ(acl.allowed(outIP, rwIP), AccessLevel::kDenied);

  // GID: only the data-plane IP is considered when present.
  aclCfg.set_ip_mode(AclIpMode::GID);
  EXPECT_EQ(acl.allowed(outIP, rwIP), AccessLevel::kRW);
  EXPECT_EQ(acl.allowed(rwIP, outIP), AccessLevel::kDenied);

  // A missing GID IP degenerates every mode to TCP-only.
  for (auto mode : {AclIpMode::TCP, AclIpMode::GID, AclIpMode::ANY, AclIpMode::ALL}) {
    aclCfg.set_ip_mode(mode);
    EXPECT_EQ(acl.allowed(rwIP, std::nullopt), AccessLevel::kRW) << (int)mode;
    EXPECT_EQ(acl.allowed(outIP, std::nullopt), AccessLevel::kDenied) << (int)mode;
  }
}

TEST(TestAccessControlList, RuleMetricsTrackActiveSnapshot) {
  folly::test::TemporaryFile file;
  const auto path = file.path().string();
  auto config = makeConfig(path);
  AccessControlList acl(config);
  const std::string instance = "acl-metrics-test";
  const std::string otherInstance = "acl-metrics-other";
  auto cleanup = folly::makeGuard([&] {
    acl.reportMetrics(instance, false);
    acl.reportMetrics(otherInstance, false);
  });
  auto collect = [&](const std::string &group) {
    std::vector<monitor::Sample> samples;
    monitor::Monitor::getDefaultInstance().getCollector().collectAll(0, samples, true);
    std::map<std::string, int64_t> counts;
    for (const auto &sample : samples) {
      if (sample.name != "common.net.acl.rules") continue;
      const auto instanceTag = sample.tags.find("instance");
      if (instanceTag == sample.tags.end() || instanceTag->second != group) continue;
      const auto type = sample.tags.find("tag");
      if (type != sample.tags.end()) counts.emplace(type->second, sample.number());
    }
    return counts;
  };

  // No valid snapshot, and later empty rule lists, must not keep stale values.
  acl.reportMetrics(instance);
  EXPECT_TRUE(collect(instance).empty());
  writeFile(path, R"(ro = ["10.0.0.0/8", "192.168.0.0/16"]
rw = ["172.16.0.0/12"]
admin = ["127.0.0.1"]
)");
  ASSERT_OK(acl.reload());
  acl.reportMetrics(instance);
  acl.reportMetrics(otherInstance);
  const std::map<std::string, int64_t> expected{{"ro", 2}, {"rw", 1}, {"admin", 1}};
  EXPECT_EQ(collect(instance), expected);
  EXPECT_EQ(collect(instance), expected);  // Collection must not consume the gauge.

  writeFile(path, "rw = [");
  ASSERT_ERROR(acl.reload(), StatusCode::kInvalidConfig);
  acl.reportMetrics(instance);
  EXPECT_EQ(collect(instance), expected);

  writeFile(path, R"(rw = ["10.0.0.0/8"])");
  ASSERT_OK(acl.reload());
  acl.reportMetrics(instance);
  EXPECT_EQ(collect(instance), (std::map<std::string, int64_t>{{"rw", 1}}));
  EXPECT_EQ(collect(otherInstance), expected);

  config.set_enable(false);
  acl.reportMetrics(instance);
  EXPECT_TRUE(collect(instance).empty());
  config.set_enable(true);
  acl.reportMetrics(instance);
  EXPECT_EQ(collect(instance), (std::map<std::string, int64_t>{{"rw", 1}}));
  acl.reportMetrics(instance, false);  // Service group stopped.
  EXPECT_TRUE(collect(instance).empty());
}

TEST(TestAccessControlList, MissingAdminKeyIsEmpty) {
  // Old-style whitelist without the admin key still loads; no admin subnets.
  folly::test::TemporaryFile file;
  auto path = file.path().string();
  writeFile(path, "ro = []\nrw = [\"10.0.0.0/8\"]\n");
  AccessControlList::Config aclCfg = makeConfig(path);
  AccessControlList acl(aclCfg);
  ASSERT_OK(acl.reload());
  EXPECT_EQ(acl.adminCount(), 0);
  EXPECT_EQ(acl.allowed(folly::IPAddressV4("10.0.0.1")), AccessLevel::kRW);
}

TEST(TestAccessControlList, MaskBoundary) {
  folly::test::TemporaryFile file;
  auto path = file.path().string();
  writeFile(path, "ro = [\"10.0.0.0/24\"]\nrw = []\n");
  AccessControlList::Config aclCfg = makeConfig(path);
  AccessControlList acl(aclCfg);
  ASSERT_OK(acl.reload());

  EXPECT_EQ(acl.allowed(folly::IPAddressV4("10.0.0.0")), AccessLevel::kRO);
  EXPECT_EQ(acl.allowed(folly::IPAddressV4("10.0.0.255")), AccessLevel::kRO);
  EXPECT_EQ(acl.allowed(folly::IPAddressV4("10.0.1.0")), AccessLevel::kDenied);
}

TEST(TestAccessControlList, FailClosedOnMissingFile) {
  // enable=true but file does not exist -> fail closed (kDenied)
  AccessControlList::Config aclCfg = makeConfig("/nonexistent/access_control.toml");
  AccessControlList acl(aclCfg);
  EXPECT_EQ(acl.allowed(folly::IPAddressV4("10.0.0.1")), AccessLevel::kDenied);
}

TEST(TestAccessControlList, HotReload) {
  folly::test::TemporaryFile file;
  auto path = file.path().string();
  writeFile(path, "ro = [\"10.0.0.0/8\"]\nrw = []\n");
  AccessControlList::Config aclCfg = makeConfig(path);
  AccessControlList acl(aclCfg);
  ASSERT_OK(acl.reload());

  // Initially 10.0.0.1 is in ro
  EXPECT_EQ(acl.allowed(folly::IPAddressV4("10.0.0.1")), AccessLevel::kRO);
  // Rewrite the file: move 10.0.0.1 into rw. The next periodic reload (driven by the
  // ServiceGroup background task in production) re-reads and compares the rules.
  writeFile(path, "ro = []\nrw = [\"10.0.0.0/8\"]\n");
  ASSERT_OK(acl.reload());
  EXPECT_EQ(acl.allowed(folly::IPAddressV4("10.0.0.1")), AccessLevel::kRW);
}

TEST(TestAccessControlList, HotEnableAndCacheKey) {
  folly::test::TemporaryFile file;
  auto path = file.path().string();
  writeFile(path, "ro = [\"10.0.0.0/8\"]\nrw = []\n");
  AccessControlList::Config aclCfg = makeConfig(path, /*enable=*/false);
  AccessControlList acl(aclCfg);

  // disabled: allow all, even without any load
  EXPECT_EQ(acl.allowed(folly::IPAddressV4("10.0.0.1")), AccessLevel::kAdmin);

  // flip enable at runtime: fail closed until the next reload publishes a snapshot
  aclCfg.set_enable(true);
  EXPECT_EQ(acl.allowed(folly::IPAddressV4("10.0.0.1")), AccessLevel::kDenied);
  ASSERT_OK(acl.reload());
  EXPECT_EQ(acl.allowed(folly::IPAddressV4("10.0.0.1")), AccessLevel::kRO);

  // cacheKey: stable across no-op reloads; changed by a snapshot swap or ip_mode, so
  // per-transport cached decisions are invalidated by key mismatch
  auto key = acl.cacheKey();
  EXPECT_NE(key & ~uint64_t{0xff}, 0u);  // never 0: an empty cache slot never matches
  ASSERT_OK(acl.reload());               // unchanged rules after parsing: key stable
  EXPECT_EQ(acl.cacheKey(), key);
  writeFile(path, "ro = []\nrw = [\"10.0.0.0/8\"]\n");
  ASSERT_OK(acl.reload());
  EXPECT_NE(acl.cacheKey(), key);
  auto key2 = acl.cacheKey();
  aclCfg.set_ip_mode(AclIpMode::ALL);
  EXPECT_NE(acl.cacheKey(), key2);
}

TEST(TestAccessControlList, ReadFailureKeepsOldSnapshot) {
  folly::test::TemporaryFile file;
  auto path = file.path().string();
  writeFile(path, "ro = [\"10.0.0.0/8\"]\nrw = []\n");
  AccessControlList::Config aclCfg = makeConfig(path);
  AccessControlList acl(aclCfg);
  ASSERT_OK(acl.reload());
  EXPECT_EQ(acl.allowed(folly::IPAddressV4("10.0.0.1")), AccessLevel::kRO);

  // Delete the file -> read fails -> old snapshot is kept
  ASSERT_EQ(::unlink(path.c_str()), 0);
  ASSERT_ERROR(acl.reload(), StatusCode::kInvalidConfig);
  EXPECT_EQ(acl.allowed(folly::IPAddressV4("10.0.0.1")), AccessLevel::kRO);
}

TEST(TestAccessControlList, InvalidContentKeepsOldSnapshot) {
  folly::test::TemporaryFile file;
  auto path = file.path().string();
  writeFile(path, "ro = [\"10.0.0.0/8\"]\nrw = []\n");
  AccessControlList::Config aclCfg = makeConfig(path);
  AccessControlList acl(aclCfg);
  ASSERT_OK(acl.reload());
  EXPECT_EQ(acl.allowed(folly::IPAddressV4("10.0.0.1")), AccessLevel::kRO);

  // Valid TOML but semantically broken: strict parsing fails the whole load and the
  // old snapshot is kept (a lenient skip would silently shrink the whitelist).
  for (auto content : {
           "ro = \"10.0.0.0/8\"\n",      // key is not an array
           "ro = [\"10.0.0.0/800\"]\n",  // invalid mask
           "ro = [\"not-an-ip\"]\n",     // not an IP at all
           "ro = [\"::1/128\"]\n",       // IPv6 is not supported
           "ro = [123]\n",               // non-string entry
           // unknown key: a typo like "r0" must not silently publish a snapshot with
           // the intended list empty
           "r0 = [\"10.0.0.0/8\"]\n",
           "ro = [\"10.0.0.0/8\"]\nadmn = [\"10.1.0.0/16\"]\n",
       }) {
    writeFile(path, content);
    ASSERT_ERROR(acl.reload(), StatusCode::kInvalidConfig);
    EXPECT_EQ(acl.allowed(folly::IPAddressV4("10.0.0.1")), AccessLevel::kRO) << content;
  }
}

TEST(TestAccessControlList, FailClosedOnInvalidContentAtFirstLoad) {
  // Content error with no previously loaded snapshot -> fail closed (kDenied).
  folly::test::TemporaryFile file;
  auto path = file.path().string();
  writeFile(path, "ro = [\"10.0.0.0/800\"]\nrw = [\"10.0.0.0/8\"]\n");
  AccessControlList::Config aclCfg = makeConfig(path);
  AccessControlList acl(aclCfg);
  ASSERT_ERROR(acl.reload(), StatusCode::kInvalidConfig);
  EXPECT_EQ(acl.allowed(folly::IPAddressV4("10.0.0.1")), AccessLevel::kDenied);
}

TEST(TestAccessControlList, ParseFailureKeepsOldSnapshot) {
  folly::test::TemporaryFile file;
  auto path = file.path().string();
  writeFile(path, "ro = [\"10.0.0.0/8\"]\nrw = []\n");
  AccessControlList::Config aclCfg = makeConfig(path);
  AccessControlList acl(aclCfg);
  ASSERT_OK(acl.reload());
  EXPECT_EQ(acl.allowed(folly::IPAddressV4("10.0.0.1")), AccessLevel::kRO);

  // Corrupt the file -> reload fails -> old snapshot is kept
  writeFile(path, "ro = [\n");  // invalid TOML
  ASSERT_ERROR(acl.reload(), StatusCode::kInvalidConfig);
  EXPECT_EQ(acl.allowed(folly::IPAddressV4("10.0.0.1")), AccessLevel::kRO);
}

TEST(TestAccessControlList, ReloadRecoversWithUnchangedMtime) {
  folly::test::TemporaryFile file;
  const auto path = file.path().string();
  auto rewrite = [&](std::string_view content) {
    writeFile(path, content);
    const struct timespec times[2] = {{1'700'000'000, 123456789}, {1'700'000'000, 123456789}};
    return ::utimensat(AT_FDCWD, path.c_str(), times, 0);
  };
  ASSERT_EQ(rewrite("ro = [\"10.0.0.0/8\"]\n"), 0);
  auto config = makeConfig(path);
  AccessControlList acl(config);
  ASSERT_OK(acl.reload());
  const folly::IPAddressV4 ip("10.0.0.1");
  const auto first = acl.explain(ip);
  const auto firstKey = acl.cacheKey();
  EXPECT_EQ(first.level, AccessLevel::kRO);

  // A partial invalid write must not publish a new version or cached decision.
  ASSERT_EQ(rewrite("rw = ["), 0);
  ASSERT_ERROR(acl.reload(), StatusCode::kInvalidConfig);
  EXPECT_EQ(acl.explain(ip).version, first.version);
  EXPECT_EQ(acl.allowed(ip), AccessLevel::kRO);
  EXPECT_EQ(acl.cacheKey(), firstKey);

  // The completed write has exactly the same timestamp as both earlier files.
  ASSERT_EQ(rewrite("rw = [\"10.0.0.0/8\"]\n"), 0);
  ASSERT_OK(acl.reload());
  EXPECT_EQ(acl.allowed(ip), AccessLevel::kRW);
  EXPECT_GT(acl.explain(ip).version, first.version);
  EXPECT_NE(acl.cacheKey(), firstKey);

  // An empty intermediate file is valid and denies all, but cannot get stuck.
  ASSERT_EQ(rewrite(""), 0);
  ASSERT_OK(acl.reload());
  EXPECT_EQ(acl.allowed(ip), AccessLevel::kDenied);
  const auto emptyVersion = acl.explain(ip).version;
  ASSERT_EQ(rewrite("admin = [\"10.0.0.0/8\"]\n"), 0);
  ASSERT_OK(acl.reload());
  EXPECT_EQ(acl.allowed(ip), AccessLevel::kAdmin);
  EXPECT_GT(acl.explain(ip).version, emptyVersion);
}

TEST(TestAccessControlList, LogsPublishedHistoryOnly) {
  auto &logger = folly::LoggerDB::get();
  auto *category = logger.getCategory("");
  auto handlers = category->getHandlers();
  const auto level = category->getLevelInfo();
  auto restore = folly::makeGuard([&] {
    category->replaceHandlers(std::move(handlers));
    logger.setLevel(category, level.first, level.second);
  });
  auto handler = std::make_shared<folly::TestLogHandler>();
  category->replaceHandlers({handler});
  logger.setLevel(category, folly::LogLevel::INFO);

  folly::test::TemporaryFile file;
  const auto path = file.path().string();
  writeFile(path, "ro = [\"10.0.0.0/8\"]\n");
  auto config = makeConfig(path);
  AccessControlList acl(config);
  ASSERT_OK(acl.reload());
  const folly::IPAddressV4 ip("10.0.0.1");
  auto version = acl.explain(ip).version;
  auto key = acl.cacheKey();
  ASSERT_EQ(handler->getMessages().size(), 1);
  const auto &initial = handler->getMessages().front().first;
  EXPECT_EQ(initial.getLevel(), folly::LogLevel::INFO);
  EXPECT_NE(initial.getMessage().find("previous_version=0"), std::string::npos);
  EXPECT_NE(initial.getMessage().find("ro: [] -> [10.0.0.0/8]"), std::string::npos);

  ASSERT_OK(acl.reload());
  // Comments, whitespace and spelling of an empty array do not change rules.
  writeFile(path, "# same policy\n ro=[ '10.0.0.0/8' ]\nrw=[]\nadmin=[]\n");
  ASSERT_OK(acl.reload());
  EXPECT_EQ(acl.explain(ip).version, version);
  EXPECT_EQ(acl.cacheKey(), key);
  EXPECT_EQ(handler->getMessages().size(), 1);

  const std::string changed = "rw = [\"10.0.0.0/8\"]\nadmin = [\"192.0.2.1\"]\n";
  writeFile(path, changed);
  ASSERT_OK(acl.reload());
  ASSERT_EQ(handler->getMessages().size(), 2);
  const auto &update = handler->getMessages().back().first.getMessage();
  EXPECT_NE(update.find(fmt::format("previous_version={}", version)), std::string::npos);
  EXPECT_NE(update.find("ro: [10.0.0.0/8] -> []"), std::string::npos);
  EXPECT_NE(update.find("rw: [] -> [10.0.0.0/8]"), std::string::npos);
  EXPECT_NE(update.find("admin: [] -> [192.0.2.1/32]"), std::string::npos);
  version = acl.explain(ip).version;
  key = acl.cacheKey();
  writeFile(path, "admn = []");
  ASSERT_ERROR(acl.reload(), StatusCode::kInvalidConfig);
  EXPECT_EQ(acl.explain(ip).version, version);
  EXPECT_EQ(acl.cacheKey(), key);
  EXPECT_EQ(handler->getMessages().size(), 2);

  // Moving an unchanged policy to another file must update diagnostic provenance.
  folly::test::TemporaryFile other;
  writeFile(other.path().string(), changed);
  config.set_file(other.path().string());
  ASSERT_OK(acl.reload());
  ASSERT_EQ(handler->getMessages().size(), 3);
  EXPECT_EQ(acl.explain(ip).file, other.path().string());
  EXPECT_GT(acl.explain(ip).version, version);
  const auto &moved = handler->getMessages().back().first.getMessage();
  EXPECT_NE(moved.find("file=" + other.path().string()), std::string::npos);
  EXPECT_NE(moved.find("previous_file=" + path), std::string::npos);
}

// Collect all real method ids of a service (via the compile-time reflection used by
// MethodExtractor).
template <class Fields, size_t I = 0>
void collectMethodIds(std::set<uint16_t> &ids) {
  if constexpr (I < std::tuple_size_v<Fields>) {
    using F = std::tuple_element_t<I, Fields>;
    ids.insert(F::id);
    collectMethodIds<Fields, I + 1>(ids);
  }
}

// Verify a service's method access table is consistent with the methods actually
// registered via SERDE_SERVICE_METHOD: every listed id is a real method and no id
// appears in more than one of the read / dynamic / admin lists (an earlier entry
// shadows the later check in access()). Methods not listed default to write, the
// safe default.
template <template <class> class ServiceTpl>
void verifyMethodTable(std::string_view name) {
  using Service = ServiceTpl<void>;
  using Fields = refl::Helper::FieldInfoList<Service>;
  std::set<uint16_t> all;
  collectMethodIds<Fields>(all);
  EXPECT_FALSE(all.empty()) << name << ": no methods reflected for service";

  std::set<uint16_t> seen;
  for (auto id : serde::detail::ReadonlyMethodIds<Service>::value) {
    EXPECT_TRUE(all.count(id)) << name << ": read method " << id << " is not a real method";
    EXPECT_TRUE(seen.insert(id).second) << name << ": duplicate read method " << id;
  }
  for (auto id : serde::detail::DynamicMethodIds<Service>::value) {
    EXPECT_TRUE(all.count(id)) << name << ": dynamic method " << id << " is not a real method";
    EXPECT_TRUE(seen.insert(id).second) << name << ": method " << id << " is in both read and dynamic lists";
  }
  for (auto id : serde::detail::AdminMethodIds<Service>::value) {
    EXPECT_TRUE(all.count(id)) << name << ": admin method " << id << " is not a real method";
    EXPECT_TRUE(seen.insert(id).second) << name << ": admin method " << id << " is also in another list";
  }
}

TEST(TestMethodTables, ConsistentWithRegisteredMethods) {
  verifyMethodTable<test::Echo>("Echo");
  verifyMethodTable<meta::MetaSerde>("MetaSerde");
  verifyMethodTable<storage::StorageSerde>("StorageSerde");
  verifyMethodTable<mgmtd::MgmtdServiceBase>("Mgmtd");
  verifyMethodTable<core::CoreServiceBase>("Core");
  verifyMethodTable<ec_worker::EcWorkerSerde>("EcWorkerSerde");
  verifyMethodTable<gc_worker::GcWorkerSerde>("GcWorkerSerde");
}

// Request-level access decisions of the meta dynamic methods remove(7) / open(8) /
// close(10) / rename(11).
TEST(TestMethodTables, MetaDynamicAccess) {
  auto access = meta::MetaSerde<void>::dynamicAccess;
  using serde::MethodAccess;

  // remove(7): a recursive remove issued as root is admin-only; every other
  // combination is a plain write.
  meta::RemoveReq remove;
  remove.user.uid = flat::Uid(0);
  remove.recursive = true;
  EXPECT_EQ(access(7, &remove), MethodAccess::Admin);  // root + recursive
  remove.recursive = false;
  EXPECT_EQ(access(7, &remove), MethodAccess::Write);  // root, not recursive
  remove.user.uid = flat::Uid(1000);
  remove.recursive = true;
  EXPECT_EQ(access(7, &remove), MethodAccess::Write);  // recursive, not root

  // open(8): read-only open is a read.
  meta::OpenReq open;
  open.flags = meta::OpenFlags(O_RDONLY);
  EXPECT_EQ(access(8, &open), MethodAccess::Read);
  // O_TRUNC is a write even with O_RDONLY (the meta server honors it, see OpenOp).
  open.flags = meta::OpenFlags(O_RDONLY | O_TRUNC);
  EXPECT_EQ(access(8, &open), MethodAccess::Write);
  // Write access modes and O_CREAT are writes.
  open.flags = meta::OpenFlags(O_RDWR);
  EXPECT_EQ(access(8, &open), MethodAccess::Write);
  open.flags = meta::OpenFlags(O_WRONLY);
  EXPECT_EQ(access(8, &open), MethodAccess::Write);
  open.flags = meta::OpenFlags(O_RDONLY | O_CREAT);
  EXPECT_EQ(access(8, &open), MethodAccess::Write);

  // close(10): closing a read session (atime only) is a read.
  meta::CloseReq close;
  close.atime = UtcClock::now();
  EXPECT_EQ(access(10, &close), MethodAccess::Read);
  // updateLength or mtime implies a write session -> write.
  close.updateLength = true;
  EXPECT_EQ(access(10, &close), MethodAccess::Write);
  close.updateLength = false;
  close.mtime = UtcClock::now();
  EXPECT_EQ(access(10, &close), MethodAccess::Write);

  // rename(11): a move to trash issued as root is admin-only (mass-deletion path);
  // every other rename is a plain write.
  meta::RenameReq rename;
  rename.user.uid = flat::Uid(0);
  rename.moveToTrash = true;
  EXPECT_EQ(access(11, &rename), MethodAccess::Admin);  // root + moveToTrash
  rename.moveToTrash = false;
  EXPECT_EQ(access(11, &rename), MethodAccess::Write);  // root, plain rename
  rename.user.uid = flat::Uid(1000);
  rename.moveToTrash = true;
  EXPECT_EQ(access(11, &rename), MethodAccess::Write);  // moveToTrash, not root

  // A dynamic method id without an explicit rule fails closed in both directions:
  // admin-only, the most restrictive level.
  EXPECT_EQ(access(9999, nullptr), MethodAccess::Admin);
}

TEST(TestMethodTables, MetaRootRecursiveRemovePolicy) {
  using serde::MethodAccess;
  auto access = meta::MetaSerde<>::dynamicAccessWithPolicy;
  for (bool requiresAdmin : {true, false}) {
    for (auto uid : {0, 1000}) {
      for (bool recursive : {true, false}) {
        meta::RemoveReq remove;
        remove.user.uid = flat::Uid(uid);
        remove.recursive = recursive;
        EXPECT_EQ(access(meta::MetaSerde<>::removeMethodId, &remove, requiresAdmin),
                  requiresAdmin && uid == 0 && recursive ? MethodAccess::Admin : MethodAccess::Write);
      }
    }
    meta::RenameReq rename;
    rename.user.uid = flat::Uid(0);
    rename.moveToTrash = true;
    EXPECT_EQ(access(meta::MetaSerde<>::renameMethodId, &rename, requiresAdmin), MethodAccess::Admin);
    EXPECT_EQ(access(9999, nullptr, requiresAdmin), MethodAccess::Admin);
  }
}

TEST(TestAccessControlList, ExplanationUsesActiveSnapshotAndPriority) {
  folly::test::TemporaryFile file;
  writeFile(file.path().string(), R"(
    admin = ["10.1.0.0/16"]
    rw = ["192.168.0.0/16", "10.0.0.0/8"]
    ro = ["10.2.3.4/32"]
  )");
  auto config = makeConfig(file.path().string());
  AccessControlList acl(config);
  ASSERT_OK(acl.reload());
  const folly::IPAddressV4 tcp("10.2.3.4"), gid("10.1.2.3");
  auto info = acl.explain(tcp);
  EXPECT_EQ(info.level, AccessLevel::kRW);
  EXPECT_EQ(info.tcp.rule, "rw[2]=10.0.0.0/8");
  EXPECT_TRUE(info.loaded);
  for (auto mode : {AclIpMode::TCP, AclIpMode::GID, AclIpMode::ANY, AclIpMode::ALL}) {
    config.set_ip_mode(mode);
    info = acl.explain(tcp, gid);
    EXPECT_EQ(info.level, acl.allowed(tcp, gid));
    ASSERT_TRUE(info.gid.has_value());
    EXPECT_EQ(info.gid->rule, "admin[1]=10.1.0.0/16");
    EXPECT_EQ(acl.explain(tcp).level, acl.allowed(tcp));
  }
  // A broken update must explain the retained snapshot, not the new file text.
  writeFile(file.path().string(), "admn = []");
  EXPECT_TRUE(acl.reload().hasError());
  EXPECT_EQ(acl.explain(tcp).tcp.rule, "rw[2]=10.0.0.0/8");
  EXPECT_EQ(acl.explain(tcp).version, info.version);
  EXPECT_EQ(acl.explain(folly::IPAddressV4("203.0.113.1")).level, AccessLevel::kDenied);
  config.set_enable(false);
  EXPECT_EQ(acl.explain(tcp).level, AccessLevel::kAdmin);
  EXPECT_FALSE(acl.explain(tcp).enabled);
}

TEST(TestAccessControlList, ExplanationFailsClosedWithoutSnapshot) {
  folly::test::TemporaryFile file;
  writeFile(file.path().string(), "rw = [false]");
  auto config = makeConfig(file.path().string());
  AccessControlList acl(config);
  EXPECT_TRUE(acl.reload().hasError());
  auto info = acl.explain(folly::IPAddressV4("127.0.0.1"));
  EXPECT_FALSE(info.loaded);
  EXPECT_TRUE(info.enabled);
  EXPECT_EQ(info.level, AccessLevel::kDenied);
  EXPECT_EQ(info.tcp.rule, "no valid snapshot (fail closed)");
}

}  // namespace hf3fs::net
