#pragma once

#include <limits>
#include <span>

#include "TypedStore.h"
#include "common/utils/ConfigBase.h"
#include "common/utils/EnumFormat.h"
#include "fbs/migration/SerdeService.h"
#include "sql/Database.h"

namespace hf3fs::migration {

class FileStore : public TypedStore<FileSyncId, FileInSync> {
 public:
  const std::string kDefaultOrder = "data->>'jobId', data->'state'->>'status', id";

 public:
  using TypedStore::TypedStore;

  static Result<std::unique_ptr<FileStore>> open(std::shared_ptr<sql::Database> &db, const TypedStoreConfig &config) {
    CHECK_RESULT(table,
                 db->openTable<FileInSync>(config.table_name(), config.create_if_missing(), config.temporary_table()));
    return std::make_unique<FileStore>(db, std::move(table));
  }

  // get syncing files of a migration job.
  Result<std::vector<FileInSync>> find(const JobId &jobId,
                                       std::span<FileStatus> statuses,
                                       const UtcTime &maxUpdateTime = UtcTime{},
                                       const std::string &orderBy = "") {
    std::vector<std::string> exprs = {fmt::format("data->>'jobId' = {}", jobId.toUnderType())};

    if (!statuses.empty()) {
      exprs.push_back(fmt::format("data->'state'->>'status' IN ('{}')", fmt::join(statuses, "', '")));
    }

    if (maxUpdateTime != UtcTime{}) {
      exprs.push_back(fmt::format("data->'state'->>'updateTime' < '{}'", maxUpdateTime));
    }

    std::string filter = fmt::to_string(fmt::join(exprs, " AND "));
    return query(filter, orderBy);
  }

  Result<Void> updateState(FileInSync file) {
    file.state.updateTime = UtcClock::now();
    return table_.update<&FileInSync::state>(file);
  }
};

}  // namespace hf3fs::migration
