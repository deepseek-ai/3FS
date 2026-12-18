#include <fcntl.h>
#include <fmt/core.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/GtestHelpers.h>
#include <gtest/gtest.h>
#include <limits>
#include <linux/fs.h>
#include <memory>
#include <optional>
#include <vector>

#include "common/monitor/Monitor.h"
#include "common/serde/Serde.h"
#include "common/utils/UtcTime.h"
#include "fbs/meta/Common.h"
#include "fbs/meta/Schema.h"
#include "fbs/meta/Service.h"
#include "meta/store/ClientTime.h"
#include "meta/store/Inode.h"
#include "meta/store/MetaStore.h"
#include "meta/store/Operation.h"
#include "meta/store/ops/BatchOperation.h"
#include "meta/store/ops/SetAttr.h"
#include "tests/GtestHelpers.h"
#include "tests/meta/MetaTestBase.h"

// Meta side of the file timestamp rules: time sources, the rule for
// each operation and the new request fields.
namespace hf3fs::meta::server {
namespace {

template <typename KV>
class TestTimestamps : public MetaTestBase<KV> {};

using KVTypes = MetaKVTypes;
TYPED_TEST_SUITE(TestTimestamps, KVTypes);

UtcTime us(int64_t v) { return UtcTime::fromMicroseconds(v); }

const flat::UserInfo kOwner(Uid(1), Gid(1), String());
const flat::UserInfo kOther(Uid(2), Gid(2), String());

CoTryTask<Inode> statOf(MetaOperator &meta, PathAt path) {
  auto result = co_await meta.stat({SUPER_USER, std::move(path), AtFlags(AT_SYMLINK_NOFOLLOW)});
  CO_RETURN_ON_ERROR(result);
  co_return result->stat;
}

// Runs the requests in one batch, as meta does for concurrent requests on one inode.
CoTryTask<Inode> runBatch(MetaStore &store,
                          IKVEngine &engine,
                          InodeId inode,
                          std::vector<SyncReq> syncs,
                          std::vector<CloseReq> closes = {}) {
  BatchedOp batch(store, inode);
  std::vector<std::unique_ptr<BatchedOp::Waiter<SyncReq, SyncRsp>>> syncWaiters;
  std::vector<std::unique_ptr<BatchedOp::Waiter<CloseReq, CloseRsp>>> closeWaiters;
  for (auto &req : syncs) {
    syncWaiters.push_back(std::make_unique<BatchedOp::Waiter<SyncReq, SyncRsp>>(req));
    batch.add(*syncWaiters.back());
  }
  for (auto &req : closes) {
    closeWaiters.push_back(std::make_unique<BatchedOp::Waiter<CloseReq, CloseRsp>>(req));
    batch.add(*closeWaiters.back());
  }
  auto driver = OperationDriver(batch, Void{});
  auto result = co_await driver.run(engine.createReadWriteTransaction(), {}, false);
  CO_RETURN_ON_ERROR(result);
  for (auto &waiter : syncWaiters) CO_RETURN_ON_ERROR(waiter->getResult());
  for (auto &waiter : closeWaiters) CO_RETURN_ON_ERROR(waiter->getResult());
  co_return static_cast<const Inode &>(*result);
}

// A new file takes the client time for all three times, unrounded; an existing name ignores it, and a
// request without it (old FUSE, lib) gets the meta clock.
TYPED_TEST(TestTimestamps, CreateUsesClientTimeOnlyForNewInode) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    config.mock_meta().set_time_granularity(1_s);
    auto cluster = this->createMockCluster(config);
    auto &meta = cluster.meta().getOperator();

    auto t = us(1'234'567'891);
    CreateReq req(SUPER_USER, PathAt("file"), {}, O_RDONLY, p644, std::nullopt, false, t);
    auto created = co_await meta.create(req);
    CO_ASSERT_OK(created);
    CO_ASSERT_EQ(created->stat.atime, t);
    CO_ASSERT_EQ(created->stat.mtime, t);
    CO_ASSERT_EQ(created->stat.ctime, t);

    // The uuid retry of a committed create returns the inode it created.
    req.clientTime = t + 1_s;
    auto retried = co_await meta.create(req);
    CO_ASSERT_OK(retried);
    CO_ASSERT_EQ(retried->stat.id, created->stat.id);
    CO_ASSERT_EQ(retried->stat.mtime, t);

    // A create that hits the existing name (stale negative dentry) changes no time.
    auto opened = co_await meta.create({SUPER_USER, PathAt("file"), {}, O_RDONLY, p644, std::nullopt, false, t + 2_s});
    CO_ASSERT_OK(opened);
    CO_ASSERT_EQ(opened->stat.id, created->stat.id);
    CO_ASSERT_EQ(opened->stat.atime, t);
    CO_ASSERT_EQ(opened->stat.mtime, t);
    CO_ASSERT_EQ(opened->stat.ctime, t);

    auto before = UtcClock::now().castGranularity(1_s);
    auto legacy = co_await meta.create({SUPER_USER, PathAt("legacy"), {}, O_RDONLY, p644});
    CO_ASSERT_OK(legacy);
    CO_ASSERT_GE(legacy->stat.mtime, before);
    CO_ASSERT_LE(legacy->stat.mtime, UtcClock::now());
    CO_ASSERT_EQ(legacy->stat.ctime, legacy->stat.mtime);
  }());
}

