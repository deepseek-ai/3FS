#include <folly/experimental/coro/BlockingWait.h>
#include <gtest/gtest.h>
#include <map>
#include <mutex>

#include "client/meta/MetaClientImpl.h"
#include "fbs/meta/MockService.h"
#include "tests/FakeMgmtdClient.h"
#include "tests/GtestHelpers.h"
#include "tests/meta/MonitorSamples.h"

namespace hf3fs::meta::client {
namespace {

using server::CollectedSamples;
std::map<String, int64_t> copyAnswers(const CollectedSamples &samples) {
  return samples.byTag("meta_client.stat_version_cache");
}

// A Meta stand-in implementing conditional stat over versioned inodes: a copy
// is current exactly when its version equals the inode's.
struct ServerState {
  std::mutex mutex;
  std::map<InodeId, std::pair<Inode, uint64_t>> inodes;
  std::map<std::pair<InodeId, std::string>, std::pair<InodeId, uint64_t>> entries;
  std::vector<StatReq> stats;
  std::vector<BatchStatReq> batches;
  bool bogusNotModified = false;
  bool unlabeled = false;  // an older Meta, or one not validating copies
  uint64_t next = 100;

  void put(const Inode &inode) { inodes[inode.id] = {inode, ++next}; }
};

struct Service : meta::MockMetaService {
  explicit Service(ServerState &state)
      : state(state) {}

  CoTryTask<StatRsp> stat(serde::CallContext &, const StatReq &req) override {
    std::lock_guard lock(state.mutex);
    state.stats.push_back(req);
    StatRsp rsp;
    InodeId id = req.path.parent;
    if (req.path.path) {
      auto entry = state.entries.find({req.path.parent, req.path.path->native()});
      if (entry == state.entries.end()) co_return makeError(MetaCode::kNotFound);
      id = entry->second.first;
      rsp.entryVersion = entry->second.second;
    }
    auto inode = state.inodes.find(id);
    if (inode == state.inodes.end()) co_return makeError(MetaCode::kNotFound);
    rsp.version = inode->second.second;
    // Meta never labels a symlink-following stat.
    if (state.unlabeled || req.flags.followLastSymlink()) {
      rsp.stat = inode->second.first;
      rsp.version = rsp.entryVersion = 0;
      co_return rsp;
    }
    const bool current = req.cachedVersion == rsp.version && req.cachedEntryVersion == rsp.entryVersion &&
                         (!req.path.path || req.cachedInodeId == id);
    if (state.bogusNotModified || current) {
      rsp.stat.id = InodeId::unchanged();
    } else {
      rsp.stat = inode->second.first;
    }
    co_return rsp;
  }

  // Creates "f" as inode 10, labeled like a committed batch.
  CoTryTask<CreateRsp> create(serde::CallContext &, const CreateReq &) override {
    std::lock_guard lock(state.mutex);
    const auto &[inode, version] = state.inodes.at(InodeId(10));
    CreateRsp rsp(inode, false);
    rsp.version = version;
    rsp.entryVersion = state.entries.at({InodeId::root(), "f"}).second;
    co_return rsp;
  }

  // Applies a permission change to an inode by id, labeled like a committed
  // batch unless `unlabeled`.
  CoTryTask<SetAttrRsp> setAttr(serde::CallContext &, const SetAttrReq &req) override {
    std::lock_guard lock(state.mutex);
    auto inode = state.inodes.at(req.path.parent).first;
    inode.acl.perm = *req.perm;
    state.put(inode);
    SetAttrRsp rsp(inode);
    if (!state.unlabeled) rsp.version = state.inodes.at(inode.id).second;
    co_return rsp;
  }

