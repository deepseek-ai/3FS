#pragma once

#include "Database.h"
#include "Table.h"
#include "common/utils/Path.h"
#include "scn/scn.h"
#include "sqlite3/sqlite3.h"

namespace hf3fs::sql {

class SQLite3Statement {
 public:
  static Result<SQLite3Statement> prepare(sqlite3 *db, std::string_view sql) {
    sqlite3_stmt *stmt = nullptr;
    int rc = sqlite3_prepare_v2(db, sql.data(), -1, &stmt, nullptr);
    if (rc != SQLITE_OK) {
      auto msg = fmt::format("sqlite prepare error: {}", sqlite3_errmsg(db));
      return makeError(TransactionCode::kFailed, std::move(msg));
    }

    SQLite3Statement ret;
    ret.db_ = db;
    ret.stmt_.reset(stmt);
    return ret;
  }

  Result<Void> bind(int idx, int64_t id) {
    int rc = sqlite3_bind_int64(stmt_.get(), idx, id);
    if (rc != SQLITE_OK) {
      auto msg = fmt::format("sqlite bind int64 error: {}", sqlite3_errmsg(db_));
      return makeError(TransactionCode::kFailed, std::move(msg));
    }
    return Void{};
  }

  Result<Void> bind(int idx, std::string_view data) {
    int rc = sqlite3_bind_text(stmt_.get(), idx, data.data(), data.size(), SQLITE_STATIC);
    if (rc != SQLITE_OK) {
      auto msg = fmt::format("sqlite bind text error: {}", sqlite3_errmsg(db_));
      return makeError(TransactionCode::kFailed, std::move(msg));
    }
    return Void{};
  }

  Result<std::vector<std::pair<int64_t, std::string>>> exec() {
    std::vector<std::pair<int64_t, std::string>> rows;

    int rc = 0;
    while ((rc = sqlite3_step(stmt_.get())) == SQLITE_ROW) {
      auto id = sqlite3_column_int64(stmt_.get(), 0);
      std::string data = reinterpret_cast<const char *>(sqlite3_column_text(stmt_.get(), 1));
      rows.emplace_back(id, data);
    }
    if (rc != SQLITE_DONE) {
      auto msg = fmt::format("sqlite exec error: {}", sqlite3_errmsg(db_));
      return makeError(TransactionCode::kFailed, std::move(msg));
    }

    return rows;
  }

 private:
  struct Deleter {
    void operator()(sqlite3_stmt *stmt) { sqlite3_finalize(stmt); }
  };
  sqlite3 *db_ = nullptr;
  std::unique_ptr<sqlite3_stmt, Deleter> stmt_;
};

class SQLite3 : public Database, public std::enable_shared_from_this<SQLite3> {
 public:
  static Result<std::shared_ptr<SQLite3>> open(const DatabaseConfig &config) {
    sqlite3 *db = nullptr;
    int rc = sqlite3_open(config.path().c_str(), &db);
    if (rc != SQLITE_OK) {
      auto msg = fmt::format("sqlite open error: {}", sqlite3_errmsg(db));
      return makeError(TransactionCode::kFailed, std::move(msg));
    }
    auto ret = std::make_shared<SQLite3>();
    ret->db_.reset(db);
    return ret;
  }

  Result<std::unique_ptr<InnerTable>> openInnerTable(const std::string &tableName,
                                                     bool create_if_missing,
                                                     bool temporary_table) final;

  Result<SQLite3Statement> prepare(std::string_view sql) { return SQLite3Statement::prepare(db_.get(), sql); }

 private:
  struct Deleter {
    void operator()(sqlite3 *db) { sqlite3_close(db); }
  };
  std::unique_ptr<sqlite3, Deleter> db_;
};

class SQLite3Table : public InnerTable {
 public:
  SQLite3Table(const std::string &tableName, std::shared_ptr<SQLite3> sqlite3)
      : tableName_(tableName),
        sqlite3_(std::move(sqlite3)) {}

  Result<int64_t> insert(const std::string &data) final {
    auto sql = fmt::format("INSERT INTO {} (data) VALUES (json($1)) RETURNING id, data;", tableName_);
    CHECK_RESULT(stmt, sqlite3_->prepare(sql));
    RETURN_ON_ERROR(stmt.bind(1, data));
    CHECK_RESULT(rows, stmt.exec());
    if (rows.size() != 1) {
      auto msg = fmt::format("sqlite3 insert return valid: row {}", rows.size());
      return makeError(TransactionCode::kFailed, std::move(msg));
    }
    return rows.front().first;
  }

  Result<Void> update(int64_t id, std::string_view key, const std::string &value) final {
    auto sql = fmt::format("UPDATE {} SET data = json_set(data, '$.{}', json($1)) WHERE id = $2 RETURNING id, data;",
                           tableName_,
                           key);
    CHECK_RESULT(stmt, sqlite3_->prepare(sql));
    RETURN_ON_ERROR(stmt.bind(1, value));
    RETURN_ON_ERROR(stmt.bind(2, id));
    CHECK_RESULT(rows, stmt.exec());
    if (rows.size() != 1) {
      auto msg = fmt::format("sqlite3 update return valid: row {}", rows.size());
      return makeError(TransactionCode::kFailed, std::move(msg));
    }
    return Void{};
  }

  Result<Void> remove(int64_t id) final {
    auto sql = fmt::format("DELETE FROM {} WHERE id = $2;", tableName_);
    CHECK_RESULT(stmt, sqlite3_->prepare(sql));
    RETURN_ON_ERROR(stmt.bind(1, id));
    RETURN_ON_ERROR(stmt.exec());
    return Void{};
  }

  Result<std::vector<std::pair<int64_t, std::string>>> query(const std::string &filter,
                                                             const std::string &orderBy) final {
    auto sql = fmt::format("SELECT id, data FROM {} WHERE {} ORDER BY {};", tableName_, filter, orderBy);
    CHECK_RESULT(stmt, sqlite3_->prepare(sql));
    return stmt.exec();
  }

 private:
  std::string tableName_;
  std::shared_ptr<SQLite3> sqlite3_;
};

inline Result<std::unique_ptr<InnerTable>> SQLite3::openInnerTable(const std::string &tableName,
                                                                   bool create_if_missing,
                                                                   bool temporary_table) {
  auto sql = fmt::format("CREATE {} TABLE {} {} (id INTEGER PRIMARY KEY AUTOINCREMENT, data JSON);",
                         temporary_table ? "TEMPORARY" : "",
                         create_if_missing ? "IF NOT EXISTS" : "",
                         tableName);
  CHECK_RESULT(stmt, prepare(sql));
  RETURN_ON_ERROR(stmt.exec());
  return std::make_unique<SQLite3Table>(tableName, shared_from_this());
}

}  // namespace hf3fs::sql
