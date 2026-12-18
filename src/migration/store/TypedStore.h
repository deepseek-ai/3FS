#pragma once

#include <limits>
#include <span>

#include "common/utils/ConfigBase.h"
#include "common/utils/EnumFormat.h"
#include "common/utils/StrongType.h"
#include "sql/Database.h"

namespace hf3fs::migration {

class TypedStoreConfig : public ConfigBase<TypedStoreConfig> {
  CONFIG_ITEM(table_name, "");
#ifndef HF3FS_TEST
  CONFIG_ITEM(create_if_missing, false);
  CONFIG_ITEM(temporary_table, false);
#else
  CONFIG_ITEM(create_if_missing, true);
  CONFIG_ITEM(temporary_table, true);
#endif
};

template <StrongTyped IdType, serde::SerializableToJson DataType>
class TypedStore {
 public:
  const std::string kDefaultOrder = "id";

 public:
  TypedStore(std::shared_ptr<sql::Database> &db, sql::Table<DataType> table)
      : db_(db),
        table_(std::move(table)) {}
  virtual ~TypedStore() = default;

  virtual Result<DataType> insert(const DataType &obj) {
    DataType dup(obj);
    RETURN_AND_LOG_ON_ERROR(table_.insert(dup));
    return dup;
  }

  virtual Result<Void> batchInsert(std::vector<DataType> &objs) {
    for (auto &obj : objs) {
      RETURN_AND_LOG_ON_ERROR(table_.insert(obj));
    }
    return Void{};
  }

  virtual Result<Void> remove(IdType id) { return table_.remove(id.toUnderType()); }

  virtual Result<std::vector<DataType>> query(const std::string &filter, const std::string &orderBy = "") {
    return table_.query(filter, orderBy.empty() ? this->kDefaultOrder : orderBy);
  }

 protected:
  std::shared_ptr<sql::Database> db_;
  sql::Table<DataType> table_;
};

}  // namespace hf3fs::migration
