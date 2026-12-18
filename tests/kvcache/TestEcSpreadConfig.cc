#include <csignal>
#include <folly/executors/GlobalExecutor.h>
#include <gtest/gtest.h>

#include "client/kvcache/KvCacheClient.h"
#include "tests/FakeMgmtdClient.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::kvcache {
namespace {

class EcSpreadConfigTest : public ::testing::Test {
 protected:
  void SetUp() override {
    ::testing::FLAGS_gtest_death_test_style = "threadsafe";
    mgmtd =
        hf3fs::tests::FakeMgmtdClient::create({{flat::ChainTableId(1), 3, 1}, {flat::ChainTableId(2), 12, 1}}, 0, 0);
    auto routing = mgmtd->cloneRoutingInfo();
    flat::CrEcMappingInfo mapping;
    mapping.crChainTableId = flat::ChainTableId(1);
    mapping.crChainTableVersion = flat::ChainTableVersion(1);
    mapping.ecChainTableId = flat::ChainTableId(2);
    mapping.ecChainTableVersion = flat::ChainTableVersion(1);
    mapping.encodingArgs.dataFragments = 2;
    mapping.encodingArgs.parityFragments = 2;
    mapping.encodingArgs.encodingType = erasure_coding::EncodingType::ISA_L_RS_CAUCHY;
    routing->raw()->crEcMappings[flat::CrEcMappingId(1)] = mapping;
    mgmtd->setRoutingInfo(routing);
    ASSERT_OK(config.update(std::string_view(R"(
[[table_configs]]
name = "a"
chains_per_tree = 1
chain_mapper = "hash_v3"
cr_chain_table_id = 1
cr_chain_table_version = 1
[table_configs.per_blob_ec_group]
enabled = true
chain_table_id = 2
chain_table_version = 1
data_fragments = 2
parity_fragments = 2
cr_group_size = 1
ec_spread_factor = 3
)"),
                            false));
    auto tables = config.table_configs();
    tables.push_back(tables.front());
    tables.back().set_name("b");
    ASSERT_TRUE(config.set_table_configs(tables));
    client = std::make_unique<KvCacheClient>(config, storageConfig, *mgmtd);
    ASSERT_OK(client->start(folly::getGlobalCPUExecutor()));
  }

  void TearDown() override {
    if (client) client->stop();
  }

  Result<Void> updateTables(std::vector<KvTableConfig> tables) {
    toml::array array;
    for (auto &tc : tables) array.push_back(tc.toToml());
    toml::table update;
    update.insert("table_configs", std::move(array));
    auto text = config::tomlToString(update);
    return config.atomicallyUpdate(std::string_view(text));
  }