// UTIME_NOW takes the client time only from the owner or root of a regular file.
TYPED_TEST(TestTimestamps, NowTakesClientTimeOnlyFromOwnerOfFile) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    config.mock_meta().set_time_granularity(1_s);
    auto cluster = this->createMockCluster(config);
    auto &meta = cluster.meta().getOperator();

    CO_ASSERT_OK(co_await meta.mkdirs({SUPER_USER, PathAt("dir"), p777, false}));
    auto created = co_await meta.create({kOwner, PathAt("dir/file"), {}, O_RDONLY, Permission(0666)});
    CO_ASSERT_OK(created);
    auto id = created->stat.id;
    auto ownDir = co_await meta.mkdirs({kOwner, PathAt("dir/sub"), p755, false});
    CO_ASSERT_OK(ownDir);

    // A client time far from the meta clock, so the source of every result is unambiguous.
    auto client = us(1'000'000'123'456);
    auto utimeNow = [&](const flat::UserInfo &user, InodeId inode, std::optional<UtcTime> clientTime) {
      return meta.setAttr(SetAttrReq::utimes(user, inode, AtFlags(), SETATTR_TIME_NOW, SETATTR_TIME_NOW, clientTime));
    };

    auto oldCtime = created->stat.ctime;
    for (auto user : {kOwner, SUPER_USER}) {
      auto result = co_await utimeNow(user, id, client);
      CO_ASSERT_OK(result);
      CO_ASSERT_EQ(result->stat.atime, client);
      CO_ASSERT_EQ(result->stat.mtime, client);
      // An old client sample cannot lower ctime.
      CO_ASSERT_GE(result->stat.ctime, oldCtime + 1_us);
      oldCtime = result->stat.ctime;
      client = client + 1_us;
    }

    auto metaNow = [&](Result<SetAttrRsp> result, UtcTime before) -> CoTask<void> {
      CO_ASSERT_OK(result);
      CO_ASSERT_GE(result->stat.mtime, before);
      CO_ASSERT_LE(result->stat.mtime, UtcClock::now());
      CO_ASSERT_EQ(result->stat.atime, result->stat.mtime);
    };
    // A non-owner with write access may only set the meta "now".
    auto before = UtcClock::now().castGranularity(1_s);
    co_await metaNow(co_await utimeNow(kOther, id, client), before);
    // A directory stays in the meta clock domain.
    before = UtcClock::now().castGranularity(1_s);
    co_await metaNow(co_await utimeNow(kOwner, ownDir->stat.id, client), before);
    // Without the field (old FUSE) the owner gets the meta clock as before.
    before = UtcClock::now().castGranularity(1_s);
    co_await metaNow(co_await utimeNow(kOwner, id, std::nullopt), before);

    // The threshold applies immediately after a hot update; old samples above remain legitimate.
    auto ahead = UtcClock::now() + 2_min;
    CO_ASSERT_OK(config.mock_meta().atomicallyUpdate(std::string_view("client_time_max_ahead = '1min'"), true));
    before = UtcClock::now().castGranularity(1_s);
    co_await metaNow(co_await utimeNow(kOwner, id, ahead), before);
    CO_ASSERT_OK(config.mock_meta().atomicallyUpdate(std::string_view("client_time_max_ahead = '3min'"), true));
    auto accepted = co_await utimeNow(kOwner, id, ahead);
    CO_ASSERT_OK(accepted);
    CO_ASSERT_EQ(accepted->stat.mtime, ahead);
    CO_ASSERT_GE(accepted->stat.ctime, accepted->stat.mtime);

    // An explicit atime with a NOW mtime still needs the owner; the explicit one is floored.
    auto mixed =
        co_await meta.setAttr(SetAttrReq::utimes(kOwner, id, AtFlags(), us(5'500'000), SETATTR_TIME_NOW, client));
    CO_ASSERT_OK(mixed);
    CO_ASSERT_EQ(mixed->stat.atime, us(5'000'000));
    CO_ASSERT_EQ(mixed->stat.mtime, client);
    CO_ASSERT_ERROR(
        co_await meta.setAttr(SetAttrReq::utimes(kOther, id, AtFlags(), us(5'500'000), SETATTR_TIME_NOW, client)),
        MetaCode::kNoPermission);
  }());
}

TYPED_TEST(TestTimestamps, ClientClockAheadFallsBack) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = this->createMockCluster();
    auto &meta = cluster.meta().getOperator();
    auto before = UtcClock::now();
    auto ahead = before + 10_min;
    auto created = co_await meta.create({SUPER_USER, PathAt("ahead"), {}, O_RDONLY, p644, {}, false, ahead});
    CO_ASSERT_OK(created);
    auto id = created->stat.id;
    auto touched =
        co_await meta.setAttr(SetAttrReq::utimes(SUPER_USER, id, AtFlags(), SETATTR_TIME_NOW, SETATTR_TIME_NOW, ahead));
    CO_ASSERT_OK(touched);
    auto synced = co_await meta.sync({SUPER_USER, id, false, ahead, ahead});
    CO_ASSERT_OK(synced);
    auto closed = co_await meta.close({SUPER_USER, id, MetaTestHelper::randomSession(), false, ahead, ahead});
    CO_ASSERT_OK(closed);
    auto after = UtcClock::now();
    for (const auto *inode : {&created->stat, &touched->stat, &synced->stat, &closed->stat}) {
      CO_ASSERT_GE(inode->mtime, before);
      CO_ASSERT_LE(inode->mtime, after);
      CO_ASSERT_GE(inode->atime, before);
      CO_ASSERT_LE(inode->atime, after);
    }
  }());
}

