#pragma once

#include <atomic>
#include <gtest/gtest.h>
#include <memory>
#include <thread>
#include <utility>

#include "fdb/FDB.h"
#include "fdb/FDBConfig.h"
#include "fdb/FDBContext.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::testing {
using namespace hf3fs::kv;

class SetupFDB : public ::testing::Test {
 public:
  static void SetUpTestSuite() {
    static std::once_flag flag;
    std::call_once(flag, [] {
      kv::fdb::FDBConfig fdb_config;
      fdb_config.set_value_size_limit(1 << 20);
      // The first context fixes the network knobs; the network outlives it.
      fdb::FDBContext::create(fdb_config);
    });
  }
};

}  // namespace hf3fs::testing
