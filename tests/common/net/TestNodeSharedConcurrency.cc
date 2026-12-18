#include <array>
#include <fcntl.h>
#include <folly/ScopeGuard.h>
#include <ios>
#include <signal.h>
#include <sys/sem.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <utility>

#include "common/net/NodeSharedConcurrency.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::net::test {
namespace {

class TestNodeSharedConcurrency : public ::testing::Test {
 protected:
  Path directory() const { return Path(temp_.path().string()); }
  Path journalPath() const { return directory() / "hf3fs_rdma_concurrency_v1"; }
  Result<std::shared_ptr<NodeSharedConcurrency>> open() { return NodeSharedConcurrency::open(directory()); }

  // Inspect the Linux resource to check clean removal and simulate an interrupted
  // initialization. The v1 rendezvous record starts with the format word and IPC key.
  key_t key() {
    FdWrapper record(::open(journalPath().c_str(), O_RDONLY | O_CLOEXEC));
    key_t key = IPC_PRIVATE;
    EXPECT_TRUE(record.valid()) << journalPath();
    if (record.valid()) {
      EXPECT_EQ(sizeof(key), pread(record, &key, sizeof(key), sizeof(uint32_t)));
    }
    return key;
  }

 private:
  folly::test::TemporaryDirectory temp_;
};

// A stopped child will always be killed and reaped if a parent assertion fails.
void killAndReap(pid_t pid) {
  int status;
  if (TEMP_FAILURE_RETRY(waitpid(pid, &status, WNOHANG)) == 0) {
    kill(pid, SIGKILL);
    TEMP_FAILURE_RETRY(waitpid(pid, &status, 0));
  }
}

bool admitted(NodeSharedConcurrency &backend, uint32_t limit) {
  auto result = backend.tryAcquire(limit);
  return result && *result;
}

TEST_F(TestNodeSharedConcurrency, CreatesWithSharedPermissionsDespiteUmask) {
  auto create = [&] {
    umask(0077);
    auto handle = open();
    ASSERT_OK(handle);
    auto ipcKey = key();
    ASSERT_NE(IPC_PRIVATE, ipcKey);
    int id = semget(ipcKey, 0, 0);
    ASSERT_GE(id, 0);
    semid_ds state{};
    union {
      semid_ds *buf;
    } arg{&state};
    ASSERT_EQ(0, semctl(id, 0, IPC_STAT, arg));
    EXPECT_EQ(0666, state.sem_perm.mode & 0777);
  };
  auto child = fork();
  ASSERT_GE(child, 0);
  if (child == 0) {
    create();
    _exit(HasFailure() ? 1 : 0);
  }
  int status;
  ASSERT_EQ(child, TEMP_FAILURE_RETRY(waitpid(child, &status, 0)));
  ASSERT_TRUE(WIFEXITED(status));
  ASSERT_EQ(0, WEXITSTATUS(status));

  struct stat info {};
  ASSERT_EQ(0, stat(journalPath().c_str(), &info));
  EXPECT_EQ(0666, info.st_mode & 0777);
}

TEST_F(TestNodeSharedConcurrency, ReopeningLegacyPermissionsPreservesHeldPermits) {
  auto handle = open();
  ASSERT_OK(handle);
  ASSERT_RESULT_EQ(true, (*handle)->tryAcquire(1));
  auto ipcKey = key();
  ASSERT_NE(IPC_PRIVATE, ipcKey);
  int id = semget(ipcKey, 0, 0);
  ASSERT_GE(id, 0);
  auto journal = journalPath();
  auto alias = directory() / "alias";
  ASSERT_EQ(0, link(journal.c_str(), alias.c_str()));
  semid_ds state{};
  union {
    semid_ds *buf;
  } arg{&state};
  // File and semaphore permissions can differ after a partial upgrade.
  for (auto [fileMode, semMode] :
       {std::pair<mode_t, mode_t>{0600, 0666}, {0666, 0660}, {0660, 0600}, {0640, 0640}, {0644, 0644}}) {
    SCOPED_TRACE(::testing::Message() << std::oct << fileMode << "/" << semMode);
    ASSERT_EQ(0, chmod(journal.c_str(), fileMode));
    ASSERT_EQ(0, semctl(id, 0, IPC_STAT, arg));
    state.sem_perm.mode = semMode;
    ASSERT_EQ(0, semctl(id, 0, IPC_SET, arg));
    auto reopened = open();
    ASSERT_OK(reopened);
    for (const auto &name : {journal, alias}) {
      struct stat info {};
      ASSERT_EQ(0, stat(name.c_str(), &info));
      EXPECT_EQ(geteuid() == 0 && fileMode != 0644 ? 0666 : fileMode, info.st_mode & 0777) << name;
    }
    ASSERT_EQ(id, semget(ipcKey, 0, 0));
    ASSERT_EQ(0, semctl(id, 0, IPC_STAT, arg));
    bool upgradeSem = geteuid() == 0 && (semMode == 0600 || semMode == 0660);
    EXPECT_EQ(upgradeSem ? 0666 : semMode, state.sem_perm.mode & 0777);
    ASSERT_RESULT_EQ(false, (*reopened)->tryAcquire(1));
  }
  ASSERT_OK((*handle)->release());
}

TEST_F(TestNodeSharedConcurrency, ReopensEmptyLegacyFile) {
  FdWrapper file(::open(journalPath().c_str(), O_CREAT | O_EXCL | O_RDWR, 0600));
  ASSERT_TRUE(file.valid());
  ASSERT_OK(open());
  struct stat info {};
  ASSERT_EQ(0, fstat(file, &info));
  EXPECT_EQ(geteuid() == 0 ? 0666 : 0600, info.st_mode & 0777);
}

TEST_F(TestNodeSharedConcurrency, CallerLimitAndProcessDeath) {
  auto parent = open();
  ASSERT_OK(parent);
  ASSERT_RESULT_EQ(true, (*parent)->tryAcquire(1));

  pid_t child = fork();
  ASSERT_GE(child, 0);
  if (child == 0) {
    auto handle = open();
    if (!handle || admitted(**handle, 1) || !admitted(**handle, 2)) {
      _exit(1);
    }
    raise(SIGSTOP);
    _exit(2);
  }
  auto cleanup = folly::makeGuard([&] { killAndReap(child); });
  int status;
  ASSERT_EQ(child, TEMP_FAILURE_RETRY(waitpid(child, &status, WUNTRACED)));
  ASSERT_TRUE(WIFSTOPPED(status));
  ASSERT_RESULT_EQ(false, (*parent)->tryAcquire(2));
  ASSERT_RESULT_EQ(true, (*parent)->tryAcquire(3));
  ASSERT_OK((*parent)->release());

  ASSERT_EQ(0, kill(child, SIGKILL));
  ASSERT_EQ(child, TEMP_FAILURE_RETRY(waitpid(child, &status, 0)));
  cleanup.dismiss();
  ASSERT_TRUE(WIFSIGNALED(status));
  ASSERT_RESULT_EQ(false, (*parent)->tryAcquire(1));
  ASSERT_RESULT_EQ(true, (*parent)->tryAcquire(2));
  ASSERT_OK((*parent)->release());
  ASSERT_OK((*parent)->release());
  ASSERT_ERROR((*parent)->release(), StatusCode::kInvalidArg);
}

TEST_F(TestNodeSharedConcurrency, SimultaneousProcessesRaceForLastSlot) {
  auto parent = open();
  ASSERT_OK(parent);
  ASSERT_RESULT_EQ(true, (*parent)->tryAcquire(2));

  std::array<pid_t, 2> children{};
  std::array<FdWrapper, 2> channels;
  SCOPE_EXIT {
    for (auto child : children) {
      if (child > 0) killAndReap(child);
    }
  };
  for (size_t i = 0; i < children.size(); ++i) {
    int pair[2];
    ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair));
    channels[i] = pair[0];
    FdWrapper childEnd(pair[1]);
    children[i] = fork();
    ASSERT_GE(children[i], 0);
    if (children[i] == 0) {
      auto participant = open();
      char message;
      if (!participant || send(childEnd, "r", 1, MSG_NOSIGNAL) != 1 || read(childEnd, &message, 1) != 1) _exit(1);
      auto acquired = (*participant)->tryAcquire(2);
      if (!acquired || send(childEnd, *acquired ? "1" : "0", 1, MSG_NOSIGNAL) != 1) _exit(2);
      // Keep the permit until the parent has collected both results.
      if (read(childEnd, &message, 1) != 1) _exit(3);
      if (*acquired && !(*participant)->release()) _exit(4);
      participant->reset();
      _exit(0);
    }
  }

  char message;
  for (auto &channel : channels) {
    ASSERT_EQ(1, read(channel, &message, 1));
    ASSERT_EQ('r', message);
  }
  for (auto &channel : channels) ASSERT_EQ(1, send(channel, "g", 1, MSG_NOSIGNAL));
  size_t admitted = 0;
  for (auto &channel : channels) {
    ASSERT_EQ(1, read(channel, &message, 1));
    admitted += message == '1';
  }
  ASSERT_EQ(1, admitted);
  ASSERT_RESULT_EQ(false, (*parent)->tryAcquire(2));
  for (auto &channel : channels) ASSERT_EQ(1, send(channel, "e", 1, MSG_NOSIGNAL));
  for (auto &pid : children) {
    int status;
    ASSERT_EQ(pid, TEMP_FAILURE_RETRY(waitpid(pid, &status, 0)));
    pid = 0;
    ASSERT_TRUE(WIFEXITED(status));
    ASSERT_EQ(0, WEXITSTATUS(status));
  }
  ASSERT_RESULT_EQ(true, (*parent)->tryAcquire(2));
}