TEST(TestTimestampRules, ClientClockLimitAndMetrics) {
  Config config;
  EXPECT_EQ(config.client_time_max_ahead(), 5_min);
  EXPECT_FALSE(config.atomicallyUpdate(std::string_view("client_time_max_ahead = '-1us'"), true));
  ASSERT_OK(config.atomicallyUpdate(std::string_view("client_time_max_ahead = '0s'"), true));
  auto now = us(1'000'000'000);
  EXPECT_EQ(checkedClientTime(now + 1_us, now, config.client_time_max_ahead(), "zero_limit"), now);
  for (auto delta : {0_s - 1_h, 0_s, 5_min}) {
    EXPECT_EQ(checkedClientTime(now + delta, now, 5_min, "boundary"), now + delta);
  }
  EXPECT_EQ(checkedClientTime(now + 5_min + 1_us, now, 5_min, "boundary"), now);
  std::vector<monitor::Sample> samples;
  monitor::Monitor::getDefaultInstance().getCollector().collectAll(0, samples, true);
  std::optional<int64_t> count;
  std::optional<monitor::Distribution> skew;
  for (const auto &sample : samples) {
    auto tag = sample.tags.find("tag");
    if (tag == sample.tags.end() || tag->second != "boundary") continue;
    if (sample.name == "meta_server.client_time_fallback") count = sample.number();
    if (sample.name == "meta_server.client_time_fallback_skew_seconds") skew = sample.dist();
  }
  ASSERT_EQ(count, std::optional<int64_t>(1));
  ASSERT_TRUE(skew);
  EXPECT_EQ(skew->cnt, 1);
  EXPECT_GT(skew->min, 300);
}

// ctime takes the sample of its own event: an explicit future mtime moves neither ctime nor, through a
// later write, the ctime of that write.
TYPED_TEST(TestTimestamps, CtimeNotCarriedByExplicitTime) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = this->createMockCluster();
    auto &meta = cluster.meta().getOperator();

    auto created = co_await meta.create({SUPER_USER, PathAt("file"), {}, O_RDONLY, p644});
    CO_ASSERT_OK(created);
    auto id = created->stat.id;
    auto future = UtcClock::now() + 10_h;
    auto eventTime = UtcClock::now() + 1_min;
    auto set = co_await meta.setAttr(SetAttrReq::utimes(SUPER_USER, id, AtFlags(), future, future, eventTime));
    CO_ASSERT_OK(set);
    CO_ASSERT_EQ(set->stat.mtime, future);
    CO_ASSERT_EQ(set->stat.ctime, eventTime);
    CO_ASSERT_LT(set->stat.ctime, future - 9_h);
    auto repeated = co_await meta.setAttr(SetAttrReq::utimes(SUPER_USER, id, AtFlags(), future, future, eventTime));
    CO_ASSERT_OK(repeated);
    CO_ASSERT_EQ(repeated->stat.mtime, future);
    CO_ASSERT_EQ(repeated->stat.ctime, set->stat.ctime + 1_us);

    auto write = repeated->stat.ctime + 1_s;
    auto synced = co_await meta.sync({SUPER_USER, id, false, std::nullopt, write});
    CO_ASSERT_OK(synced);
    CO_ASSERT_EQ(synced->stat.mtime, write);
    CO_ASSERT_EQ(synced->stat.ctime, write);
  }());
}

// sync/close write times keep 1us and push mtime and ctime with adv; a sample at or below the current
// value still advances by 1us; a read sample is a plain max.
TYPED_TEST(TestTimestamps, WriteTimeAdvancesMtimeAndCtime) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    config.set_num_meta(1);
    config.mock_meta().set_time_granularity(1_s);
    auto cluster = this->createMockCluster(config);
    auto &meta = cluster.meta().getOperator();

    auto created = co_await meta.create({SUPER_USER, PathAt("file"), {}, O_RDONLY, p644});
    CO_ASSERT_OK(created);
    auto id = created->stat.id;
    auto t0 = created->stat.mtime;

    auto c = t0 + 1_s + 123_us;
    auto synced = co_await meta.sync({SUPER_USER, id, false, std::nullopt, c});
    CO_ASSERT_OK(synced);
    CO_ASSERT_EQ(synced->stat.mtime, c);
    CO_ASSERT_EQ(synced->stat.ctime, c);
    synced = co_await meta.sync({SUPER_USER, id, false, std::nullopt, t0});
    CO_ASSERT_OK(synced);
    CO_ASSERT_EQ(synced->stat.mtime, c + 1_us);
    CO_ASSERT_EQ(synced->stat.ctime, c + 1_us);

    auto closeTime = c + 1_s;
    auto closed =
        co_await meta.close({SUPER_USER, id, MetaTestHelper::randomSession(), false, std::nullopt, closeTime});
    CO_ASSERT_OK(closed);
    CO_ASSERT_EQ(closed->stat.mtime, closeTime);
    CO_ASSERT_EQ(closed->stat.ctime, closeTime);

    auto read = co_await meta.sync({SUPER_USER, id, false, closeTime + 1_s, std::nullopt});
    CO_ASSERT_OK(read);
    CO_ASSERT_EQ(read->stat.atime, closeTime + 1_s);
    CO_ASSERT_EQ(read->stat.mtime, closeTime);
    CO_ASSERT_EQ(read->stat.ctime, closeTime);
    read = co_await meta.sync({SUPER_USER, id, false, t0, std::nullopt});
    CO_ASSERT_OK(read);
    CO_ASSERT_EQ(read->stat.atime, closeTime + 1_s);

    // Preserve independent advancement; an mtime>ctime hint permits only a strict recovery.
    struct Case {
      int64_t m, c, sample, expectedM, expectedC;
    };
    for (auto test : {Case{100, 1000, 110, 110, 1001},
                      Case{1000, 100, 110, 110, 110},
                      Case{110, 100, 110, 111, 110},
                      Case{101, 100, 90, 102, 101}}) {
      Inode inode(created->stat);
      inode.mtime = us(test.m);
      inode.ctime = us(test.c);
      READ_WRITE_TRANSACTION_OK({ CO_ASSERT_OK(co_await inode.store(*txn)); });
      auto result = co_await runBatch(cluster.meta().getStore(),
                                      *this->kvEngine(),
                                      id,
                                      {SyncReq(SUPER_USER, id, false, {}, us(test.sample))});
      CO_ASSERT_OK(result);
      CO_ASSERT_EQ(result->mtime, us(test.expectedM));
      CO_ASSERT_EQ(result->ctime, us(test.expectedC));
    }
  }());
}

