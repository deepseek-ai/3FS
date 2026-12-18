#pragma once

#include <folly/executors/CPUThreadPoolExecutor.h>

#include "Task.h"
#include "client/meta/MetaClient.h"
#include "fbs/migration/SerdeService.h"
#include "migration/store/JobStore.h"

namespace hf3fs::migration {

class CleanupTask : public Task {
 public:
  using Task::Task;

  CoTryTask<Void> run() override;

 private:
  CoTryTask<Void> clean(FileInSync &fileInSync);

  CoTryTask<Void> clean(std::vector<FileInSync> &filesInSync);
};

}  // namespace hf3fs::migration
