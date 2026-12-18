#pragma once

#include <folly/executors/CPUThreadPoolExecutor.h>

#include "Task.h"
#include "client/meta/MetaClient.h"
#include "client/meta/RecursiveDirectoryIterator.h"
#include "fbs/migration/SerdeService.h"
#include "migration/store/JobStore.h"

namespace hf3fs::migration {

class CopyTask : public Task {
 public:
  using Task::Task;

  CoTryTask<Void> run() override;

 private:
  CoTryTask<Void> copy(FileInSync fileInSync);

  CoTryTask<Void> copy(std::vector<FileInSync> &filesInSync);
};

}  // namespace hf3fs::migration