// Batch-level length rule: a client write time accounts for both timestamps; without one, only
// actual length/version changes advance ctime, preserving mtime when the growth is neutral.
TYPED_TEST(TestTimestamps, LengthChangeTakesOneClock) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    config.set_num_meta(1);
    auto cluster = this->createMockCluster(config);
    auto &meta = cluster.meta().getOperator();
    auto &store = cluster.meta().getStore();
    auto &engine = *this->kvEngine();

    auto created = co_await meta.create({SUPER_USER, PathAt("file"), {}, O_EXCL, p644});
    CO_ASSERT_OK(created);
    auto id = created->stat.id;
    auto length = [](uint64_t n) { return VersionedLength{n, 0}; };
    auto session = MetaTestHelper::randomSession();

    // A sample older than the meta clock shows that no meta clock sample was taken.
    auto c = created->stat.mtime + 1_us;
    auto timed = SyncReq(SUPER_USER, id, true, std::nullopt, c, false, length(4096));
    auto untimed = SyncReq(SUPER_USER, id, true, std::nullopt, std::nullopt, false, length(8192));
    auto result = co_await runBatch(store, engine, id, {timed, untimed});
    CO_ASSERT_OK(result);
    CO_ASSERT_EQ(result->asFile().length, 8192);
    CO_ASSERT_EQ(result->mtime, c);
    CO_ASSERT_EQ(result->ctime, c);

    // Neutral growth preserves explicit mtime but advances ctime for the changed length.
    auto future = UtcClock::now() + 1_h;
    auto set = co_await meta.setAttr(SetAttrReq::utimes(SUPER_USER, id, AtFlags(), {}, future));
    CO_ASSERT_OK(set);
    auto oldCtime = set->stat.ctime;
    auto neutralSync = SyncReq(SUPER_USER, id, true, std::nullopt, std::nullopt, false, length(12288));
    neutralSync.timeNeutral = true;
    auto neutralClose = CloseReq(SUPER_USER, id, session, true, std::nullopt, std::nullopt);
    neutralClose.lengthHint = length(16384);
    neutralClose.timeNeutral = true;
    result = co_await runBatch(store, engine, id, {neutralSync}, {neutralClose});
    CO_ASSERT_OK(result);
    CO_ASSERT_EQ(result->asFile().length, 16384);
    CO_ASSERT_EQ(result->mtime, future);
    CO_ASSERT_GT(result->ctime, oldCtime);
    oldCtime = result->ctime;

    // A neutral commit with no length change has no remaining metadata time event.
    neutralSync.lengthHint = length(16384);
    auto noGrowth = SyncReq(SUPER_USER, id, true, std::nullopt, std::nullopt, false, length(4096));
    result = co_await runBatch(store, engine, id, {neutralSync, noGrowth});
    CO_ASSERT_OK(result);
    CO_ASSERT_EQ(result->asFile().length, 16384);
    CO_ASSERT_EQ(result->mtime, future);
    CO_ASSERT_EQ(result->ctime, oldCtime);

    // Alone, a request without a time that changes the length is a time event (session cleanup, lib).
    untimed.lengthHint = length(24576);
    auto before = UtcClock::now();
    result = co_await runBatch(store, engine, id, {untimed});
    CO_ASSERT_OK(result);
    CO_ASSERT_EQ(result->asFile().length, 24576);
    CO_ASSERT_GE(result->mtime, before);
    CO_ASSERT_GT(result->mtime, oldCtime);
    CO_ASSERT_EQ(result->ctime, result->mtime);
  }());
}

// Every truncate is a time event, also at the same length; the FUSE candidate stamps it.
TYPED_TEST(TestTimestamps, TruncateIsTimeEvent) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    config.set_num_meta(1);
    auto cluster = this->createMockCluster(config);
    auto &meta = cluster.meta().getOperator();
    auto &storage = cluster.meta().getStorageClient();

    auto created = co_await meta.create({SUPER_USER, PathAt("file"), {}, O_RDONLY, p644});
    CO_ASSERT_OK(created);
    auto inode = created->stat;
    co_await randomWrite(meta, storage, inode, 0, 4096);
    CO_ASSERT_OK(co_await meta.sync({SUPER_USER, inode.id, true, std::nullopt, std::nullopt}));

    auto before = co_await statOf(meta, inode.id);
    CO_ASSERT_OK(before);
    co_await truncate(meta, storage, *before, 4096);
    auto after = co_await statOf(meta, inode.id);
    CO_ASSERT_OK(after);
    CO_ASSERT_EQ(after->asFile().length, 4096);
    CO_ASSERT_GT(after->mtime, before->mtime);
    CO_ASSERT_GT(after->ctime, before->ctime);

    auto future = UtcClock::now() + 10_h;
    auto set = co_await meta.setAttr(SetAttrReq::utimes(SUPER_USER, inode.id, AtFlags(), {}, future));
    CO_ASSERT_OK(set);
    auto c = set->stat.ctime + 1_s;
    SyncReq req(SUPER_USER, inode.id, true, std::nullopt, c, true);
    req.truncateHint = VersionedLength{4096, after->asFile().truncateVer};
    auto truncated = co_await meta.sync(req);
    CO_ASSERT_OK(truncated);
    CO_ASSERT_EQ(truncated->stat.mtime, c);
    CO_ASSERT_EQ(truncated->stat.ctime, c);

    // A neutral close must not suppress the definite data event of a legacy untimed truncate.
    CloseReq neutral(SUPER_USER, inode.id, MetaTestHelper::randomSession(), true, {}, {});
    neutral.timeNeutral = true;
    auto mixed = co_await runBatch(cluster.meta().getStore(),
                                   *this->kvEngine(),
                                   inode.id,
                                   {SyncReq(SUPER_USER, inode.id, true, {}, {}, true)},
                                   {neutral});
    CO_ASSERT_OK(mixed);
    CO_ASSERT_GT(mixed->mtime, c);
    CO_ASSERT_GT(mixed->ctime, c);
  }());
}

