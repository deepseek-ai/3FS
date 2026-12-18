#pragma once

#include <folly/logging/xlog.h>
#include <gtest/gtest.h>

#include "common/net/ib/IBDevice.h"
#include "common/utils/ConfigBase.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::net::test {

class SetupIB : public ::testing::Test {
 public:
  static void SetUpTestSuite() {
    toml::table result = toml::parse(R"(
      default_network_zone = 'A'

      [[subnets]]
      subnet = '192.0.2.0/25'
      network_zones = [ 'A' ]

      [[subnets]]
      subnet = '192.0.2.128/25'
      network_zones = [ 'B' ]

      [[subnets]]
      subnet = '198.51.100.0/24'
      network_zones = [ 'C' ]
    )");

    static IBConfig config;
    ASSERT_OK(config.update(result, false));

    auto ib = IBManager::start(config);
    XLOGF_IF(FATAL, ib.hasError(), "IBManager start failed, result {}", ib.error());
    ASSERT_FALSE(IBDevice::all().empty());
  }
};

}  // namespace hf3fs::net::test