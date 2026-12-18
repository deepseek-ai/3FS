#pragma once

#include <pqxx/pqxx>

#include "Database.h"
#include "Table.h"
#include "folly/Conv.h"
#include "folly/String.h"

namespace hf3fs::sql {

class PostgresTable : public InnerTable {
 public:
  PostgresTable(std::string tableName, std::shared_ptr<pqxx::connection> conn)
      : tableName_(std::move(tableName)),
        conn_(std::move(conn)) {}

  // execute a SQL.
  template <typename... Args>
  Result<pqxx::result> exec(const std::string &sql, Args &&...args) {
    XLOGF(DBG3,
          "Executing SQL query: '{}', args: '{}'",
          sql,
          folly::toDelim<std::string>(", ", std::forward<Args>(args)...));
    try {
      pqxx::work tx{*conn_};
      auto result = tx.exec_params(sql, std::forward<Args>(args)...);
      tx.commit();
      return result;
    } catch (std::exception &e) {
      auto msg = fmt::format("postgres exec error: {}, sql: {}", e.what(), sql);
      return makeError(TransactionCode::kFailed, std::move(msg));
    }
  }

  Result<int64_t> insert(const std::string &data) final {
    auto sql = fmt::format("INSERT INTO {} (data) VALUES ($1::jsonb - 'id') RETURNING id;", tableName_);
    CHECK_RESULT(result, exec(sql, data));
    pqxx::result r = result;
    if (r.affected_rows() != 1 || r.size() != 1 || r.columns() != 1) {
      auto msg = fmt::format("postgres insert error: sql {}, affected_rows {}, rows {}, cols {}",
                             sql,
                             r.affected_rows(),
                             r.size(),
                             r.columns());
      return makeError(TransactionCode::kFailed, std::move(msg));
    }
    return r[0][0].as<int64_t>();
  }

  Result<Void> update(int64_t id, std::string_view key, const std::string &value) final {
    auto sql = fmt::format("UPDATE {} SET data = jsonb_set(data, '{{{}}}', $1::jsonb) WHERE id = $2;", tableName_, key);
    CHECK_RESULT(result, exec(sql, value, id));
    pqxx::result r = result;
    if (r.affected_rows() != 1) {
      auto msg = fmt::format("postgres update error: sql {}, affected_rows {}", sql, r.affected_rows());
      return makeError(TransactionCode::kFailed, std::move(msg));
    }
    return Void{};
  }

  Result<Void> remove(int64_t id) final {
    auto sql = fmt::format("DELETE FROM {} WHERE id = {};", tableName_, id);
    CHECK_RESULT(result, exec(sql));
    pqxx::result r = result;
    return Void{};
  }

  Result<std::vector<std::pair<int64_t, std::string>>> query(const std::string &filter,
                                                             const std::string &orderBy) final {
    auto sql = fmt::format("SELECT id, data FROM {} WHERE {} ORDER BY {};", tableName_, filter, orderBy);
    CHECK_RESULT(result, exec(sql));

    std::vector<std::pair<int64_t, std::string>> lines;
    lines.reserve(result.size());
    for (auto row : result) {
      lines.push_back(std::make_pair(row[0].as<int64_t>(), row[1].as<std::string>()));
    }
    return lines;
  }

 private:
  std::string tableName_;
  std::shared_ptr<pqxx::connection> conn_;
};

class PostgreSQL : public Database {
 public:
  PostgreSQL(const std::string &uri)
      : conn_(std::make_shared<pqxx::connection>(uri)) {}

  static Result<std::shared_ptr<PostgreSQL>> open(const DatabaseConfig &config) {
    auto uri = fmt::format("postgresql://{}:{}@{}:{}/{}",
                           config.username(),
                           folly::uriEscape<std::string>(config.password()),
                           config.addr().ipStr(),
                           config.addr().port,
                           config.database());

    try {
      return std::make_unique<PostgreSQL>(uri);
    } catch (std::exception &e) {
      auto msg = fmt::format("postgres connect error: {}, uri: {}", e.what(), uri);
      XLOGF(ERR, msg);
      return makeError(TransactionCode::kFailed, std::move(msg));
    }
  }

  Result<std::unique_ptr<InnerTable>> openInnerTable(const std::string &tableName,
                                                     bool create_if_missing,
                                                     bool temporary_table) final {
    auto sql = fmt::format("CREATE {} TABLE {} {}(id BIGSERIAL PRIMARY KEY, data JSONB);",
                           temporary_table ? "TEMPORARY" : "",
                           create_if_missing ? "IF NOT EXISTS" : "",
                           tableName);
    auto table = std::make_unique<PostgresTable>(tableName, conn_);
    RETURN_ON_ERROR(table->exec(sql));
    return table;
  }

 private:
  std::shared_ptr<pqxx::connection> conn_;
};

}  // namespace hf3fs::sql