// sync/close may not set directory or symlink times.
TYPED_TEST(TestTimestamps, SyncTimesOnlyForFiles) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = this->createMockCluster();
    auto &meta = cluster.meta().getOperator();

    auto dir = co_await meta.mkdirs({SUPER_USER, PathAt("dir"), p755, false});
    CO_ASSERT_OK(dir);
    auto future = UtcClock::now() + 10_h;
    CO_ASSERT_ERROR(co_await meta.sync({SUPER_USER, dir->stat.id, false, std::nullopt, future}), MetaCode::kNotFile);
    CO_ASSERT_ERROR(co_await meta.sync({SUPER_USER, dir->stat.id, false, future, std::nullopt}), MetaCode::kNotFile);
    CO_ASSERT_ERROR(co_await meta.close({SUPER_USER, dir->stat.id, std::nullopt, false, future, std::nullopt}),
                    MetaCode::kNotFile);
    CO_ASSERT_OK(co_await meta.sync({SUPER_USER, dir->stat.id, false, std::nullopt, std::nullopt}));
    auto after = co_await statOf(meta, dir->stat.id);
    CO_ASSERT_OK(after);
    CO_ASSERT_EQ(after->mtime, dir->stat.mtime);
    CO_ASSERT_EQ(after->ctime, dir->stat.ctime);
  }());
}

// Times outside +-2^62us are rejected before any arithmetic on them.
TYPED_TEST(TestTimestamps, TimeRangeChecked) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = this->createMockCluster();
    auto &meta = cluster.meta().getOperator();

    auto created = co_await meta.create({SUPER_USER, PathAt("file"), {}, O_RDONLY, p644});
    CO_ASSERT_OK(created);
    auto id = created->stat.id;
    auto limit = int64_t(1) << 62;
    auto tooLate = us(limit + 1), tooEarly = us(-limit - 1);

    CO_ASSERT_ERROR(co_await meta.setAttr(SetAttrReq::utimes(SUPER_USER, id, AtFlags(), tooEarly, std::nullopt)),
                    StatusCode::kInvalidArg);
    CO_ASSERT_ERROR(co_await meta.setAttr(
                        SetAttrReq::utimes(SUPER_USER, id, AtFlags(), SETATTR_TIME_NOW, SETATTR_TIME_NOW, tooLate)),
                    StatusCode::kInvalidArg);
    CO_ASSERT_ERROR(co_await meta.sync({SUPER_USER, id, false, std::nullopt, tooLate}), StatusCode::kInvalidArg);
    CO_ASSERT_ERROR(
        co_await meta.create({SUPER_USER, PathAt("other"), {}, O_RDONLY, p644, std::nullopt, false, tooLate}),
        StatusCode::kInvalidArg);

    auto edge = co_await meta.setAttr(SetAttrReq::utimes(SUPER_USER, id, AtFlags(), us(-limit), us(limit)));
    CO_ASSERT_OK(edge);
    CO_ASSERT_EQ(edge->stat.mtime, us(limit));
    // The largest legal sample exceeds the lead limit and must not retain the future mtime.
    auto synced = co_await meta.sync({SUPER_USER, id, false, std::nullopt, us(limit)});
    CO_ASSERT_OK(synced);
    CO_ASSERT_LT(synced->stat.mtime, us(limit));
    CO_ASSERT_EQ(synced->stat.mtime, synced->stat.ctime);
    SyncReq neutral(SUPER_USER, id, true, {}, UtcClock::now());
    neutral.timeNeutral = true;
    CO_ASSERT_ERROR(neutral.valid(), StatusCode::kInvalidArg);
    neutral.mtime.reset();
    neutral.updateLength = false;
    CO_ASSERT_ERROR(neutral.valid(), StatusCode::kInvalidArg);
    CloseReq close(SUPER_USER, id, MetaTestHelper::randomSession(), false, {}, {});
    close.timeNeutral = true;
    CO_ASSERT_ERROR(close.valid(), StatusCode::kInvalidArg);
  }());
}

// Successful utimens marks ctime even for equal values; other metadata fields retain their
// change-based policy. Omitting both timestamps has no ctime effect.
TYPED_TEST(TestTimestamps, CtimeEvents) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = this->createMockCluster();
    auto &meta = cluster.meta().getOperator();

    auto created = co_await meta.create({SUPER_USER, PathAt("file"), {}, O_RDONLY, p644, std::nullopt, true});
    CO_ASSERT_OK(created);
    auto id = created->stat.id;
    auto last = created->stat;
    auto expect = [&](Result<SetAttrRsp> result, bool advanced) -> CoTask<void> {
      CO_ASSERT_OK(result);
      if (advanced) {
        CO_ASSERT_GT(result->stat.ctime, last.ctime);
      } else {
        CO_ASSERT_EQ(result->stat.ctime, last.ctime);
      }
      last = result->stat;
    };

    co_await expect(co_await meta.setAttr(SetAttrReq::setPermission(SUPER_USER, id, AtFlags(), {}, {}, p644)), false);
    co_await expect(co_await meta.setAttr(SetAttrReq::setPermission(SUPER_USER, id, AtFlags(), {}, {}, p755)), true);
    co_await expect(co_await meta.setAttr(SetAttrReq::utimes(SUPER_USER, id, AtFlags(), last.atime, last.mtime)), true);
    co_await expect(co_await meta.setAttr(SetAttrReq::utimes(SUPER_USER, id, AtFlags(), {}, {})), false);
    co_await expect(co_await meta.setAttr(SetAttrReq::utimes(SUPER_USER, id, AtFlags(), us(1), std::nullopt)), true);
    if (last.asFile().dynStripe && last.asFile().dynStripe < last.asFile().layout.stripeSize) {
      auto stripe = last.asFile().dynStripe + 1;
      co_await expect(co_await meta.setAttr(SetAttrReq::extendStripe(SUPER_USER, id, stripe)), false);
      CO_ASSERT_GE(last.asFile().dynStripe, stripe);
    }
    co_await expect(co_await meta.setAttr(SetAttrReq::setPhysicalSize(SUPER_USER, id, 4096)), true);
    co_await expect(co_await meta.setAttr(SetAttrReq::setPhysicalSize(SUPER_USER, id, 4096)), false);
  }());
}

