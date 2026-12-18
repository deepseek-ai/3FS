#include "migration/store/JobStore.h"
#include "sql/Database.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::migration {

class TestJobStore : public ::testing::TestWithParam<sql::DatabaseType> {
 public:
  void SetUp() final {
    dbConfig.set_type(GetParam());
    dbConfig.set_path(tmpPath.path() / "sqlite3.db");
    auto openRes = sql::Database::open(dbConfig);
    ASSERT_OK(openRes);
    db = openRes.value();
    storeConfig.set_table_name("jobs");
  }
  void TearDown() final {}

 protected:
  folly::test::TemporaryDirectory tmpPath;
  TypedStoreConfig storeConfig;
  sql::DatabaseConfig dbConfig;
  std::shared_ptr<sql::Database> db;
};

TEST_P(TestJobStore, Normal) {
  auto result = JobStore::open(db, storeConfig);
  ASSERT_OK(result);
  auto store = std::move(*result);

  // 1. query all jobs.
  {
    auto jobs = store->query("true");
    ASSERT_OK(jobs);
    ASSERT_TRUE(jobs->empty());
  }

  // 2. add new job.
  {
    JobReq req;
    req.cmd = Command::Start;
    req.path = "/path/to/migrate";
    auto result = store->insert(JobInfo{.req = req});
    ASSERT_OK(result);
    auto job = result.value();
    ASSERT_EQ(job.id, 1);
    ASSERT_EQ(job.state.status, JobStatus::New);
  }

  // 3. query this job.
  {
    JobStatus statuses[] = {JobStatus::Pending};
    auto jobs = store->find({}, statuses);
    ASSERT_OK(jobs);
    ASSERT_TRUE(jobs->empty());
  }

  // 4. find and update.
  {
    JobStatus statuses[] = {JobStatus::New};
    auto jobs = store->find({}, statuses);
    ASSERT_OK(jobs);
    ASSERT_EQ(jobs->size(), 1);
  }
  {
    Command cmds[] = {Command::Start};
    JobStatus statuses[] = {JobStatus::New};
    auto jobs = store->find(cmds, statuses);
    ASSERT_OK(jobs);
    ASSERT_EQ(jobs->size(), 1);
    auto &job = jobs->front();
    job.state.status = JobStatus::Pending;
    store->updateState(job);
  }
  {
    JobStatus statuses[] = {JobStatus::Pending};
    auto jobs = store->find({}, statuses);
    ASSERT_OK(jobs);
    ASSERT_EQ(jobs->size(), 1);
  }

  // 5. remove job.
  ASSERT_OK(store->remove(JobId{1}));
  {
    auto jobs = store->query("true");
    ASSERT_OK(jobs);
    ASSERT_TRUE(jobs->empty());
  }
}

INSTANTIATE_TEST_SUITE_P(,
                         TestJobStore,
                         ::testing::Values(sql::DatabaseType::PostgreSQL, sql::DatabaseType::SQLite3),
                         [](auto &info) { return fmt::to_string(info.param); });

}  // namespace hf3fs::migration
