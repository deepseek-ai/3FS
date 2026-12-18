#pragma once

#include <limits>
#include <span>

#include "TypedStore.h"
#include "common/utils/ConfigBase.h"
#include "common/utils/EnumFormat.h"
#include "fbs/migration/SerdeService.h"
#include "sql/Database.h"

namespace hf3fs::migration {

class JobStore : public TypedStore<JobId, JobInfo> {
 public:
  const std::string kDefaultOrder = "data->'req'->>'priority' desc, id";

 public:
  using TypedStore::TypedStore;

  static Result<std::unique_ptr<JobStore>> open(std::shared_ptr<sql::Database> &db, const TypedStoreConfig &config) {
    CHECK_RESULT(table,
                 db->openTable<JobInfo>(config.table_name(), config.create_if_missing(), config.temporary_table()));
    return std::make_unique<JobStore>(db, std::move(table));
  }

  // get jobs with cmd and status filters.
  Result<std::vector<JobInfo>> find(std::span<Command> cmds,
                                    std::span<JobStatus> statuses,
                                    const std::string &orderBy = "") {
    std::vector<std::string> exprs;

    if (!cmds.empty()) {
      exprs.push_back(fmt::format("data->'req'->>'cmd' IN ('{}')", fmt::join(cmds, "', '")));
    }

    if (!statuses.empty()) {
      exprs.push_back(fmt::format("data->'state'->>'status' IN ('{}')", fmt::join(statuses, "', '")));
    }

    std::string filter = fmt::to_string(fmt::join(exprs, " AND "));
    return query(filter, orderBy);
  }

  // update job state.
  Result<Void> updateState(JobInfo info) {
    info.state.updateTime = UtcClock::now();
    return table_.update<&JobInfo::state>(info);
  }
};

}  // namespace hf3fs::migration
