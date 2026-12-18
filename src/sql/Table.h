#pragma once

#include "common/serde/Serde.h"
#include "common/utils/Result.h"

namespace hf3fs::sql {

class InnerTable {
 public:
  virtual ~InnerTable() = default;

  // insert a new row(id, data).
  virtual Result<int64_t> insert(const std::string &data) = 0;

  // update data[key] = value.
  virtual Result<Void> update(int64_t id, std::string_view key, const std::string &value) = 0;

  // remove a row by id.
  virtual Result<Void> remove(int64_t id) = 0;

  // query with filter.
  virtual Result<std::vector<std::pair<int64_t, std::string>>> query(const std::string &filter,
                                                                     const std::string &orderBy) = 0;
};

template <serde::SerializableToJson T>
class Table {
 public:
  Table(std::unique_ptr<InnerTable> inner)
      : inner_(std::move(inner)) {}

  Result<Void> insert(T &obj) {
    CHECK_RESULT(id, inner_->insert(serde::toJsonString(obj)));
    obj.id = decltype(obj.id){id};
    return Void{};
  }

  template <auto FIELD>
  Result<Void> update(const T &obj) {
    return inner_->update(obj.id, nameof::nameof_member<FIELD>(), serde::toJsonString(obj.*FIELD));
  }

  Result<Void> remove(int64_t id) { return inner_->remove(id); }

  Result<std::vector<T>> query(const std::string &filter = "true", const std::string &orderBy = "id") {
    CHECK_RESULT(rows, inner_->query(filter, orderBy));
    XLOGF(DBG5, "Processed query with filter '{}', order by '{}', got {} rows", filter, orderBy, rows.size());

    std::vector<T> objs;
    objs.reserve(rows.size());
    for (auto &row : rows) {
      T obj;
      auto result = serde::fromJsonString(obj, row.second);
      if (result.hasError()) {
        auto msg = fmt::format("sql parse json failed: {}", row.second);
        return makeError(TransactionCode::kFailed, std::move(msg));
      }
      obj.id = decltype(obj.id){row.first};
      objs.push_back(std::move(obj));
    }
    return objs;
  }

 private:
  std::unique_ptr<InnerTable> inner_;
};

}  // namespace hf3fs::sql