// A non-owner's write open clears the set-id bits, a mode change and so a ctime event, both in
// open and in a create that finds the name.
TYPED_TEST(TestTimestamps, ClearingSetIdBitsIsCtimeEvent) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = this->createMockCluster();
    auto &meta = cluster.meta().getOperator();

    CO_ASSERT_OK(co_await meta.mkdirs({SUPER_USER, PathAt("dir"), p777, false}));
    auto created = co_await meta.create({kOwner, PathAt("dir/file"), {}, O_RDONLY, Permission(06777)});
    CO_ASSERT_OK(created);
    auto id = created->stat.id;
    auto last = created->stat;
    auto expectCleared = [&]() -> CoTask<void> {
      auto st = co_await statOf(meta, PathAt(id));
      CO_ASSERT_OK(st);
      CO_ASSERT_EQ(st->acl.perm, Permission(0777));
      CO_ASSERT_GT(st->ctime, last.ctime);
      last = *st;
    };

    CO_ASSERT_OK(co_await meta.open({kOther, PathAt("dir/file"), MetaTestHelper::randomSession(), O_WRONLY}));
    co_await expectCleared();
    auto reset = co_await meta.setAttr(SetAttrReq::setPermission(SUPER_USER, id, AtFlags(), {}, {}, Permission(06777)));
    CO_ASSERT_OK(reset);
    last = reset->stat;
    CO_ASSERT_OK(co_await meta.create({kOther, PathAt("dir/file"), MetaTestHelper::randomSession(), O_WRONLY, p644}));
    co_await expectCleared();
  }());
}

// link, unlink and a directory rename advance the object ctime from the meta clock; a moved file and
// the file side of an exchange keep theirs.
TYPED_TEST(TestTimestamps, NamespaceObjectCtime) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = this->createMockCluster();
    auto &meta = cluster.meta().getOperator();

    CO_ASSERT_OK(co_await meta.mkdirs({SUPER_USER, PathAt("d1"), p755, false}));
    CO_ASSERT_OK(co_await meta.mkdirs({SUPER_USER, PathAt("d2"), p755, false}));
    CO_ASSERT_OK(co_await meta.mkdirs({SUPER_USER, PathAt("d1/sub"), p755, false}));
    auto created = co_await meta.create({SUPER_USER, PathAt("d1/f"), {}, O_RDONLY, p644});
    CO_ASSERT_OK(created);

    auto linked = co_await meta.hardLink({SUPER_USER, PathAt("d1/f"), PathAt("d1/f2"), AtFlags()});
    CO_ASSERT_OK(linked);
    CO_ASSERT_GT(linked->stat.ctime, created->stat.ctime);
    CO_ASSERT_EQ(linked->stat.mtime, created->stat.mtime);
    CO_ASSERT_OK(co_await meta.remove({SUPER_USER, PathAt("d1/f2"), AtFlags(), false}));
    auto unlinked = co_await statOf(meta, PathAt("d1/f"));
    CO_ASSERT_OK(unlinked);
    CO_ASSERT_GT(unlinked->ctime, linked->stat.ctime);

    CO_ASSERT_OK(co_await meta.rename({SUPER_USER, PathAt("d1/f"), PathAt("d2/f")}));
    auto moved = co_await statOf(meta, PathAt("d2/f"));
    CO_ASSERT_OK(moved);
    CO_ASSERT_EQ(moved->ctime, unlinked->ctime);

    auto sub = co_await statOf(meta, PathAt("d1/sub"));
    CO_ASSERT_OK(sub);
    CO_ASSERT_OK(co_await meta.rename({SUPER_USER, PathAt("d1/sub"), PathAt("d2/sub")}));
    auto movedSub = co_await statOf(meta, PathAt("d2/sub"));
    CO_ASSERT_OK(movedSub);
    CO_ASSERT_GT(movedSub->ctime, sub->ctime);

    RenameReq exchange(SUPER_USER, PathAt("d2/f"), PathAt("d2/sub"));
    exchange.flags = RENAME_EXCHANGE;
    CO_ASSERT_OK(co_await meta.rename(exchange));
    auto exFile = co_await statOf(meta, PathAt("d2/sub"));
    CO_ASSERT_OK(exFile);
    CO_ASSERT_TRUE(exFile->isFile());
    CO_ASSERT_EQ(exFile->ctime, moved->ctime);
    auto exDir = co_await statOf(meta, PathAt("d2/f"));
    CO_ASSERT_OK(exDir);
    CO_ASSERT_TRUE(exDir->isDirectory());
    CO_ASSERT_GT(exDir->ctime, movedSub->ctime);
  }());
}

