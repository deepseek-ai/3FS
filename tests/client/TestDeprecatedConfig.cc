#include <gtest/gtest.h>

#include "client/kvcache/KvCacheClient.h"
#include "client/storage/StorageClient.h"
#include "meta/base/Config.h"

namespace hf3fs::test {
namespace {

void checkIgnored(config::IConfig &cfg, std::initializer_list<std::string_view> names) {
  auto before = cfg.toString();
  for (auto name : names) {
    SCOPED_TRACE(name);
    EXPECT_TRUE(cfg.isDeprecated(name));
    EXPECT_FALSE(cfg.find(name));
    for (auto value : {"'ignored'", "-1", "[{unknown = [1, 2]}]", "{nested = {unknown = false}}"}) {
      for (bool hotUpdate : {false, true}) {
        ASSERT_TRUE(cfg.update(toml::parse(fmt::format("{} = {}", name, value)), hotUpdate));
        EXPECT_EQ(cfg.toString(), before);
      }
    }
    EXPECT_FALSE(cfg.toToml().contains(name));
    ASSERT_TRUE(cfg.update(std::vector<config::KeyValue>{{fmt::format("{}.nested.key", name), "not TOML"}}, true));
    EXPECT_EQ(cfg.toString(), before);
  }
}

TEST(TestDeprecatedConfig, StorageClientBufferAllocator) {
  storage::client::StorageClient::Config cfg;
  checkIgnored(cfg, {"buffer_allocator"});
}

TEST(TestDeprecatedConfig, MetaGcLegacyQueues) {
  meta::server::GcConfig gc;
  checkIgnored(gc,
               {"workers",
                "gc_batch_threshold",
                "gc_batch_min_delay",
                "gc_batch_concurrent",
                "gc_batch_page_size",
                "gc_batch_use_capacity",
                "gc_directory_entry_concurrent",
                "txn_low_priority"});
}

TEST(TestDeprecatedConfig, KvCacheMigration) {
  kvcache::KvCacheClientConfig cfg;
  checkIgnored(cfg,
               {"parallel_read_migration_source",
                "background_migration",
                "enable_migration_on_read",
                "remove_migration_source_on_delete",
                "migration_thread_pool_size",
                "migration_buffer_count",
                "migration_buffer_size"});
  kvcache::KvTableConfig table;
  ASSERT_TRUE(table.update(toml::parse("name = 'test'\nchains_per_tree = 1\ncr_chain_table_id = 1"), false));
  checkIgnored(table,
               {"migration_source_table",
                "parallel_read_migration_source",
                "background_migration",
                "enable_migration_on_read",
                "remove_migration_source_on_delete"});
  ASSERT_TRUE(cfg.update(toml::parse(R"(
    [[table_configs]]
    name = 'test'
    chains_per_tree = 1
    cr_chain_table_id = 1
    migration_source_table = {arbitrary = [1, 2]}
    enable_migration_on_read = 'ignored'
  )"),
                         false));
  EXPECT_FALSE(cfg.table_configs()[0].toToml().contains("migration_source_table"));
}

}  // namespace
}  // namespace hf3fs::test
