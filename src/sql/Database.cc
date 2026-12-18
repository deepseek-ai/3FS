#include "Database.h"

#include "PostgreSQL.h"
#include "SQLite3.h"

namespace hf3fs::sql {

Result<std::shared_ptr<Database>> Database::open(const DatabaseConfig &config) {
  XLOGF(INFO, "Connecting to {} database: {}", config.type(), config.database());
  switch (config.type()) {
    case DatabaseType::PostgreSQL:
      return PostgreSQL::open(config);
    case DatabaseType::SQLite3:
      return SQLite3::open(config);
  }
}

}  // namespace hf3fs::sql