// Parent directory times: off at 0 (the default), and with a granularity at most once per window, on
// the older of mtime and ctime.
TYPED_TEST(TestTimestamps, ParentTimes) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    CO_ASSERT_EQ(config.mock_meta().dir_time_granularity(), 0_s);
    auto cluster = this->createMockCluster(config);
    auto &meta = cluster.meta().getOperator();

    auto past = us(1'000'000'000'000'000);
    auto dir = co_await meta.mkdirs({SUPER_USER, PathAt("dir"), p755, false});
    CO_ASSERT_OK(dir);
    auto aged = co_await meta.setAttr(SetAttrReq::utimes(SUPER_USER, dir->stat.id, AtFlags(), past, past));
    CO_ASSERT_OK(aged);
    CO_ASSERT_OK(co_await meta.create({SUPER_USER, PathAt("dir/a"), {}, O_RDONLY, p644}));
    auto off = co_await statOf(meta, dir->stat.id);
    CO_ASSERT_OK(off);
    CO_ASSERT_EQ(off->mtime, past);
    CO_ASSERT_EQ(off->ctime, aged->stat.ctime);

    // Hot-updated: a window of an hour.
    config.mock_meta().set_dir_time_granularity(1_h);
    auto before = UtcClock::now();
    CO_ASSERT_OK(co_await meta.create({SUPER_USER, PathAt("dir/b"), {}, O_RDONLY, p644}));
    auto due = co_await statOf(meta, dir->stat.id);
    CO_ASSERT_OK(due);
    CO_ASSERT_GE(due->mtime, before);
    CO_ASSERT_GT(due->ctime, off->ctime);

    // Within the window the following changes are throttled: the tail change is not visible.
    for (auto op : {0, 1, 2, 3, 4}) {
      switch (op) {
        case 0:
          CO_ASSERT_OK(co_await meta.create({SUPER_USER, PathAt("dir/c"), {}, O_RDONLY, p644}));
          break;
        case 1:
          CO_ASSERT_OK(co_await meta.mkdirs({SUPER_USER, PathAt("dir/d"), p755, false}));
          break;
        case 2:
          CO_ASSERT_OK(co_await meta.symlink({SUPER_USER, PathAt("dir/l"), "c"}));
          break;
        case 3:
          CO_ASSERT_OK(co_await meta.hardLink({SUPER_USER, PathAt("dir/c"), PathAt("dir/c2"), AtFlags()}));
          break;
        case 4:
          CO_ASSERT_OK(co_await meta.remove({SUPER_USER, PathAt("dir/c2"), AtFlags(), false}));
          break;
      }
      auto throttled = co_await statOf(meta, dir->stat.id);
      CO_ASSERT_OK(throttled);
      CO_ASSERT_EQ(throttled->mtime, due->mtime) << op;
      CO_ASSERT_EQ(throttled->ctime, due->ctime) << op;
    }

    // An explicit past mtime makes the parent due at once, here for a rename within it.
    auto set = co_await meta.setAttr(SetAttrReq::utimes(SUPER_USER, dir->stat.id, AtFlags(), past, past));
    CO_ASSERT_OK(set);
    before = UtcClock::now();
    CO_ASSERT_OK(co_await meta.rename({SUPER_USER, PathAt("dir/c"), PathAt("dir/e")}));
    auto renamed = co_await statOf(meta, dir->stat.id);
    CO_ASSERT_OK(renamed);
    CO_ASSERT_GE(renamed->mtime, before);
    CO_ASSERT_GT(renamed->ctime, set->stat.ctime);

    // A future mtime leaves the window to ctime, which only the meta clock moves (here: just now).
    auto future = UtcClock::now() + 10_h;
    set = co_await meta.setAttr(SetAttrReq::utimes(SUPER_USER, dir->stat.id, AtFlags(), future, future));
    CO_ASSERT_OK(set);
    CO_ASSERT_LT(set->stat.ctime, future - 9_h);
    CO_ASSERT_OK(co_await meta.rename({SUPER_USER, PathAt("dir/e"), PathAt("dir/f")}));
    renamed = co_await statOf(meta, dir->stat.id);
    CO_ASSERT_OK(renamed);
    CO_ASSERT_EQ(renamed->mtime, future);
    CO_ASSERT_EQ(renamed->ctime, set->stat.ctime);
  }());
}

TEST(TestTimestampRules, TouchParent) {
  Inode parent(InodeId(1), Acl::root(), us(0), Directory{});
  auto now = us(10'000'000);
  // An explicit future mtime with an old ctime: due, ctime follows the meta clock only.
  parent.mtime = now + 1_h;
  parent.ctime = now - 2_s;
  ASSERT_TRUE(SetAttr::touchParent(parent, now, 1_s));
  ASSERT_EQ(parent.mtime, now + 1_h + 1_us);
  ASSERT_EQ(parent.ctime, now);
  ASSERT_FALSE(SetAttr::touchParent(parent, now + 999_ms, 1_s));
  ASSERT_TRUE(SetAttr::touchParent(parent, now + 1_s, 1_s));
  ASSERT_EQ(parent.ctime, now + 1_s);

  // 0 turns the updates off, also for an old parent.
  parent.mtime = parent.ctime = us(0);
  ASSERT_FALSE(SetAttr::touchParent(parent, now, 0_s));
  ASSERT_EQ(parent.mtime, us(0));

  // No overflow at the edges.
  parent.mtime = parent.ctime = us(std::numeric_limits<int64_t>::min());
  ASSERT_TRUE(SetAttr::touchParent(parent, now, 1_s));
  ASSERT_EQ(parent.ctime, now);
}

TEST(TestTimestampRules, AdvanceAuto) {
  auto v = us(100);
  SetAttr::advanceAuto(v, us(50));
  ASSERT_EQ(v, us(101));
  SetAttr::advanceAuto(v, us(101));
  ASSERT_EQ(v, us(102));
  SetAttr::advanceAuto(v, us(500));
  ASSERT_EQ(v, us(500));
  v = us(std::numeric_limits<int64_t>::max());
  SetAttr::advanceAuto(v, us(0));
  ASSERT_EQ(v, us(std::numeric_limits<int64_t>::max()));
}

TEST(TestTimestampRules, DirTimeGranularityChecked) {
  Config config;
  ASSERT_EQ(config.dir_time_granularity(), 0_s);
  ASSERT_EQ(config.time_granularity(), 1_us);
  for (auto [value, ok] : {std::pair{"'0s'", true},
                           std::pair{"'100ms'", true},
                           std::pair{"'1h'", true},
                           std::pair{"'1ms'", false},
                           std::pair{"'99ms'", false}}) {
    auto toml = fmt::format("dir_time_granularity = {}", value);
    EXPECT_EQ(config.atomicallyUpdate(std::string_view(toml), true /* isHotUpdate */).hasValue(), ok) << value;
  }
}