TEST_F(TestNodeSharedConcurrency, CrashOfLastParticipantAndRollingAttach) {
  pid_t child = fork();
  ASSERT_GE(child, 0);
  if (child == 0) {
    auto first = open();
    if (!first || !admitted(**first, 1)) {
      _exit(1);
    }
    raise(SIGSTOP);
    _exit(2);
  }
  auto cleanup = folly::makeGuard([&] { killAndReap(child); });
  int status;
  ASSERT_EQ(child, TEMP_FAILURE_RETRY(waitpid(child, &status, WUNTRACED)));
  ASSERT_TRUE(WIFSTOPPED(status));
  key_t ipcKey = key();
  ASSERT_NE(IPC_PRIVATE, ipcKey);
  int id = semget(ipcKey, 0, 0);
  ASSERT_GE(id, 0);

  ASSERT_EQ(0, kill(child, SIGKILL));
  ASSERT_EQ(child, TEMP_FAILURE_RETRY(waitpid(child, &status, 0)));
  cleanup.dismiss();
  auto first = open();
  ASSERT_OK(first);
  ASSERT_EQ(id, semget(ipcKey, 0, 0));
  ASSERT_RESULT_EQ(true, (*first)->tryAcquire(1));
  auto second = open();
  ASSERT_OK(second);
  ASSERT_RESULT_EQ(false, (*second)->tryAcquire(1));
  first->reset();
  ASSERT_EQ(id, semget(ipcKey, 0, 0));
  ASSERT_RESULT_EQ(true, (*second)->tryAcquire(1));
  second->reset();
  ASSERT_EQ(-1, semget(ipcKey, 0, 0));
  ASSERT_EQ(ENOENT, errno);
}

