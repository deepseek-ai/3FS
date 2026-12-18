#pragma once

#include "Table.h"
#include "common/serde/Serde.h"
#include "common/utils/Address.h"
#include "common/utils/ConfigBase.h"
#include "common/utils/EnumFormat.h"
#include "common/utils/Result.h"

namespace hf3fs::sql {

enum class DatabaseType {
  PostgreSQL,
  SQLite3,
};

class DatabaseConfig : public ConfigBase<DatabaseConfig> {
  CONFIG_ITEM(type, DatabaseType::SQLite3);

  // for PostgreSQL.
#ifndef HF3FS_TEST
  CONFIG_ITEM(addr, net::Address{});
  CONFIG_ITEM(username, "postgres");
  CONFIG_ITEM(password, "PASSWORD");
  CONFIG_ITEM(database, "hf3fs_test");
#else
  CONFIG_ITEM(addr, net::Address::fromString("127.0.0.1:30432"));
  CONFIG_ITEM(username, "postgres");
  CONFIG_ITEM(password, "PASSWORD");
  CONFIG_ITEM(database, "hf3fs_test");
#endif

  // for SQLite3.
  CONFIG_ITEM(path, Path{"sqlite3.db"});
};

class Database {
 public:
  virtual ~Database() = default;

  static Result<std::shared_ptr<Database>> open(const DatabaseConfig &config);

  template <serde::SerializableToJson T>
  Result<Table<T>> openTable(const std::string &tableName,
                             bool create_if_missing = false,
                             bool temporary_table = false) {
    CHECK_RESULT(inner, openInnerTable(tableName, create_if_missing, temporary_table));
    XLOGF(INFO, "Connected and opened table: {}", tableName);
    return Table<T>(std::move(inner));
  }

 protected:
  virtual Result<std::unique_ptr<InnerTable>> openInnerTable(const std::string &tableName,
                                                             bool create_if_missing,
                                                             bool temporary_table) = 0;
};

}  // namespace hf3fs::sql