// The four fields are trailing: an old peer drops them, a new peer reads their default (nullopt, false).
struct LegacyCreateReq : ReqBase {
  SERDE_STRUCT_FIELD(path, PathAt());
  SERDE_STRUCT_FIELD(session, std::optional<SessionInfo>());
  SERDE_STRUCT_FIELD(flags, OpenFlags());
  SERDE_STRUCT_FIELD(perm, Permission());
  SERDE_STRUCT_FIELD(layout, std::optional<Layout>());
  SERDE_STRUCT_FIELD(removeChunksBatchSize, uint32_t(0));
  SERDE_STRUCT_FIELD(dynStripe, false);
};

struct LegacySetAttrReq : ReqBase {
  SERDE_STRUCT_FIELD(path, PathAt());
  SERDE_STRUCT_FIELD(flags, AtFlags());
  SERDE_STRUCT_FIELD(uid, std::optional<Uid>());
  SERDE_STRUCT_FIELD(gid, std::optional<Gid>());
  SERDE_STRUCT_FIELD(perm, std::optional<Permission>());
  SERDE_STRUCT_FIELD(atime, std::optional<UtcTime>());
  SERDE_STRUCT_FIELD(mtime, std::optional<UtcTime>());
  SERDE_STRUCT_FIELD(layout, std::optional<Layout>());
  SERDE_STRUCT_FIELD(iflags, std::optional<IFlags>());
  SERDE_STRUCT_FIELD(dynStripe, uint32_t(0));
  SERDE_STRUCT_FIELD(physicalSize, std::optional<std::optional<uint64_t>>());
};

struct LegacySyncReq : ReqBase {
  SERDE_STRUCT_FIELD(inode, InodeId());
  SERDE_STRUCT_FIELD(updateLength, false);
  SERDE_STRUCT_FIELD(atime, std::optional<UtcTime>());
  SERDE_STRUCT_FIELD(mtime, std::optional<UtcTime>());
  SERDE_STRUCT_FIELD(truncated, false);
  SERDE_STRUCT_FIELD(lengthHint, std::optional<VersionedLength>());
  SERDE_STRUCT_FIELD(truncateHint, std::optional<VersionedLength>());
  SERDE_STRUCT_FIELD(truncateToken, std::optional<Uuid>());
};

struct LegacyCloseReq : ReqBase {
  SERDE_STRUCT_FIELD(inode, InodeId());
  SERDE_STRUCT_FIELD(session, std::optional<SessionInfo>());
  SERDE_STRUCT_FIELD(updateLength, false);
  SERDE_STRUCT_FIELD(atime, std::optional<UtcTime>());
  SERDE_STRUCT_FIELD(mtime, std::optional<UtcTime>());
  SERDE_STRUCT_FIELD(lengthHint, std::optional<VersionedLength>());
};

template <typename New, typename Old>
void checkBothDirections(New fresh, const Old &old, auto &&field, auto &&sameAsOld) {
  Old oldReader;
  ASSERT_OK(serde::deserialize(oldReader, serde::serialize(fresh)));
  sameAsOld(oldReader, fresh);
  New newReader;
  ASSERT_OK(serde::deserialize(newReader, serde::serialize(old)));
  ASSERT_FALSE(field(newReader));
  sameAsOld(old, newReader);
  New roundtrip;
  ASSERT_OK(serde::deserialize(roundtrip, serde::serialize(fresh)));
  ASSERT_EQ(field(roundtrip), field(fresh));
}

TEST(TestTimestampProtocol, AppendedFieldsKeepWireFormatReadable) {
  auto client = ClientId::random();
  {
    CreateReq fresh(SUPER_USER, PathAt("f"), {}, O_RDONLY, p644, std::nullopt, true, us(123));
    fresh.client = client;
    LegacyCreateReq old;
    old.client = client;
    old.path = PathAt("g");
    old.dynStripe = true;
    checkBothDirections(
        fresh,
        old,
        [](auto &r) { return r.clientTime; },
        [](const auto &a, const auto &b) {
          ASSERT_EQ(a.client, b.client);
          ASSERT_EQ(a.dynStripe, b.dynStripe);
        });
  }
  {
    auto fresh = SetAttrReq::utimes(SUPER_USER, PathAt("f"), AtFlags(), SETATTR_TIME_NOW, SETATTR_TIME_NOW, us(123));
    fresh.client = client;
    LegacySetAttrReq old;
    old.client = client;
    old.atime = old.mtime = SETATTR_TIME_NOW;
    checkBothDirections(
        fresh,
        old,
        [](auto &r) { return r.clientTime; },
        [](const auto &a, const auto &b) {
          ASSERT_EQ(a.client, b.client);
          // An old meta sees a plain UTIME_NOW, which only needs write permission.
          ASSERT_EQ(a.atime, SETATTR_TIME_NOW);
          ASSERT_EQ(b.mtime, SETATTR_TIME_NOW);
        });
  }
  {
    SyncReq fresh(SUPER_USER, InodeId(100), true, std::nullopt, std::nullopt, false, VersionedLength{4096, 0});
    fresh.client = client;
    fresh.timeNeutral = true;
    LegacySyncReq old;
    old.client = client;
    old.inode = InodeId(100);
    old.updateLength = true;
    old.lengthHint = VersionedLength{4096, 0};
    checkBothDirections(
        fresh,
        old,
        [](auto &r) { return r.timeNeutral; },
        [](const auto &a, const auto &b) {
          ASSERT_EQ(a.inode, b.inode);
          ASSERT_EQ(a.lengthHint, b.lengthHint);
        });
  }
  {
    CloseReq fresh(SUPER_USER, InodeId(100), MetaTestHelper::randomSession(), true, std::nullopt, std::nullopt);
    fresh.client = client;
    fresh.timeNeutral = true;
    LegacyCloseReq old;
    old.client = client;
    old.inode = InodeId(100);
    old.updateLength = true;
    checkBothDirections(
        fresh,
        old,
        [](auto &r) { return r.timeNeutral; },
        [](const auto &a, const auto &b) {
          ASSERT_EQ(a.inode, b.inode);
          ASSERT_EQ(a.updateLength, b.updateLength);
        });
  }
}

}  // namespace
}  // namespace hf3fs::meta::server