  CoTryTask<BatchStatRsp> batchStat(serde::CallContext &, const BatchStatReq &req) override {
    std::lock_guard lock(state.mutex);
    state.batches.push_back(req);
    BatchStatRsp rsp;
    const bool conditional = req.cachedVersions.size() == req.inodeIds.size();
    for (size_t i = 0; i < req.inodeIds.size(); ++i) {
      auto inode = state.inodes.find(req.inodeIds[i]);
      const bool found = inode != state.inodes.end();
      const bool same = found && conditional && req.cachedVersions[i] == inode->second.second;
      rsp.inodes.push_back(found && !same ? std::optional<Inode>(inode->second.first) : std::nullopt);
      rsp.versions.push_back(found ? inode->second.second : 0);
    }
    co_return rsp;
  }

  ServerState &state;
};

class TestConditionalStatClient : public ::testing::Test {
 protected:
  void SetUp() override {
    config_.retry_default().set_retry_init_wait(1_ms);
    config_.retry_default().set_retry_max_wait(1_ms);
    config_.set_coalesce_stat(false);
    mgmtd_ = tests::FakeMgmtdClient::create({}, 3, 0);
    for (const auto &[id, node] : mgmtd_->getRoutingInfo()->raw()->nodes) {
      for (auto address : node.extractAddresses("MetaSerde"))
        contexts_.emplace(address, serde::ClientMockContext::create(std::make_unique<Service>(state_)));
    }
  }
  // The copy budget is read once, when the client is created.
  void createClient(Size copies = 0_B) {
    config_.set_stat_version_cache_size(copies);
    client_ = std::make_unique<MetaClientImpl>(ClientId::random(),
                                               config_,
                                               std::make_unique<MetaClientImpl::StubFactory>(contexts_),
                                               mgmtd_,
                                               nullptr,
                                               false);
  }

  static Inode file(uint64_t id, uint32_t perm) {
    return Inode{InodeId(id), {File(), Acl(flat::Uid(0), flat::Gid(0), Permission(perm))}};
  }
  StatReq lastStat() {
    std::lock_guard lock(state_.mutex);
    return state_.stats.back();
  }

