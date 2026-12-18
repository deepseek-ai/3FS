#include <gtest/gtest.h>

#include "fuse/FuseClients.h"

namespace hf3fs::test {
namespace {

meta::DirEntry dirEntry(std::string name, uint64_t id) {
  return meta::DirEntry(meta::InodeId(1), std::move(name), {meta::InodeId(id), meta::InodeType::File});
}

TEST(TestFuseReaddirState, ReplayKeepsOldBindingButDoesNotRenewItsTimeout) {
  fuse::ReaddirState state;
  auto start = SteadyTime{};
  state.appendPage({dirEntry("old-name", 100)}, start);
  EXPECT_DOUBLE_EQ(state.remainingEntryTimeout(0, 5, start + 2_s), 3);

  // Continuing a long-lived handle may append fresh pages, but replaying its
  // materialized prefix must not make the old name/id pair current again.
  state.appendPage({dirEntry("new-page", 101)}, start + 300_s);
  EXPECT_DOUBLE_EQ(state.remainingEntryTimeout(0, 5, start + 301_s), 0);
  EXPECT_DOUBLE_EQ(state.remainingEntryTimeout(1, 5, start + 301_s), 4);
  EXPECT_EQ(state.entries[0].name, "old-name");
  EXPECT_EQ(state.entries[0].id, meta::InodeId(100));
}

TEST(TestFuseReaddirState, SlowListAndAttributeFetchConsumeNamespaceLifetime) {
  fuse::ReaddirState state;
  auto issuedAt = SteadyTime{};
  state.appendPage({dirEntry("file", 100)}, issuedAt);
  EXPECT_DOUBLE_EQ(state.remainingEntryTimeout(0, 5, issuedAt + 4_s), 1);

  fuse_entry_param reply{};
  reply.ino = reply.attr.st_ino = 100;
  reply.attr.st_mode = S_IFREG | 0644;
  reply.attr.st_size = 8192;
  reply.attr_timeout = 30;
  // The name was fresh before batchStat/entry registration, but expired while they
  // suspended. No inode may be installed even with an entry timeout of zero.
  state.applyEntryTimeout(0, 5, issuedAt + 5_s, reply);
  EXPECT_EQ(reply.ino, 0u);
  EXPECT_DOUBLE_EQ(reply.entry_timeout, 0);
  EXPECT_DOUBLE_EQ(reply.attr_timeout, 0);
  EXPECT_EQ(reply.attr.st_ino, 100u);
  EXPECT_EQ(reply.attr.st_mode, S_IFREG | 0644);
}

TEST(TestFuseReaddirState, FreshRepliesPreserveAttributeCacheAndUseRemainingNameLifetime) {
  fuse::ReaddirState state;
  auto start = SteadyTime{};
  state.appendPage({dirEntry("file", 100)}, start);
  fuse_entry_param reply{};
  reply.ino = reply.attr.st_ino = 100;
  reply.attr_timeout = 30;
  state.applyEntryTimeout(0, 5, start + 1500_ms, reply);
  EXPECT_EQ(reply.ino, 100u);
  EXPECT_DOUBLE_EQ(reply.entry_timeout, 3.5);
  EXPECT_DOUBLE_EQ(reply.attr_timeout, 30);
}

TEST(TestFuseReaddirState, PageBoundariesAndEmptyRepliesDoNotRefreshEarlierNames) {
  fuse::ReaddirState state;
  auto start = SteadyTime{};
  state.appendPage({dirEntry("a", 100), dirEntry("b", 101)}, start);
  state.appendPage({dirEntry("c", 102)}, start + 4_s);
  state.appendPage({}, start + 300_s);
  EXPECT_DOUBLE_EQ(state.remainingEntryTimeout(0, 5, start + 5_s), 0);
  EXPECT_DOUBLE_EQ(state.remainingEntryTimeout(1, 5, start + 5_s), 0);
  EXPECT_DOUBLE_EQ(state.remainingEntryTimeout(2, 5, start + 5_s), 4);
  EXPECT_DOUBLE_EQ(state.remainingEntryTimeout(2, 30, start + 5_s), 29);
}

TEST(TestFuseReaddirState, EagerRetryDropsPageTimesAndPreservesOnlySyntheticRootEntry) {
  fuse::ReaddirState state;
  state.incremental = false;
  auto rootEntry = dirEntry("3fs-virt", 100);
  rootEntry.id = meta::InodeId::virt();
  state.entries.push_back(rootEntry);
  auto start = SteadyTime{};
  state.appendPage({dirEntry("discarded", 101)}, start);
  state.nextCursor = "discarded";
  state.exhausted = true;
  state.reset(1);
  ASSERT_EQ(state.entries.size(), 1u);
  EXPECT_EQ(state.entries[0].id, meta::InodeId::virt());
  EXPECT_TRUE(state.nextCursor.empty());
  EXPECT_FALSE(state.exhausted);
  EXPECT_FALSE(state.incremental);

  state.appendPage({dirEntry("retry", 102)}, start + 10_s);
  EXPECT_DOUBLE_EQ(state.remainingEntryTimeout(1, 5, start + 11_s), 4);
  fuse_entry_param rootReply{};
  rootReply.ino = 100;
  rootReply.attr_timeout = 30;
  state.applyEntryTimeout(0, 5, start + 300_s, rootReply);
  EXPECT_EQ(rootReply.ino, 100u);
  EXPECT_DOUBLE_EQ(rootReply.attr_timeout, 30);
  EXPECT_DOUBLE_EQ(rootReply.entry_timeout, 0);
}

TEST(TestFuseReaddirState, DisabledOrUntrackedNamespaceCacheProducesNameOnlyReplies) {
  fuse::ReaddirState state;
  auto start = SteadyTime{};
  state.entries.push_back(dirEntry("untracked", 100));
  EXPECT_DOUBLE_EQ(state.remainingEntryTimeout(0, 5, start), 0);
  state.reset(0);
  state.appendPage({dirEntry("file", 101)}, start);
  fuse_entry_param reply{};
  reply.ino = reply.attr.st_ino = 101;
  state.applyEntryTimeout(0, 0, start, reply);
  EXPECT_EQ(reply.ino, 0u);
  EXPECT_EQ(reply.attr.st_ino, 101u);
}

}  // namespace
}  // namespace hf3fs::test
