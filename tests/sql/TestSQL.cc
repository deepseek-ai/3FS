#include "Database.h"
#include "common/serde/Serde.h"
#include "common/utils/Nameof.hpp"
#include "sql/SQLite3.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::sql {

class TestSQL : public ::testing::TestWithParam<DatabaseType> {
 public:
  void SetUp() final {
    config.set_type(GetParam());
    config.set_path(tmpPath.path() / "sqlite3.db");
  }
  void TearDown() final {}

 protected:
  folly::test::TemporaryDirectory tmpPath;
  DatabaseConfig config;
};

TEST_P(TestSQL, Normal) {
  auto dbResult = Database::open(config);
  ASSERT_OK(dbResult);
  auto db = std::move(dbResult.value());

  struct Dummy {
    SERDE_STRUCT_FIELD(id, int64_t{});
    SERDE_STRUCT_FIELD(value, std::string{"demo"});
  };

  auto tableResult = db->openTable<Dummy>("test", true, true);
  ASSERT_OK(tableResult);
  auto table = std::move(tableResult.value());

  Dummy dummy{0, "hello"};
  ASSERT_OK(table.insert(dummy));
  ASSERT_EQ(dummy.id, 1);

  dummy.value = "world";
  ASSERT_OK(table.insert(dummy));
  ASSERT_EQ(dummy.id, 2);

  auto queryResult = table.query("true", "id");
  ASSERT_OK(queryResult);
  auto &rows = *queryResult;
  ASSERT_EQ(rows.size(), 2);
  ASSERT_EQ(rows[0].id, 1);
  ASSERT_EQ(rows[0].value, "hello");
  ASSERT_EQ(rows[1].id, 2);
  ASSERT_EQ(rows[1].value, "world");

  dummy.value = "SQL";
  ASSERT_OK(table.update<&Dummy::value>(dummy));
  {
    auto queryResult = table.query("id = 2");
    ASSERT_OK(queryResult);
    auto &rows = *queryResult;
    ASSERT_EQ(rows.size(), 1);
    ASSERT_EQ(rows[0].value, "SQL");
  }

  ASSERT_OK(table.remove(1));
  {
    auto queryResult = table.query("id = 1");
    ASSERT_OK(queryResult);
    ASSERT_TRUE(queryResult->empty());
  }
}

INSTANTIATE_TEST_SUITE_P(, TestSQL, ::testing::Values(DatabaseType::PostgreSQL, DatabaseType::SQLite3), [](auto &info) {
  return fmt::to_string(info.param);
});

}  // namespace hf3fs::sql