  KvCacheClientConfig config;
  StorageClient::Config storageConfig;
  std::shared_ptr<hf3fs::tests::FakeMgmtdClient> mgmtd;
  std::unique_ptr<KvCacheClient> client;
};

TEST_F(EcSpreadConfigTest, InvalidUpdateKeepsEntireEffectiveSnapshotUntilCorrected) {
  auto before = client->getEffectiveConfig();
  auto tables = config.table_configs();
  ASSERT_TRUE(config.set_gc_mark_started_after(1_s));
  ASSERT_TRUE(config.set_uid(flat::Uid(123)));
  ASSERT_TRUE(config.set_max_meta_chunk_size(8_KB));
  ASSERT_TRUE(config.set_enable_checksum_on_read(false));
  EXPECT_EQ(client->getEffectiveConfig(), before);  // Raw setters do not publish.
  tables.erase(tables.begin());                     // Remove a while making b's routing invalid.
  tables.front().per_blob_ec_group().set_ec_spread_factor(2);
  if constexpr (folly::kIsDebug) {
    EXPECT_EXIT((void)updateTables(tables), ::testing::KilledBySignal(SIGABRT), "");
  } else {
    ASSERT_OK(updateTables(tables));  // Raw config updates; effective config is rejected.
    EXPECT_EQ(config.table_configs().size(), 1);
    EXPECT_EQ(client->getEffectiveConfig(), before);
    ASSERT_OK(config.atomicallyUpdate(std::string_view("max_tolerated_failures = 1")));
    EXPECT_EQ(client->getEffectiveConfig(), before);
    ASSERT_OK(config.atomicallyUpdate(std::string_view("per_blob_ec_rollback = true")));
    EXPECT_EQ(client->getEffectiveConfig(), before);
    EXPECT_FALSE((*client->getTableConfig("a"))->per_blob_ec_rollback);
  }
  // Only an administrator's valid correction may publish a new snapshot.
  tables.front().per_blob_ec_group().set_ec_spread_factor(3);
  ASSERT_OK(updateTables(tables));
  EXPECT_FALSE(client->getTableConfig("a"));
  EXPECT_EQ(client->getEffectiveConfig()->tables.size(), 1);
  EXPECT_NE(client->getEffectiveConfig(), before);
  auto accepted = client->getEffectiveConfig();
  EXPECT_EQ(accepted->gc_mark_started_after, 1_s);
  EXPECT_EQ(accepted->uid, flat::Uid(123));
  EXPECT_EQ(accepted->max_meta_chunk_size, 8_KB);
  EXPECT_FALSE(accepted->enable_checksum_on_read);
  const auto &table = *accepted->tables.at("b");
  EXPECT_EQ(table.gc_mark_started_after, accepted->gc_mark_started_after);
  EXPECT_EQ(table.uid, accepted->uid);
  EXPECT_EQ(table.max_meta_chunk_size, accepted->max_meta_chunk_size);
  EXPECT_EQ(table.enable_checksum_on_read, accepted->enable_checksum_on_read);
  if constexpr (!folly::kIsDebug) {
    EXPECT_TRUE((*client->getTableConfig("b"))->per_blob_ec_rollback);
    EXPECT_EQ((*client->getTableConfig("b"))->max_tolerated_failures, 1);
  }
}

TEST_F(EcSpreadConfigTest, RollbackDoesNotBypassInvalidStartup) {
  client->stop();
  EXPECT_FALSE(client->getEffectiveConfig());
  ASSERT_ERROR(client->getTableConfig("a"), StorageClientCode::kNotInitialized);
  auto tables = config.table_configs();
  tables.front().per_blob_ec_group().set_ec_spread_factor(2);
  ASSERT_TRUE(config.set_table_configs(tables));
  ASSERT_TRUE(config.set_per_blob_ec_rollback(true));
  EXPECT_FALSE(client->start(folly::getGlobalCPUExecutor()));
  EXPECT_FALSE(client->getEffectiveConfig());
  ASSERT_ERROR(client->getTableConfig("a"), StorageClientCode::kNotInitialized);

  tables.front().per_blob_ec_group().set_ec_spread_factor(3);
  ASSERT_TRUE(config.set_table_configs(tables));
  ASSERT_OK(client->start(folly::getGlobalCPUExecutor()));
  EXPECT_TRUE((*client->getTableConfig("a"))->per_blob_ec_rollback);
  EXPECT_FALSE((*client->getTableConfig("a"))->per_blob_ec_group);
  ASSERT_OK(config.atomicallyUpdate(std::string_view("per_blob_ec_rollback = false")));
  EXPECT_FALSE((*client->getTableConfig("a"))->per_blob_ec_rollback);
  ASSERT_TRUE((*client->getTableConfig("a"))->per_blob_ec_group);
}

TEST_F(EcSpreadConfigTest, UnknownMapperCannotSilentlyDropAnEffectiveTable) {
  auto tables = config.table_configs();
  tables.front().per_blob_ec_group().set_ec_spread_factor(1);
  tables.front().set_chain_mapper("unknown");
  if constexpr (folly::kIsDebug) {
    EXPECT_EXIT((void)updateTables(tables), ::testing::KilledBySignal(SIGABRT), "");
  } else {
    auto before = client->getEffectiveConfig();
    ASSERT_OK(updateTables(tables));
    EXPECT_EQ(client->getEffectiveConfig(), before);
  }
  ASSERT_OK(client->getTableConfig("a"));
  EXPECT_EQ((*client->getTableConfig("a"))->chain_mapper_name, "hash_v3");
  EXPECT_EQ(client->getEffectiveConfig()->tables.size(), 2);
}

TEST_F(EcSpreadConfigTest, MappingExpansionPreservesPinnedLayouts) {
  mgmtd->addChainTable(flat::ChainTableId(1), 6);
  mgmtd->addChainTable(flat::ChainTableId(2), 24);
  auto routing = mgmtd->cloneRoutingInfo();
  auto &mapping = routing->raw()->crEcMappings.at(flat::CrEcMappingId(1));
  mapping.crChainTableVersion = flat::ChainTableVersion(2);
  mapping.ecChainTableVersion = flat::ChainTableVersion(2);
  mgmtd->setRoutingInfo(routing);
  auto tables = config.table_configs();
  tables.front().set_max_tolerated_failures(1);
  ASSERT_OK(updateTables(tables));
  EXPECT_EQ((*client->getTableConfig("a"))->max_tolerated_failures, 1);
  EXPECT_EQ((*client->getTableConfig("a"))->cr_chain_table_version, flat::ChainTableVersion(1));

  // Equal sizes alone do not establish compatibility: reject a changed prefix.
  routing = mgmtd->cloneRoutingInfo();
  auto &chains = routing->raw()->chainTables.at(flat::ChainTableId(2)).at(flat::ChainTableVersion(2)).chains;
  std::swap(chains[0], chains[1]);
  mgmtd->setRoutingInfo(routing);
  tables.front().set_max_tolerated_failures(2);
  if constexpr (folly::kIsDebug) {
    EXPECT_EXIT((void)updateTables(tables), ::testing::KilledBySignal(SIGABRT), "");
  } else {
    auto before = client->getEffectiveConfig();
    ASSERT_OK(updateTables(tables));
    EXPECT_EQ(client->getEffectiveConfig(), before);
  }
  EXPECT_EQ((*client->getTableConfig("a"))->max_tolerated_failures, 1);
}

}  // namespace
}  // namespace hf3fs::kvcache