TEST_F(TestNodeSharedConcurrency, ReopenPristineSetAfterInterruptedInitialization) {
  auto handle = open();
  ASSERT_OK(handle);
  key_t ipcKey = key();
  ASSERT_NE(IPC_PRIVATE, ipcKey);
  int id = semget(ipcKey, 0, 0);
  ASSERT_GE(id, 0);
  semid_ds kernelState{};
  union {
    semid_ds *buf;
  } arg{&kernelState};
  ASSERT_EQ(0, semctl(id, 0, IPC_STAT, arg));
  handle->reset();

  id = semget(ipcKey, kernelState.sem_nsems, IPC_CREAT | IPC_EXCL | 0660);
  ASSERT_GE(id, 0);
  SCOPE_EXIT { semctl(id, 0, IPC_RMID); };
  // An unrelated blank set of exactly the same shape must not be adopted
  // when the journal still identifies a different (removed) set.
  ASSERT_EQ(0, chmod(journalPath().c_str(), 0600));
  ASSERT_ERROR(open(), StatusCode::kInvalidConfig);
  ASSERT_EQ(0, semctl(id, 0, GETVAL));
  ASSERT_EQ(0, semctl(id, 0, IPC_STAT, arg));
  EXPECT_EQ(0660, kernelState.sem_perm.mode & 0777);
  struct stat info {};
  ASSERT_EQ(0, stat(journalPath().c_str(), &info));
  EXPECT_EQ(0600, info.st_mode & 0777);
  FdWrapper journal(::open(journalPath().c_str(), O_WRONLY | O_CLOEXEC));
  ASSERT_TRUE(journal.valid());
  int32_t creationIntent = -2;
  ASSERT_EQ(sizeof(creationIntent),
            pwrite(journal, &creationIntent, sizeof(creationIntent), sizeof(uint32_t) + sizeof(key_t)));
  auto recovered = open();
  ASSERT_OK(recovered);
  ASSERT_EQ(id, semget(ipcKey, 0, 0));
  ASSERT_RESULT_EQ(true, (*recovered)->tryAcquire(1));
  ASSERT_RESULT_EQ(false, (*recovered)->tryAcquire(1));
}