  MetaClientImpl::Config config_;
  ServerState state_;
  std::shared_ptr<tests::FakeMgmtdClient> mgmtd_;
  robin_hood::unordered_map<net::Address, serde::ClientMockContext> contexts_;
  std::unique_ptr<MetaClientImpl> client_;
  const flat::UserInfo user_{flat::Uid(0), flat::Gid(0), String()};
};

TEST_F(TestConditionalStatClient, DisabledSendsNoVersions) {
  state_.put(file(10, 0644));
  // A zero size, or the switch turned off, even after copies were kept.
  for (bool zeroSize : {true, false}) {
    createClient(zeroSize ? 0_B : 1_MB);
    if (!zeroSize) ASSERT_OK(folly::coro::blockingWait(client_->stat(user_, InodeId(10), std::nullopt, false)));
    config_.set_stat_version_cache_enable(false);
    CollectedSamples{};
    for (int i = 0; i < 2; ++i) {
      auto stat = folly::coro::blockingWait(client_->stat(user_, InodeId(10), std::nullopt, false));
      ASSERT_OK(stat);
      EXPECT_EQ(stat->acl.perm, Permission(0644));
      EXPECT_EQ(lastStat().cachedVersion, 0);
    }
    EXPECT_TRUE(copyAnswers(CollectedSamples{}).empty());
    config_.set_stat_version_cache_enable(true);
  }
}

TEST_F(TestConditionalStatClient, GetattrAndLookupReuseCurrentCopies) {
  createClient(1_MB);
  const auto original = file(10, 0644);
  state_.put(original);
  state_.entries[{InodeId::root(), "f"}] = {InodeId(10), 7};
  CollectedSamples{};

  auto first = folly::coro::blockingWait(client_->stat(user_, InodeId(10), std::nullopt, false));
  ASSERT_OK(first);
  EXPECT_EQ(lastStat().cachedVersion, 0);
  auto second = folly::coro::blockingWait(client_->stat(user_, InodeId(10), std::nullopt, false));
  ASSERT_OK(second);
  EXPECT_EQ(lastStat().cachedVersion, state_.inodes[InodeId(10)].second);
  EXPECT_EQ(*second, original);

  // The server's change replaces the copy.
  state_.put(file(10, 0600));
  auto changed = folly::coro::blockingWait(client_->stat(user_, InodeId(10), std::nullopt, false));
  ASSERT_OK(changed);
  EXPECT_EQ(changed->acl.perm, Permission(0600));
  auto again = folly::coro::blockingWait(client_->stat(user_, InodeId(10), std::nullopt, false));
  ASSERT_OK(again);
  EXPECT_EQ(again->acl.perm, Permission(0600));
  EXPECT_EQ(lastStat().cachedVersion, state_.inodes[InodeId(10)].second);

  // Lookups learn the entry first, then send both versions.
  auto byName = folly::coro::blockingWait(client_->stat(user_, InodeId::root(), Path("f"), false));
  ASSERT_OK(byName);
  EXPECT_EQ(lastStat().cachedEntryVersion, 0);
  auto byNameAgain = folly::coro::blockingWait(client_->stat(user_, InodeId::root(), Path("f"), false));
  ASSERT_OK(byNameAgain);
  const auto request = lastStat();
  EXPECT_EQ(request.cachedEntryVersion, 7);
  EXPECT_EQ(request.cachedInodeId, InodeId(10));
  EXPECT_EQ(request.cachedVersion, state_.inodes[InodeId(10)].second);
  EXPECT_EQ(byNameAgain->acl.perm, Permission(0600));

  // getattr: none, hit, stale, hit; lookup: none (no entry yet), hit.
  EXPECT_EQ(copyAnswers(CollectedSamples{}), (std::map<String, int64_t>{{"hit", 3}, {"none", 2}, {"stale", 1}}));

  // Paths and symlink-following stats never carry versions, and are not counted.
  (void)folly::coro::blockingWait(client_->stat(user_, InodeId(10), std::nullopt, true));
  EXPECT_EQ(lastStat().cachedVersion, 0);
  (void)folly::coro::blockingWait(client_->stat(user_, InodeId::root(), Path("f"), true));
  EXPECT_EQ(lastStat().cachedVersion, 0);
  (void)folly::coro::blockingWait(client_->stat(user_, InodeId::root(), Path("d/f"), false));
  EXPECT_EQ(lastStat().cachedVersion, 0);
  EXPECT_TRUE(copyAnswers(CollectedSamples{}).empty());
  // Their unlabeled replies leave the getattr copy in place.
  ASSERT_OK(folly::coro::blockingWait(client_->stat(user_, InodeId(10), std::nullopt, false)));
  EXPECT_EQ(lastStat().cachedVersion, state_.inodes[InodeId(10)].second);

  // An unlabeled full reply supersedes the copy, which is not sent again.
  state_.unlabeled = true;
  ASSERT_OK(folly::coro::blockingWait(client_->stat(user_, InodeId(10), std::nullopt, false)));
  EXPECT_NE(lastStat().cachedVersion, 0);
  ASSERT_OK(folly::coro::blockingWait(client_->stat(user_, InodeId(10), std::nullopt, false)));
  EXPECT_EQ(lastStat().cachedVersion, 0);
}

TEST_F(TestConditionalStatClient, CurrentLookupCopiesKeepTheirHitsThroughAScan) {
  // One small shard: the S3-FIFO small queue holds a handful of copies.
  config_.set_stat_version_cache_shards(1);
  config_.stat_version_cache_eviction().set_policy(ValueCache::Eviction::S3FIFO);
  createClient(16_KB);
  state_.put(file(10, 0644));
  state_.entries[{InodeId::root(), "f"}] = {InodeId(10), 7};
  // Learn the copies, then hit both twice with "not modified" replies.
  for (int i = 0; i < 3; ++i)
    ASSERT_OK(folly::coro::blockingWait(client_->stat(user_, InodeId::root(), Path("f"), false)));
  EXPECT_EQ(lastStat().cachedEntryVersion, 7);

  // Getattr copies of inodes never read again stream through the cache.
  for (uint64_t id = 1000; id < 1400; ++id) {
    state_.put(file(id, 0644));
    ASSERT_OK(folly::coro::blockingWait(client_->stat(user_, InodeId(id), std::nullopt, false)));
  }
  ASSERT_OK(folly::coro::blockingWait(client_->stat(user_, InodeId::root(), Path("f"), false)));
  EXPECT_EQ(lastStat().cachedEntryVersion, 7);
  EXPECT_EQ(lastStat().cachedVersion, state_.inodes[InodeId(10)].second);
}

TEST_F(TestConditionalStatClient, WriteRepliesAreCopies) {
  createClient(1_MB);
  state_.put(file(10, 0644));
  state_.entries[{InodeId::root(), "f"}] = {InodeId(10), 7};
  ASSERT_OK(folly::coro::blockingWait(
      client_->create(user_, InodeId::root(), Path("f"), std::nullopt, Permission(0644), O_RDONLY)));
  ASSERT_OK(folly::coro::blockingWait(client_->stat(user_, InodeId(10), std::nullopt, false)));
  EXPECT_EQ(lastStat().cachedVersion, state_.inodes[InodeId(10)].second);
  ASSERT_OK(folly::coro::blockingWait(client_->stat(user_, InodeId::root(), Path("f"), false)));
  EXPECT_EQ(lastStat().cachedEntryVersion, 7);
  EXPECT_EQ(lastStat().cachedInodeId, InodeId(10));

  // A labeled setattr reply replaces the copy; an unlabeled one keeps it.
  const auto setPerm = [&](uint32_t perm) {
    return folly::coro::blockingWait(
        client_->setPermission(user_, InodeId(10), std::nullopt, false, std::nullopt, std::nullopt, Permission(perm)));
  };
  ASSERT_OK(setPerm(0600));
  const auto labeled = state_.inodes[InodeId(10)].second;
  ASSERT_OK(folly::coro::blockingWait(client_->stat(user_, InodeId(10), std::nullopt, false)));
  EXPECT_EQ(lastStat().cachedVersion, labeled);
  state_.unlabeled = true;
  ASSERT_OK(setPerm(0644));
  state_.unlabeled = false;
  ASSERT_OK(folly::coro::blockingWait(client_->stat(user_, InodeId(10), std::nullopt, false)));
  EXPECT_EQ(lastStat().cachedVersion, labeled);
}

TEST_F(TestConditionalStatClient, MissingInodeDropsTheCopy) {
  createClient(1_MB);
  state_.put(file(10, 0644));
  state_.entries[{InodeId::root(), "f"}] = {InodeId(10), 7};
  ASSERT_OK(folly::coro::blockingWait(client_->stat(user_, InodeId(10), std::nullopt, false)));
  ASSERT_OK(folly::coro::blockingWait(client_->stat(user_, InodeId::root(), Path("f"), false)));
  state_.inodes.erase(InodeId(10));
  state_.entries.clear();
  ASSERT_ERROR(folly::coro::blockingWait(client_->stat(user_, InodeId(10), std::nullopt, false)), MetaCode::kNotFound);
  ASSERT_ERROR(folly::coro::blockingWait(client_->stat(user_, InodeId::root(), Path("f"), false)), MetaCode::kNotFound);
  // Recreated: nothing stale is sent for either the inode or the name.
  state_.put(file(10, 0644));
  state_.entries[{InodeId::root(), "f"}] = {InodeId(10), 8};
  ASSERT_OK(folly::coro::blockingWait(client_->stat(user_, InodeId(10), std::nullopt, false)));
  EXPECT_EQ(lastStat().cachedVersion, 0);
  ASSERT_OK(folly::coro::blockingWait(client_->stat(user_, InodeId::root(), Path("f"), false)));
  EXPECT_EQ(lastStat().cachedEntryVersion, 0);
}

TEST_F(TestConditionalStatClient, MismatchedNotModifiedIsRejected) {
  createClient(1_MB);
  state_.put(file(10, 0644));
  state_.entries[{InodeId::root(), "f"}] = {InodeId(10), 7};
  state_.bogusNotModified = true;
  // No copy was sent.
  ASSERT_ERROR(folly::coro::blockingWait(client_->stat(user_, InodeId(10), std::nullopt, false)),
               StatusCode::kDataCorruption);
  // Both copies were sent, but the entry version is not echoed.
  state_.bogusNotModified = false;
  ASSERT_OK(folly::coro::blockingWait(client_->stat(user_, InodeId::root(), Path("f"), false)));
  ASSERT_OK(folly::coro::blockingWait(client_->stat(user_, InodeId::root(), Path("f"), false)));
  EXPECT_EQ(lastStat().cachedEntryVersion, 7);
  state_.entries[{InodeId::root(), "f"}].second = 8;
  state_.bogusNotModified = true;
  ASSERT_ERROR(folly::coro::blockingWait(client_->stat(user_, InodeId::root(), Path("f"), false)),
               StatusCode::kDataCorruption);
}

TEST_F(TestConditionalStatClient, BatchStatMergesCopies) {
  createClient(1_MB);
  for (uint64_t id = 10; id < 13; ++id) state_.put(file(id, 0644));
  const std::vector<InodeId> ids{InodeId(10), InodeId(11), InodeId(12), InodeId(99)};
  // By default batchStat replies add no copies.
  for (int i = 0; i < 2; ++i) {
    ASSERT_OK(folly::coro::blockingWait(client_->batchStat(user_, ids)));
    EXPECT_TRUE(state_.batches.back().cachedVersions.empty());
  }
  config_.set_stat_version_cache_fill_batch_stat(true);
  ASSERT_OK(folly::coro::blockingWait(client_->batchStat(user_, ids)));
  config_.set_stat_version_cache_fill_batch_stat(false);

  state_.put(file(11, 0600));
  CollectedSamples{};
  auto second = folly::coro::blockingWait(client_->batchStat(user_, ids));
  ASSERT_OK(second);
  ASSERT_EQ(second->size(), ids.size());
  const auto &request = state_.batches.back();
  ASSERT_EQ(request.cachedVersions.size(), ids.size());
  EXPECT_EQ(request.cachedVersions[3], 0);
  for (size_t i = 0; i < 3; ++i) {
    ASSERT_TRUE((*second)[i]);
    EXPECT_EQ((*second)[i]->id, ids[i]);
    EXPECT_EQ((*second)[i]->acl.perm, Permission(i == 1 ? 0600 : 0644));
  }
  EXPECT_FALSE((*second)[3]);
  EXPECT_EQ(copyAnswers(CollectedSamples{}), (std::map<String, int64_t>{{"hit", 2}, {"none", 1}, {"stale", 1}}));
  // Without fill, the stale copy is still replaced.
  ASSERT_OK(folly::coro::blockingWait(client_->batchStat(user_, ids)));
  EXPECT_EQ(state_.batches.back().cachedVersions[1], state_.inodes[InodeId(11)].second);

  // A copy whose inode is gone is dropped, as kNotFound drops it for a stat.
  state_.inodes.erase(InodeId(12));
  auto gone = folly::coro::blockingWait(client_->batchStat(user_, ids));
  ASSERT_OK(gone);
  EXPECT_FALSE((*gone)[2]);
  ASSERT_OK(folly::coro::blockingWait(client_->batchStat(user_, ids)));
  EXPECT_EQ(state_.batches.back().cachedVersions[2], 0);
}

}  // namespace
}  // namespace hf3fs::meta::client