TEST_F(TestNodeSharedConcurrency, RejectsKeyCollisionAndMissingActiveSet) {
  auto handle = open();
  ASSERT_OK(handle);
  key_t ipcKey = key();
  ASSERT_NE(IPC_PRIVATE, ipcKey);
  int id = semget(ipcKey, 0, 0);
  ASSERT_GE(id, 0);
  ASSERT_EQ(0, semctl(id, 0, IPC_RMID));
  ASSERT_TRUE(open().hasError());
  ASSERT_TRUE((*handle)->tryAcquire(1).hasError());
  ASSERT_EQ(-1, semget(ipcKey, 0, 0));
  handle->reset();

  id = semget(ipcKey, 1, IPC_CREAT | IPC_EXCL | 0660);
  ASSERT_GE(id, 0);
  SCOPE_EXIT { semctl(id, 0, IPC_RMID); };
  ASSERT_ERROR(open(), StatusCode::kInvalidConfig);
  ASSERT_EQ(id, semget(ipcKey, 0, 0));
  ASSERT_EQ(0, semctl(id, 0, GETVAL));
}

TEST_F(TestNodeSharedConcurrency, ZeroAndMaximumLimit) {
  auto handle = open();
  ASSERT_OK(handle);
  ASSERT_RESULT_EQ(false, (*handle)->tryAcquire(0));
  for (int i = 0; i < 4096; ++i) {
    ASSERT_RESULT_EQ(true, (*handle)->tryAcquire(UINT32_MAX));
  }
  ASSERT_RESULT_EQ(false, (*handle)->tryAcquire(UINT32_MAX));
  ASSERT_OK((*handle)->release());
  ASSERT_RESULT_EQ(false, (*handle)->tryAcquire(4095));
  ASSERT_RESULT_EQ(true, (*handle)->tryAcquire(4096));
}

}  // namespace
}  // namespace hf3fs::net::test
