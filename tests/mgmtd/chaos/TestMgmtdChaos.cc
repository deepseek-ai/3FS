// Seeded chaos simulation of a mgmtd cluster.
//
// Several MgmtdOperators share one in-memory KV store, each through its own faulty view (read/commit
// errors, commits whose result is unknown, lost KV connectivity). Each mgmtd has its own skewable UTC
// clock, mgmtds reach each other through an in-process router that can drop links, and the background
// tasks (lease, chain updates, version bumps, ...) are driven as individual steps instead of timers.
// Followers heartbeat the primary and answer the routing info requests that allow it (RoutingInfoRelay,
// confirming with the primary through the same router); this is switched off and on at both ends as
// the run goes, and full fetches from the primary get lost for a while. Fake storage nodes heartbeat
// their targets and poll routing info; clients are real MgmtdClients (primary probing, retries, auto
// refreshes that ask a follower first), and a probe only sends requests a follower may answer. An
// admin issues config, tag, rotate-LASTSRV and disable-target writes, replaces failed disks
// (UpdateChain REMOVE of the OFFLINE target, a new target on the storage node, UpdateChain ADD),
// creates chains (targets on the storage nodes, then SetChains, retried and resubmitted) and sets
// versions of a chain table; storage nodes adopt disables and get re-enabled. An EC worker resyncs
// single-target EC chains whose disk is gone, the way ec_worker's ResyncCoordinator does (see
// EcResync).
//
// Every scheduling and fault decision comes from the seed. Heartbeat timeouts still use the real
// steady clock, so a replay follows the same schedule but not necessarily the same interleaving. To replay a failure:
// MGMTD_CHAOS_SEEDS=<seed> MGMTD_CHAOS_STEPS=<steps>.
//
// Checked:
//   - after every commit: chain public-state rules, per-target public-state transitions,
//     every chain keeps a SERVING or LASTSRV target, stored routing info version never decreases,
//     a target leaves its chain only while OFFLINE (or by the EC worker's FORCE_REMOVE) and joins it
//     OFFLINE, a target is in at most one chain, and only the EC worker's RotateLastSrv may put a
//     chosen target first as LASTSRV;
//   - on every routing info a client or storage node receives: data integrity, its version never goes
//     backwards for that receiver, and one version always carries the same chains and chain tables;
//   - on every routing info answer a client or the probe accepts, from the primary or a follower: it
//     is not older than what the primary had in memory shortly before the request;
//   - on every GetRoutingInfo a mgmtd answers while it does not trust itself primary (as a follower):
//     the request allowed it and carried a version, and a snapshot in the answer is newer than that
//     version, was served by a primary before and is not ahead of the stored version;
//   - lease: with clock skew below the suspicious-lease margin, at most one mgmtd trusts itself primary;
//   - admin writes: acked setConfig versions increase, one config version always has one content (in
//     acks, heartbeat pushes and reads), and a target's stored disable timestamp never goes back;
//     acked SetChainTable versions never go back and only stay equal for the same content, and a
//     stored chain table version is never rewritten;
//   - after faults stop: a single primary is agreed on, its memory matches the store,
//     every client catches up through its normal refresh and stays so through the auto refresh that
//     asks a follower, every follower serves the primary's routing info, acked admin writes are durable
//     (configs, chains, chain table versions with their content) and final values come from the last
//     acked write or a later unacked one, every EC resync completes with its backup target serving in
//     the EC chain, and the system makes progress.

#include <deque>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/Collect.h>
#include <folly/experimental/coro/Sleep.h>
#include <folly/futures/Future.h>
#include <gtest/gtest.h>
#include <map>
#include <random>
#include <set>

#include "ChaosKV.h"
#include "client/mgmtd/MgmtdClient.h"
#include "common/kv/WithTransaction.h"
#include "common/serde/Serde.h"
#include "common/utils/CPUExecutorGroup.h"
#include "core/app/ServerEnv.h"
#include "fbs/mgmtd/ChainInfo.h"
#include "fbs/mgmtd/ChainTable.h"
#include "fbs/mgmtd/HeartbeatInfo.h"
#include "fbs/mgmtd/RoutingInfo.h"
#include "fbs/mgmtd/Rpc.h"
#include "mgmtd/service/MgmtdOperator.h"
#include "mgmtd/store/MgmtdStore.h"
#include "stubs/common/IStubFactory.h"
#include "stubs/mgmtd/IMgmtdServiceStub.h"
#include "tests/mgmtd/MgmtdTestHelper.h"

namespace hf3fs::mgmtd::chaos {
namespace {
using namespace std::chrono_literals;
using PS = flat::PublicTargetState;
using LS = flat::LocalTargetState;

constexpr std::string_view kClusterId = "chaos";
constexpr std::string_view kChaosUniversalId = "chaos-universal";
constexpr std::string_view kChaosTagKey = "chaos";

uint64_t envOr(const char *name, uint64_t dflt) {
  const char *v = std::getenv(name);
  return v && *v ? std::strtoull(v, nullptr, 10) : dflt;
}

std::vector<uint64_t> seedsFromEnv(std::vector<uint64_t> dflt) {
  const char *v = std::getenv("MGMTD_CHAOS_SEEDS");
  if (!v || !*v) return dflt;
  std::vector<uint64_t> seeds;
  std::vector<folly::StringPiece> parts;
  folly::split(',', v, parts);
  for (auto p : parts) seeds.push_back(folly::to<uint64_t>(p));
  return seeds;
}

// Per-step probabilities (permille) of the actions. Everything runs together in every profile; a
// focused profile raises the rates of one area and lowers unrelated ones so that area is exercised
// densely, while the fault injection stays on.
struct Rates {
  uint32_t clientRefresh = 500;  // per client
  uint32_t admin = 250;          // an admin write
  // weights: config, universal tag, node tag, rotate, disable, set chains, set chain table
  std::array<uint32_t, 7> adminOps{1, 1, 1, 1, 1, 1, 1};
  uint32_t replaceStep = 600;   // admin turn spent on a pending replacement
  uint32_t replaceStart = 300;  // start replacing a long-dead disk
  uint32_t diskFail = 5;        // per target per fault mutation
  uint32_t longOutage = 300;    // share of disk failures that last 20-40 steps
  uint32_t crash = 40;          // a crash phase (kill/restart mgmtds)
  uint32_t kill = 200;          // per live mgmtd in a crash phase
  uint32_t ecStart = 300;       // start resyncing an EC chain whose disk is gone
  uint32_t ecStep = 600;        // EC worker turn on a resync in progress
};

enum class Profile { Mixed, Routing, Admin, Replace, Failover, Chains, Ec };

Rates ratesFor(Profile p) {
  Rates r;
  switch (p) {
    case Profile::Mixed:
      break;
    case Profile::Routing:  // clients under failover
      r.clientRefresh = 900;
      r.admin = 30;
      r.diskFail = 2;
      r.crash = 70;
      break;
    case Profile::Admin:  // admin writes, disables and LASTSRV rotations
      r.admin = 900;
      r.adminOps = {2, 1, 1, 3, 3, 1, 1};
      r.replaceStep = 200;
      r.clientRefresh = 200;
      r.diskFail = 10;  // more LASTSRV chains to rotate
      break;
    case Profile::Replace:  // disk replacement (UpdateChain REMOVE/ADD)
      r.admin = 800;
      r.adminOps = {1, 0, 0, 1, 1, 0, 0};
      r.replaceStep = 950;
      r.replaceStart = 900;
      r.diskFail = 15;
      r.longOutage = 700;
      r.clientRefresh = 200;
      break;
    case Profile::Failover:  // lease changes, crashes and the background tasks around them
      r.crash = 150;
      r.kill = 350;
      r.admin = 150;
      r.clientRefresh = 400;
      break;
    case Profile::Chains:  // SetChains and SetChainTable, with replacements changing chain membership
      r.admin = 800;
      r.adminOps = {1, 0, 0, 1, 1, 4, 4};
      r.diskFail = 10;
      r.clientRefresh = 300;
      break;
    case Profile::Ec:  // EC resync: disables, backup chains, FORCE_REMOVE/FORCE_ADD, rotate to a chosen head
      r.diskFail = 12;
      r.longOutage = 600;
      r.ecStart = 900;
      r.ecStep = 900;
      r.admin = 200;
      r.adminOps = {1, 0, 0, 1, 2, 0, 0};
      r.clientRefresh = 300;
      break;
  }
  return r;
}

std::optional<Profile> profileFromName(std::string_view name) {
  if (name == "mixed") return Profile::Mixed;
  if (name == "routing") return Profile::Routing;
  if (name == "admin") return Profile::Admin;
  if (name == "replace") return Profile::Replace;
  if (name == "failover") return Profile::Failover;
  if (name == "chains") return Profile::Chains;
  if (name == "ec") return Profile::Ec;
  return std::nullopt;
}

struct Options {
  uint64_t seed = 1;
  Profile profile = Profile::Mixed;
  Rates rates;
  int steps = 400;
  int mgmtds = 3;
  int storages = 3;
  int chains = 6;
  int ecChains = 3;  // single-target EC chains, in their own chain table
  int clients = 4;   // the routing profile uses 8
  // Bounded skew: max |skew| stays well under suspicious_lease_interval, so dual primaries are bugs.
  // Wild skew: skew may exceed it; dual primaries are expected (lease safety relies on bounded drift)
  // and only counted.
  bool wildSkew = false;
  // Retries of withReadWriteTxn on transaction errors; each one sleeps 1s, keeping a writer in
  // flight across many steps.
  int txnRetries = 1;
};

// ---------------------------------------------------------------------------------------------------
// Simulated nodes
// ---------------------------------------------------------------------------------------------------

class Cluster;

struct SimMgmtd {
  flat::NodeId id;
  net::Address addr;
  MgmtdConfig config;
  std::shared_ptr<core::ServerEnv> env;
  std::shared_ptr<ChaosKVEngine> kv;
  std::atomic<int64_t> skewUs{0};
  std::unique_ptr<MgmtdOperator> op;
  SteadyTime lastChainsUpdateTs{};
  flat::HeartbeatVersion hbVersion{1};  // of its heartbeats to the primary while a follower
  // Fault: while a follower, the full routing info it fetches from the primary gets lost.
  std::atomic<bool> dropFullFetch{false};
  // Fault: the ExtendLease task is stuck until this time (0 = not stuck). Written by
  // mutateFaults, read by the ExtendLease driver.
  std::atomic<int64_t> stallLeaseUntilUs{0};
  std::atomic<bool> stallLeaseLost{false};  // this stall already made the node lose its lease
  std::atomic<int> extendingLease{0};       // ExtendLease rounds in flight, see Cluster::trustEpoch_
  // Each background task runs serially in production (one BackgroundRunner loop per task), and code
  // relies on it (e.g. the lease slot has a single writer), so a task is never launched twice at once.
  std::array<std::atomic<bool>, 8> busy{};

  bool alive() const { return op != nullptr; }
};

struct StorageTarget {
  flat::TargetId id;
  flat::ChainId chainId;
  LS local = LS::UPTODATE;
  int offlineSteps = 0;  // > 0: disk failed, reports OFFLINE
  int syncSteps = 0;     // steps spent SYNCING, finishes after a few
  // Disable state as the storage node keeps it: adopted from routing info when newer, cleared by an
  // admin enable on the storage node (TargetMap::enableTarget).
  bool disabled = false;
  UtcTime disabledTs{};
  // kBackup: the backup target of the EC resync in progress, enabled only by the EC worker.
  enum Kind { kReplicated, kEc, kBackup } kind = kReplicated;
  // An EC target an EC resync gave up on: kept disabled and OFFLINE for good.
  bool retired = false;
};

// A node that observes routing info: a storage node or a pure client.
struct Observer {
  String name;
  std::atomic<bool> busy{false};
  flat::RoutingInfoVersion version{0};
  std::shared_ptr<flat::RoutingInfo> info;
  size_t believedPrimary = 0;  // index into mgmtds
};

struct SimStorage : Observer {
  flat::NodeId id;
  bool alive = true;
  int downSteps = 0;
  flat::HeartbeatVersion hbVersion{1};
  flat::ConfigVersion configVersion{0};
  std::vector<StorageTarget> targets;
};

// One admin write, kept in issue order. An error leaves the outcome unknown: the write may or may not
// have been applied.
struct AdminWrite {
  String value;
  bool acked = false;
  flat::ConfigVersion version{0};  // setConfig only
};

// Replacing a failed disk: REMOVE the OFFLINE target, create a new target on the storage node, ADD it.
struct Replacement {
  enum Phase { kRemove, kSwap, kAdd, kDone } phase = kRemove;
  size_t storage = 0;
  flat::ChainId chainId{0};
  flat::TargetId oldId{0};
  flat::TargetId newId{0};
  int attempts = 0;
};

// A chain the admin creates: its targets are created on the storage nodes (one on each), then
// SetChains is retried until acked.
struct NewChain {
  flat::ChainSetting setting;
  bool created = false;  // the targets exist on the storage nodes
};

// One SetChainTable of the admin chain table. Unacked writes may or may not have been applied.
struct ChainTableWrite {
  std::vector<flat::ChainId> chains;
  String desc;
  bool acked = false;
  flat::ChainTableVersion version{0};

  String content() const { return fmt::format("{}:{}", desc, fmt::join(chains, ",")); }
};

// Admin tool (admin_cli): issues one write at a time to the mgmtd it believes is primary.
struct SimAdmin : Observer {
  flat::NodeId id{2001};
  uint64_t seq = 0;
  std::vector<AdminWrite> configWrites;                           // STORAGE config contents
  std::vector<AdminWrite> universalTagWrites;                     // tag value of kChaosUniversalId
  std::map<flat::NodeId, std::vector<AdminWrite>> nodeTagWrites;  // tag value per storage node
  std::map<String, std::pair<uint64_t, uint64_t>> stats;          // op -> {ok, failed}
  std::optional<Replacement> replacement;                         // in progress, touched by the admin task
  std::optional<NewChain> newChain;                               // in progress, touched by the admin task
  std::vector<flat::ChainSetting> createdChains;                  // acked SetChains
  std::vector<ChainTableWrite> tableWrites;                       // of kAdminTable, in issue order
};

// EC resync of an EC chain whose disk is gone, as ec_worker's ResyncCoordinator does it.
// First half (createRecoveryTarget): disable the chain's targets, create a backup target on a
// storage node, put it in a new single-target backup chain (SetChains); then reconstruct. Second
// half (enableRecoveryTarget): FORCE_REMOVE it from the backup chain, disable it, enable it on the
// storage node with a move into the EC chain, FORCE_ADD it to the EC chain, make it the LASTSRV head
// (RotateLastSrv with first), check the EC chain version grew, clear the resync mark. An error
// restarts the current half, the first one with new ids (leaving the old backup target behind).
struct EcResync {
  enum Phase {
    kDisable,
    kCreate,
    kSetChains,
    kReconstruct,
    kForceRemove,
    kDisableBackup,
    kEnable,
    kForceAdd,
    kRotate,
    kVerify,
    kClearMark,
    kDone
  } phase = kDisable;
  flat::ChainId ecChain{0};
  flat::ChainVersion ecChainVersion{0};  // when the resync started
  std::vector<flat::TargetId> ecTargets;
  size_t disabled = 0;  // ecTargets disabled so far
  size_t storage = 0;
  flat::TargetId backupTarget{0};
  flat::ChainId backupChain{0};
  int waitSteps = 0;
};

struct SimEcWorker : Observer {
  flat::NodeId id{3001};
  std::optional<EcResync> resync;  // in progress, touched by the EC worker task
  std::vector<EcResync> completed;
  std::map<String, std::pair<uint64_t, uint64_t>> stats;
  uint64_t started = 0;
  uint64_t restarts = 0;
  uint64_t enableRejected = 0;            // storage enable before the storage adopted the disable
  uint64_t lostBackups = 0;               // backup target forgotten by mgmtd: reconstruction redone
  std::vector<flat::TargetId> abandoned;  // backup targets of restarted resyncs, released by the scheduler
};

struct Violation {
  int step;
  String what;
};

// Router stub: forwards mgmtd -> mgmtd RPCs in process unless the link is cut or the peer is down.
class SimStub : public IMgmtdServiceStub {
 public:
  SimStub(Cluster &cluster, flat::NodeId from, net::Address to)
      : cluster_(cluster),
        from_(from),
        to_(to) {}

#define DEFINE_SERDE_SERVICE_METHOD_FULL(svc, name, Name, id, reqtype, rsptype)                    \
  CoTryTask<rsptype> name(const reqtype &req, bool) override {                                     \
    auto *op = route();                                                                            \
    if (!op) co_return makeError(RPCCode::kTimeout, "chaos: link cut or peer down");               \
    co_return co_await op->name(req, net::PeerInfo{fmt::format("mgmtd-{}", from_.toUnderType())}); \
  }
#include "fbs/mgmtd/MgmtdServiceDef.h"

 protected:
  MgmtdOperator *route();

  Cluster &cluster_;
  flat::NodeId from_;
  net::Address to_;
};

// What a mgmtd reaches the others through: a follower asking the primary for routing info
// (RoutingInfoRelay, with getRoutingInfoForRelay). The answers are checked for who gave them.
class PeerStub : public SimStub {
 public:
  using SimStub::SimStub;

  CoTryTask<GetRoutingInfoRsp> getRoutingInfo(const GetRoutingInfoReq &req, bool closeOnTimeout) override;
  CoTryTask<GetRoutingInfoRsp> getRoutingInfoForRelay(const GetRoutingInfoReq &req, bool closeOnTimeout) override;
};

class SimStubFactory : public stubs::IStubFactory<IMgmtdServiceStub> {
 public:
  SimStubFactory(Cluster &cluster, flat::NodeId from)
      : cluster_(cluster),
        from_(from) {}
  std::unique_ptr<IMgmtdServiceStub> create(net::AddressList addrs) override {
    return std::make_unique<PeerStub>(cluster_, from_, addrs.front());
  }

 private:
  Cluster &cluster_;
  flat::NodeId from_;
};

// A real MgmtdClient (primary probing, retries, follower routing info) reaching the mgmtds through
// the router.
struct SimClient {
  String name;
  flat::NodeId id;  // only names the client's links in the router
  std::atomic<bool> busy{false};
  client::MgmtdClient::Config config;
  std::unique_ptr<client::MgmtdClient> client;
  uint64_t refreshes = 0;
  std::map<status_code_t, uint64_t> refreshErrors;

  flat::RoutingInfoVersion held() const {
    auto ri = client->getRoutingInfo();
    return ri && ri->raw() ? ri->raw()->routingInfoVersion : flat::RoutingInfoVersion(0);
  }
};

// Routes like SimStub and checks every routing info answer before the client sees it.
class ClientStub : public SimStub {
 public:
  ClientStub(Cluster &cluster, SimClient &client, net::Address to)
      : SimStub(cluster, client.id, to),
        client_(client) {}

  CoTryTask<GetRoutingInfoRsp> getRoutingInfo(const GetRoutingInfoReq &req, bool closeOnTimeout) override;

 private:
  SimClient &client_;
};

class ClientStubFactory : public stubs::IStubFactory<IMgmtdServiceStub> {
 public:
  ClientStubFactory(Cluster &cluster, SimClient &client)
      : cluster_(cluster),
        client_(client) {}
  std::unique_ptr<IMgmtdServiceStub> create(net::AddressList addrs) override {
    return std::make_unique<ClientStub>(cluster_, client_, addrs.front());
  }

 private:
  Cluster &cluster_;
  SimClient &client_;
};

// Canonical byte form of the chain-related content of a routing info, used to check that a version
// number always identifies the same chains and chain tables.
String chainContent(const flat::RoutingInfo &ri) {
  std::map<flat::ChainId, const flat::ChainInfo *> chains;
  for (const auto &[id, c] : ri.chains) chains[id] = &c;
  std::map<flat::ChainTableId, const flat::RoutingInfo::ChainTableVersionMap *> tables;
  for (const auto &[id, t] : ri.chainTables) tables[id] = &t;
  String out;
  for (const auto &[id, c] : chains) out += serde::serialize(*c);
  for (const auto &[id, t] : tables)
    for (const auto &[v, table] : *t) out += serde::serialize(table);
  return out;
}

String describeChain(const flat::ChainInfo &c) {
  String s = fmt::format("{}@{}[", c.chainId.toUnderType(), c.chainVersion.toUnderType());
  for (const auto &t : c.targets)
    s += fmt::format(" {}:{}", t.targetId.toUnderType(), magic_enum::enum_name(t.publicState));
  return s + " ]";
}

// Rules on one chain's public states (the same rules TestUpdateChain checks on generateNewChain).
String validateChainStates(const flat::ChainInfo &chain) {
  std::map<PS, int> cnt;
  std::map<PS, size_t> lastIdx;
  for (size_t i = 0; i < chain.targets.size(); ++i) {
    ++cnt[chain.targets[i].publicState];
    lastIdx[chain.targets[i].publicState] = i;
  }
  lastIdx.try_emplace(PS::OFFLINE, chain.targets.size());
  lastIdx.try_emplace(PS::WAITING, lastIdx[PS::OFFLINE]);
  lastIdx.try_emplace(PS::SYNCING, lastIdx[PS::WAITING]);
  lastIdx.try_emplace(PS::LASTSRV, lastIdx[PS::SYNCING]);
  lastIdx.try_emplace(PS::SERVING, lastIdx[PS::LASTSRV]);
  if (cnt[PS::SERVING] && cnt[PS::LASTSRV]) return "both SERVING and LASTSRV";
  if (cnt[PS::SYNCING] && cnt[PS::LASTSRV]) return "both SYNCING and LASTSRV";
  if (cnt[PS::SYNCING] > 1) return "more than one SYNCING";
  if (cnt[PS::LASTSRV] > 1) return "more than one LASTSRV";
  if (!cnt[PS::SERVING] && cnt[PS::SYNCING]) return "SYNCING without SERVING";
  if (!cnt[PS::SERVING] && !cnt[PS::LASTSRV]) return "no SERVING or LASTSRV target (data holder lost)";
  if (lastIdx[PS::OFFLINE] < lastIdx[PS::WAITING]) return "WAITING after OFFLINE";
  if (lastIdx[PS::WAITING] < lastIdx[PS::SYNCING]) return "SYNCING after WAITING";
  if (lastIdx[PS::SYNCING] < lastIdx[PS::LASTSRV]) return "LASTSRV after SYNCING";
  if (lastIdx[PS::LASTSRV] < lastIdx[PS::SERVING]) return "SERVING after LASTSRV";
  return "";
}

constexpr uint32_t kBackupChainBase = 600000;

// validateChainStates, except that a backup chain is left empty by the EC resync's FORCE_REMOVE.
String chainStateError(const flat::ChainInfo &chain) {
  if (chain.targets.empty()) return chain.chainId.toUnderType() >= kBackupChainBase ? "" : "no targets";
  return validateChainStates(chain);
}

// Whether `next` is `prev` minus one target, the others unchanged (UpdateChain FORCE_REMOVE).
bool isForceRemove(const flat::ChainInfo &prev, const flat::ChainInfo &next) {
  if (next.targets.size() + 1 != prev.targets.size()) return false;
  size_t j = 0;
  for (size_t i = 0; i < prev.targets.size() && j < next.targets.size(); ++i)
    if (prev.targets[i] == next.targets[j]) ++j;
  return j == next.targets.size();
}

// Whether `next` is what RotateLastSrv with `first` makes of `prev` (updateChain.cc rotateAsFirst):
// next[0] moved to the head as LASTSRV, the others OFFLINE in their order.
bool isRotateAsFirst(const flat::ChainInfo &prev, const flat::ChainInfo &next) {
  auto n = prev.targets.size();
  if (n == 0 || next.targets.size() != n || next.targets[0].publicState != PS::LASTSRV) return false;
  auto first = next.targets[0].targetId;
  size_t j = 1;
  for (const auto &t : prev.targets) {
    if (t.targetId == first) continue;
    if (j >= n || next.targets[j].targetId != t.targetId || next.targets[j].publicState != PS::OFFLINE) return false;
    ++j;
  }
  return j == n;
}

// Public-state transitions generateNewChain can make in one step, over any local state.
bool allowedTransition(PS from, PS to) {
  static const std::map<PS, std::set<PS>> allowed = {
      {PS::OFFLINE, {PS::OFFLINE, PS::WAITING, PS::SYNCING}},
      {PS::WAITING, {PS::OFFLINE, PS::WAITING, PS::SYNCING}},
      {PS::SYNCING, {PS::OFFLINE, PS::SYNCING, PS::WAITING, PS::SERVING}},
      {PS::LASTSRV, {PS::OFFLINE, PS::LASTSRV, PS::SERVING}},
      {PS::SERVING, {PS::OFFLINE, PS::LASTSRV, PS::SERVING}},
  };
  auto it = allowed.find(from);
  return it != allowed.end() && it->second.contains(to);
}

// Whether `next` is what RotateLastSrv makes of `prev` (updateChain.cc rotateLastSrv): the LASTSRV
// head moves to the tail, the new head becomes LASTSRV and every other target OFFLINE. An admin-chosen
// override, so it is exempt from the automatic transition rules.
bool isLastSrvRotation(const flat::ChainInfo &prev, const flat::ChainInfo &next) {
  auto n = prev.targets.size();
  if (n < 2 || next.targets.size() != n || prev.targets[0].publicState != PS::LASTSRV) return false;
  for (size_t i = 0; i < n; ++i) {
    if (next.targets[i].targetId != prev.targets[(i + 1) % n].targetId) return false;
    if (next.targets[i].publicState != (i == 0 ? PS::LASTSRV : PS::OFFLINE)) return false;
  }
  return true;
}

// ---------------------------------------------------------------------------------------------------
// Cluster
// ---------------------------------------------------------------------------------------------------

class Cluster {
 public:
  explicit Cluster(Options opts)
      : opts_(opts),
        rng_(opts.seed),
        store_(std::make_shared<kv::MemKVEngine>()),
        hook_(std::make_shared<CommitHook>()) {
    baseUs_ = UtcClock::now().toMicroseconds();
    hook_->onCommit = [this](uint32_t writer) { return onCommit(writer); };
    for (int i = 0; i < opts_.mgmtds; ++i) addMgmtd(i);
    for (int i = 0; i < opts_.storages; ++i) {
      auto s = std::make_unique<SimStorage>();
      s->id = flat::NodeId(101 + i);
      s->name = fmt::format("storage-{}", s->id.toUnderType());
      storages_.push_back(std::move(s));
    }
    // Chain c has one target on each storage node: target id = c * 100 + storage index.
    for (int c = 1; c <= opts_.chains; ++c)
      for (int i = 0; i < opts_.storages; ++i)
        storages_[i]->targets.push_back(
            StorageTarget{flat::TargetId(c * 100 + i), flat::ChainId(c), LS::UPTODATE, 0, 0});
    // EC chain 500 + k has one target, 50000 + k, spread over the storage nodes.
    for (int k = 1; k <= opts_.ecChains; ++k) {
      StorageTarget t{flat::TargetId(50000 + k), flat::ChainId(500 + k), LS::UPTODATE, 0, 0};
      t.kind = StorageTarget::kEc;
      storages_[(k - 1) % storages_.size()]->targets.push_back(t);
    }
    admin_ = std::make_unique<SimAdmin>();
    admin_->name = "admin";
    ec_ = std::make_unique<SimEcWorker>();
    ec_->name = "ec_worker";
    relayProbe_.name = "relay-probe";
    std::vector<net::Address> mgmtdAddrs;
    for (auto &m : mgmtds_) mgmtdAddrs.push_back(m->addr);
    for (int i = 0; i < opts_.clients; ++i) {
      auto c = std::make_unique<SimClient>();
      c->name = fmt::format("client-{}", i);
      c->id = flat::NodeId(1001 + i);
      c->config.set_mgmtd_server_addresses(mgmtdAddrs);
      c->config.set_enable_auto_refresh(false);
      c->config.set_enable_auto_heartbeat(false);
      c->config.set_enable_auto_extend_client_session(false);
      c->config.set_routing_info_relay_timeout(kRelayTimeout);
      c->client = std::make_unique<client::MgmtdClient>(String(kClusterId),
                                                        std::make_unique<ClientStubFactory>(*this, *c),
                                                        c->config);
      // The real cooldown (5 minutes) would outlast the run: after one failed attempt a client would
      // never ask a follower again.
      c->client->setRoutingInfoRelayCooldownForTest(20_ms);
      clients_.push_back(std::move(c));
    }
  }

  ~Cluster() {
    drain();
    for (auto &c : clients_) folly::coro::blockingWait(c->client->stop());
    for (auto &m : mgmtds_) kill(*m);
  }

  // Bootstrap: mgmtd 0 becomes primary and installs the chains.
  void setup() {
    for (auto &m : mgmtds_) start(*m);
    auto &m0 = *mgmtds_[0];
    testing::MgmtdTestHelper helper(*m0.op);
    folly::coro::blockingWait(helper.extendLease());
    auto res = folly::coro::blockingWait(helper.setRoutingInfo([&](flat::RoutingInfo &ri) {
      for (auto &s : storages_) {
        flat::NodeInfo node;
        node.app.nodeId = s->id;
        node.app.hostname = s->name;
        node.type = flat::NodeType::STORAGE;
        node.status = flat::NodeStatus::HEARTBEAT_CONNECTING;
        ri.nodes[s->id] = node;
      }
      // All mgmtds are registered, as in a deployed cluster, so followers can heartbeat the primary
      // and clients learn them from the routing info.
      for (auto &m : mgmtds_) {
        flat::NodeInfo node;
        node.app = m->env->appInfo();
        node.type = flat::NodeType::MGMTD;
        node.status = flat::NodeStatus::HEARTBEAT_CONNECTING;
        ri.nodes.try_emplace(m->id, node);
      }
      flat::ChainTable table, ecTable;
      table.chainTableId = flat::ChainTableId(1);
      table.chainTableVersion = flat::ChainTableVersion(1);
      ecTable.chainTableId = flat::ChainTableId(2);
      ecTable.chainTableVersion = flat::ChainTableVersion(1);
      std::vector<int> chainIds;
      for (int c = 1; c <= opts_.chains; ++c) chainIds.push_back(c);
      for (int k = 1; k <= opts_.ecChains; ++k) chainIds.push_back(500 + k);
      for (int c : chainIds) {
        flat::ChainInfo chain;
        chain.chainId = flat::ChainId(c);
        chain.chainVersion = flat::ChainVersion(1);
        for (auto &s : storages_) {
          for (auto &t : s->targets) {
            if (t.chainId != chain.chainId) continue;
            flat::ChainTargetInfo cti;
            cti.targetId = t.id;
            cti.publicState = PS::SERVING;
            chain.targets.push_back(cti);
            flat::TargetInfo ti;
            ti.targetId = t.id;
            ti.chainId = chain.chainId;
            ti.nodeId = s->id;
            ti.publicState = PS::SERVING;
            ti.localState = LS::OFFLINE;
            ri.targets[t.id] = ti;
          }
        }
        ri.chains[chain.chainId] = chain;
        (c < 500 ? table : ecTable).chains.push_back(chain.chainId);
      }
      ri.chainTables[table.chainTableId][table.chainTableVersion] = table;
      if (!ecTable.chains.empty()) ri.chainTables[ecTable.chainTableId][ecTable.chainTableVersion] = ecTable;
    }));
    XLOGF_IF(FATAL, res.hasError(), "chaos setup failed: {}", res.error());
    for (auto &m : mgmtds_) m->kv->faults().clear();
    for (auto &c : clients_) folly::coro::blockingWait(c->client->start(&executor_.randomPick(), false));
  }

  void run() {
    setup();
    for (step_ = 0; step_ < opts_.steps; ++step_) {
      chaosStep();
    }
    drain();
    // The routing profile is where the checks on follower answers must not run on nothing.
    if (opts_.profile == Profile::Routing && followerAnswers_ == 0)
      violate("no follower mgmtd answered a routing info request in the routing profile");
    // The window the fix is about: a follower whose slot had expired while a single primary existed
    // must be asked and must answer; the arm without the stored-lease read answers none of them, which
    // this catches at any length. A longer run (raising MGMTD_CHAOS_STEPS to 800) also has
    // to reach the window at all: fewer than 50 such requests prove nothing and an inconclusive run is
    // not a pass, but a short smoke run does not claim the window.
    if (opts_.profile == Profile::Routing || opts_.profile == Profile::Failover) {
      if (staleSlotAsked_ >= 50 && staleSlotAnswered_ == 0) {
        violate(
            "no client got routing info from a follower whose lease slot was expired while a single primary existed");
      }
      // Only the routing profile is built to reach the window densely (hundreds of requests per
      // seed); the failover profile gets there in passing, around 50 times, so a floor would be
      // decided by the seed.
      if (opts_.profile == Profile::Routing && opts_.steps >= 800 && staleSlotAsked_ < 50) {
        violate(fmt::format("window not covered: {} requests to a follower whose slot had expired, want 50",
                            staleSlotAsked_.load()));
      }
    }
    heal();
    report();
  }

  const std::vector<Violation> &violations() const { return violations_; }

  // Called by SimStub.
  MgmtdOperator *route(flat::NodeId from, const net::Address &to) {
    auto *m = routeTo(from, to);
    return m ? m->op.get() : nullptr;
  }

  // Called by PeerStub and ClientStub: a GetRoutingInfo (or with `forRelay` a GetRoutingInfoForRelay)
  // through the router. A mgmtd that does not trust itself primary answers as a follower, which is
  // only allowed for GetRoutingInfo requests that say so and carry a version, and only with what a
  // primary served before.
  CoTryTask<GetRoutingInfoRsp> routeGetRoutingInfo(flat::NodeId from,
                                                   const net::Address &to,
                                                   const GetRoutingInfoReq &req,
                                                   bool forRelay = false) {
    auto *m = routeTo(from, to);
    if (!m) co_return makeError(RPCCode::kTimeout, "chaos: link cut or peer down");
    // Whether `m` trusts itself primary is known for the whole request if nothing that can change it
    // started meanwhile (the epoch) or was under way (an ExtendLease round, read after the epoch),
    // and it was the same before and after. Otherwise the answer is not attributed.
    auto epoch = trustEpoch_.load();
    bool extending = m->extendingLease > 0;
    bool primary = co_await trustsSelfPrimary(*m);
    // The window this check is about: a single primary exists, `m` is not it, and its own lease slot
    // exists but has expired, so it can neither trust it nor (before the fix) read the store. Taken
    // before the request, as the node sees it while it runs.
    bool staleSlot = false;
    // The window before that one, which reads the store as well: the slot has not expired, but the
    // node's clock no longer trusts it. Only counted: it is short, and a request in it is answered
    // only when the stored lease is newer than the slot (the node's ExtendLease is behind).
    bool untrustedSlot = false;
    if (!forRelay && req.allowFollower && req.routingInfoVersion != 0) {
      auto single = singlePrimaryId_.load();
      if (single != 0 && m->id.toUnderType() != single) {
        auto slot = testing::MgmtdTestHelper(*m->op).getState().loadLease();
        auto now = nodeNow(*m);
        staleSlot = slot->lease.has_value() && slot->lease->leaseEnd <= now;
        if (staleSlot) ++staleSlotAsked_;
        untrustedSlot = slot->lease.has_value() && !staleSlot && !slot->bootstrapping &&
                        now + suspiciousInterval() >= slot->lease->leaseEnd;
        if (untrustedSlot) ++untrustedSlotAsked_;
      }
    }
    auto peer = net::PeerInfo{fmt::format("mgmtd-{}", from.toUnderType())};
    auto res = co_await (forRelay ? m->op->getRoutingInfoForRelay(req, peer) : m->op->getRoutingInfo(req, peer));
    bool known = primary == co_await trustsSelfPrimary(*m) && !extending && epoch == trustEpoch_.load();
    if (staleSlot) {
      if (res.hasError())
        ++staleSlotRefused_;
      else if (known && !primary)
        ++staleSlotAnswered_;
    }
    if (untrustedSlot && !res.hasError() && known && !primary) ++untrustedSlotAnswered_;
    if (known && !primary && !forRelay && req.allowFollower && req.routingInfoVersion != 0) ++followerAsked_;
    if (res.hasError()) co_return res;
    if (!known || primary) {
      if (res->info) {
        std::scoped_lock lock(servedMu_);
        primaryServed_.insert(res->info->routingInfoVersion);
      }
      co_return res;
    }

    ++followerAnswers_;
    auto who = fmt::format("follower mgmtd {} answered node {}", m->id.toUnderType(), from.toUnderType());
    if (forRelay || !req.allowFollower || req.routingInfoVersion == 0)
      violate(fmt::format("{} a {} for v{} {} allowFollower",
                          who,
                          forRelay ? "GetRoutingInfoForRelay" : "GetRoutingInfo",
                          req.routingInfoVersion.toUnderType(),
                          req.allowFollower ? "with" : "without"));
    if (res->info) {
      auto v = res->info->routingInfoVersion;
      if (v <= req.routingInfoVersion)
        violate(fmt::format("{} v{}, not newer than the v{} of the request",
                            who,
                            v.toUnderType(),
                            req.routingInfoVersion.toUnderType()));
      bool served = false;
      {
        std::scoped_lock lock(servedMu_);
        served = primaryServed_.contains(v);
      }
      if (!served) violate(fmt::format("{} v{}, which no primary served", who, v.toUnderType()));
      auto txn = store_->createReadWriteTransaction();
      auto stored = co_await MgmtdStore().loadRoutingInfoVersion(*txn);
      if (stored && v > *stored)
        violate(fmt::format("{} v{}, ahead of the stored v{}", who, v.toUnderType(), stored->toUnderType()));
    }
    co_return res;
  }

  // Called by PeerStub: whether the full routing info `follower` fetches gets lost on the way.
  bool dropsFullFetch(flat::NodeId follower) const {
    auto idx = follower.toUnderType() - 1;
    return idx < mgmtds_.size() && mgmtds_[idx]->dropFullFetch;
  }

  // Called by ClientStub with a routing info answer before the client sees it; returns what the client
  // gets. `sentAt` is when the request left the client.
  CoTryTask<GetRoutingInfoRsp> checkClientAnswer(SimClient &c,
                                                 const GetRoutingInfoReq &req,
                                                 const net::Address &to,
                                                 SteadyTime sentAt,
                                                 Result<GetRoutingInfoRsp> res) {
    size_t idx = 0;
    while (idx < mgmtds_.size() && mgmtds_[idx]->addr != to) ++idx;
    if (res.hasError()) {
      if (res.error().code() == MgmtdCode::kInvalidRoutingInfoVersion) {
        // Only a mgmtd answering as primary checks the version: it is behind what this client holds,
        // which is only possible while two mgmtds trust themselves as primary.
        ++staleAnswers_;
        if (!opts_.wildSkew)
          violate(fmt::format("{} holds v{} but mgmtd {} answered as primary with an older version: {}",
                              c.name,
                              req.routingInfoVersion.toUnderType(),
                              idx + 1,
                              res.error().message()));
      }
      co_return res;
    }
    ++clientAnswers_;
    auto held = c.held();
    flat::RoutingInfoVersion effective = held;
    if (res->info) {
      auto v = res->info->routingInfoVersion;
      if (v < held) {
        // MgmtdClient treats a rollback as fatal; report it and keep the client alive. Under wild skew a
        // deposed primary that still trusts its lease can answer this, which is only counted.
        ++rollbackAnswers_;
        if (!opts_.wildSkew)
          violate(fmt::format("{} holds v{} but got v{} from mgmtd {} (client would crash)",
                              c.name,
                              held.toUnderType(),
                              v.toUnderType(),
                              idx + 1));
        co_return makeError(RPCCode::kTimeout, "chaos: rollback answer dropped");
      }
      checkContent(c.name, *res->info, idx);
      effective = v;
    }
    checkStaleness(c.name, effective, idx, sentAt);
    co_return res;
  }

 private:
  // ---- randomness ----
  uint64_t rand(uint64_t n) { return std::uniform_int_distribution<uint64_t>(0, n - 1)(rng_); }
  template <size_t N>
  int pickWeighted(const std::array<uint32_t, N> &weights) {
    uint64_t total = 0;
    for (auto w : weights) total += w;
    auto x = rand(total);
    for (size_t i = 0; i < N; ++i) {
      if (x < weights[i]) return i;
      x -= weights[i];
    }
    return N - 1;
  }
  bool chance(uint32_t permille) { return rand(1000) < permille; }

  // ---- time ----
  UtcTime globalNow() const { return UtcTime::fromMicroseconds(baseUs_ + virtualUs_.load()); }
  UtcTime nodeNow(const SimMgmtd &m) const {
    return UtcTime::fromMicroseconds(globalNow().toMicroseconds() + m.skewUs);
  }
  int64_t maxSkewUs() const { return opts_.wildSkew ? 2 * leaseLength().count() : suspiciousInterval().count() / 4; }
  static std::chrono::microseconds leaseLength() { return 10s; }
  static std::chrono::microseconds suspiciousInterval() { return 3s; }
  static constexpr auto kStalenessSlack = 500ms;
  // Follower routing info: the RPCs are in process and never time out, any value > 0 turns it on.
  static constexpr auto kRelayTimeout = 2_s;
  static constexpr flat::NodeId kRelayProbeId{4001};  // only names the probe's requests in the router

  // ---- primary memory samples, taken at every step ----
  struct PrimarySample {
    SteadyTime time;
    size_t primary;
    flat::RoutingInfoVersion version;
  };

  // The latest sample taken no later than `t`.
  std::optional<PrimarySample> primaryVersionAt(SteadyTime t) {
    std::scoped_lock lock(sampleMu_);
    std::optional<PrimarySample> found;
    for (const auto &s : primarySamples_) {
      if (s.time > t) break;
      found = s;
    }
    return found;
  }

  // Staleness: an accepted answer can't be older than what the primary had in memory before the
  // request (with slack for the sampling), whoever gave it: the primary answers from its memory, a
  // follower only what the primary confirmed after the request arrived.
  void checkStaleness(const String &who, flat::RoutingInfoVersion accepted, size_t from, SteadyTime sentAt) {
    if (opts_.wildSkew) return;
    auto floor = primaryVersionAt(sentAt - kStalenessSlack);
    if (floor && accepted < floor->version)
      violate(fmt::format("{} accepted v{} from mgmtd {}, but primary mgmtd {} had v{} {}ms before the request",
                          who,
                          accepted.toUnderType(),
                          from + 1,
                          floor->primary + 1,
                          floor->version.toUnderType(),
                          std::chrono::duration_cast<std::chrono::milliseconds>(sentAt - floor->time).count()));
  }

  // ---- routing ----
  SimMgmtd *routeTo(flat::NodeId from, const net::Address &to) {
    std::scoped_lock lock(linkMu_);
    for (auto &m : mgmtds_) {
      if (m->addr != to) continue;
      if (!m->alive() || cutLinks_.contains({from, m->id}) || cutLinks_.contains({m->id, from})) return nullptr;
      return m.get();
    }
    return nullptr;
  }

  CoTask<bool> trustsSelfPrimary(SimMgmtd &m) {
    auto lease = co_await testing::MgmtdTestHelper(*m.op).getState().currentLease(nodeNow(m));
    co_return lease && lease->primary.nodeId == m.id;
  }

  // ---- mgmtd lifecycle ----
  void addMgmtd(int idx) {
    auto m = std::make_unique<SimMgmtd>();
    m->id = flat::NodeId(idx + 1);
    m->addr = net::Address::fromString(fmt::format("127.0.0.1:{}", 19000 + idx));
    auto &cfg = m->config;
    cfg.set_lease_length(Duration(leaseLength()));
    cfg.set_extend_lease_interval(2_s);
    cfg.set_suspicious_lease_interval(Duration(suspiciousInterval()));
    cfg.set_heartbeat_timestamp_valid_window(Duration(std::chrono::microseconds(4 * leaseLength())));
    cfg.set_allow_heartbeat_from_unregistered(false);
    cfg.set_heartbeat_fail_interval(150_ms);
    cfg.set_bootstrapping_length(100_ms);
    cfg.set_new_chain_bootstrap_interval(100_ms);
    cfg.set_retry_times_on_txn_errors(opts_.txnRetries);
    cfg.set_force_refresh_routinginfo_cache_max_age(0_s);
    cfg.set_routing_info_relay_upstream_timeout(kRelayTimeout);
    // Harness self-check: MGMTD_CHAOS_NO_LEASE_FENCE=1 removes the lease check on writes, which
    // must make the checkers fire.
    if (envOr("MGMTD_CHAOS_NO_LEASE_FENCE", 0)) cfg.set_validate_lease_on_write(false);

    flat::AppInfo info;
    info.nodeId = m->id;
    info.clusterId = String(kClusterId);
    info.hostname = fmt::format("mgmtd-{}", m->id.toUnderType());
    info.pid = 1000 + idx;
    flat::ServiceGroupInfo sgi;
    sgi.services.insert("Mgmtd");
    sgi.endpoints.push_back(m->addr);
    info.serviceGroups.push_back(std::move(sgi));

    m->kv = std::make_shared<ChaosKVEngine>(store_, opts_.seed * 1000 + idx, m->id.toUnderType(), hook_);
    m->env = std::make_shared<core::ServerEnv>();
    m->env->setAppInfo(info);
    m->env->setKvEngine(m->kv);
    m->env->setBackgroundExecutor(&executor_);
    m->env->setMgmtdStubFactory(std::make_shared<SimStubFactory>(*this, m->id));
    auto *raw = m.get();
    m->env->setUtcTimeGenerator([this, raw] { return nodeNow(*raw); });
    mgmtds_.push_back(std::move(m));
  }

  void start(SimMgmtd &m) {
    m.op = std::make_unique<MgmtdOperator>(m.env, m.config);
    m.lastChainsUpdateTs = SteadyTime{};
    // Harness self-check: MGMTD_CHAOS_RELAY_REUSE_INFLIGHT=1 lets a follower answer from a
    // confirmation that started before the request arrived, which must make the staleness check fire.
    if (envOr("MGMTD_CHAOS_RELAY_REUSE_INFLIGHT", 0))
      testing::MgmtdTestHelper(*m.op).getState().routingInfoRelay_.acceptEarlierRoundForTest(true);
    // The lease read cache is timed by the state clock, which is virtual here: the real 0.5-1s TTL
    // would be 90-300 virtual seconds. Reading the store every round is what these runs check.
    testing::MgmtdTestHelper(*m.op).getState().routingInfoRelay_.setLeaseReadCacheForTest(0_s, 0_s);
    // Legacy mode: MGMTD_CHAOS_DISABLE_FDB_READ=1 makes every node skip stored-lease reads --
    // a follower whose slot is not trusted never reads the store -- on the same build, so the same
    // seeds must report staleSlotAsked_ >= 50 and staleSlotAnswered_ == 0 (the fixed path needs
    // answered >= 1).
    if (envOr("MGMTD_CHAOS_DISABLE_FDB_READ", 0))
      testing::MgmtdTestHelper(*m.op).getState().routingInfoRelay_.setFdbReadDisabledForTest(true);
  }

  void kill(SimMgmtd &m) {
    if (!m.op) return;
    folly::coro::blockingWait(m.op->stop());
    m.op.reset();
  }

  // ---- in-flight actions ----
  void launch(String name, CoTask<void> task) {
    auto fut = std::move(task).scheduleOn(&executor_.randomPick()).start();
    inflight_.push_back({std::move(name), std::move(fut)});
  }

  // Launches `task` unless the previous one guarded by `busy` is still running.
  void launchExclusive(String name, std::atomic<bool> &busy, CoTask<void> task) {
    if (busy.exchange(true)) return;
    launch(std::move(name), [](std::atomic<bool> &busy, CoTask<void> task) -> CoTask<void> {
      auto guard = folly::makeGuard([&] { busy = false; });
      co_await std::move(task);
    }(busy, std::move(task)));
  }

  void drain() {
    for (auto &[name, fut] : inflight_) {
      bool done = std::move(fut).wait(60s);
      if (!done) {
        XLOGF(FATAL, "chaos seed {} step {}: action '{}' stuck for 60s (deadlock?)", opts_.seed, step_.load(), name);
      }
    }
    inflight_.clear();
  }

  // ---- violations ----
  void violate(String what) {
    std::scoped_lock lock(violationMu_);
    XLOGF(ERR, "chaos seed {} step {}: VIOLATION {}", opts_.seed, step_.load(), what);
    if (!dumpedCommits_) {
      dumpedCommits_ = true;
      for (const auto &e : recentCommits_) XLOGF(ERR, "chaos seed {}   recent {}", opts_.seed, e);
      XLOGF(ERR, "chaos seed {}   latest {}", opts_.seed, currentCommit_);
    }
    if (violations_.size() < 50) violations_.push_back({step_, std::move(what)});
  }

  // ---- per-commit checks ----
  CoTask<void> onCommit(uint32_t writer) {
    ++commits_;
    auto txn = store_->createReadWriteTransaction();
    MgmtdStore store;
    auto chains = co_await store.loadAllChains(*txn);
    auto version = co_await store.loadRoutingInfoVersion(*txn);
    String event = fmt::format("step {} commit by mgmtd {}:", step_.load(), writer);
    if (auto lease = co_await store.loadMgmtdLeaseInfo(*txn); lease && *lease) {
      auto epoch = std::make_pair((*lease)->primary.nodeId, (*lease)->leaseStart);
      if (epoch != lastLeaseEpoch_) {
        ++leaseEpochs_;
        lastLeaseEpoch_ = epoch;
      }
      event += fmt::format(" storedLease={}@{}..{}",
                           (*lease)->primary.nodeId.toUnderType(),
                           (*lease)->leaseStart.toMicroseconds() - baseUs_,
                           (*lease)->leaseEnd.toMicroseconds() - baseUs_);
    }
    if (writer >= 1 && writer <= mgmtds_.size() && mgmtds_[writer - 1]->alive()) {
      auto &w = *mgmtds_[writer - 1];
      testing::MgmtdTestHelper h(*w.op);
      auto ml = h.getState().loadLease();
      if (ml->lease)
        event += fmt::format(" writerLease={}@{}{} writerMemV={} writerNow={}",
                             ml->lease->primary.nodeId.toUnderType(),
                             ml->lease->leaseStart.toMicroseconds() - baseUs_,
                             ml->bootstrapping ? "(bootstrapping)" : "",
                             h.getState().loadData()->routingInfo.routingInfoVersion.toUnderType(),
                             nodeNow(w).toMicroseconds() - baseUs_);
    }
    if (version) event += fmt::format(" storedV={}", version->toUnderType());
    {
      std::scoped_lock lock(violationMu_);
      currentCommit_ = event;
    }
    if (!chains || !version) {
      violate(fmt::format("checker failed to read store after commit by {}", writer));
      co_return;
    }
    if (*version < lastStoredVersion_) {
      violate(fmt::format("stored routing info version went back {} -> {} (commit by mgmtd {})",
                          lastStoredVersion_.toUnderType(),
                          version->toUnderType(),
                          writer));
    }
    lastStoredVersion_ = *version;
    // A persisted disable is only replaced by a newer one (or a newer enable): the stored timestamp of
    // a target never goes back.
    if (auto targets = co_await store.loadTargetsFrom(*txn, flat::TargetId(0)); targets) {
      for (const auto &ti : *targets) {
        auto &last = lastStoredDisable_[ti.targetId];
        if (ti.disabledTimestamp < last)
          violate(fmt::format("stored disable timestamp of target {} went back {} -> {} (commit by mgmtd {})",
                              ti.targetId.toUnderType(),
                              last.toMicroseconds() - baseUs_,
                              ti.disabledTimestamp.toMicroseconds() - baseUs_,
                              writer));
        last = std::max(last, ti.disabledTimestamp);
      }
    }
    // A stored chain table version is written once.
    if (auto tables = co_await store.loadAllChainTables(*txn); tables) {
      for (const auto &t : *tables) {
        auto content = serde::serialize(t);
        auto [it, inserted] =
            storedTables_.try_emplace(std::make_pair(t.chainTableId.toUnderType(), t.chainTableVersion.toUnderType()),
                                      content);
        if (!inserted && it->second != content)
          violate(fmt::format("stored chain table {} v{} was rewritten (commit by mgmtd {})",
                              t.chainTableId.toUnderType(),
                              t.chainTableVersion.toUnderType(),
                              writer));
      }
    }
    std::map<flat::TargetId, flat::ChainId> owner;
    for (const auto &chain : *chains)
      for (const auto &t : chain.targets)
        if (auto [it, inserted] = owner.try_emplace(t.targetId, chain.chainId); !inserted)
          violate(fmt::format("stored target {} is in chains {} and {} (commit by mgmtd {})",
                              t.targetId.toUnderType(),
                              it->second.toUnderType(),
                              chain.chainId.toUnderType(),
                              writer));
    for (const auto &chain : *chains) {
      if (auto err = chainStateError(chain); !err.empty())
        violate(fmt::format("stored chain {} invalid: {} (commit by mgmtd {})", describeChain(chain), err, writer));
      auto it = lastStoredChains_.find(chain.chainId);
      if (it != lastStoredChains_.end() && it->second.chainVersion != chain.chainVersion) {
        const auto &prev = it->second;
        if (chain.chainVersion < prev.chainVersion)
          violate(fmt::format("stored chain version went back: {} -> {} (commit by mgmtd {})",
                              describeChain(prev),
                              describeChain(chain),
                              writer));
        if (rotatingChain_ == chain.chainId.toUnderType() && isLastSrvRotation(prev, chain)) {
          ++adminRotations_;
          lastStoredChains_[chain.chainId] = chain;
          event += " rotated " + describeChain(chain);
          continue;
        }
        // The EC worker's RotateLastSrv with first: an admin-chosen head, exempt from the automatic
        // transition rules.
        bool ecOp = ecOpChain_ == chain.chainId.toUnderType();
        if (ecOp && isRotateAsFirst(prev, chain)) {
          ++ecRotations_;
          lastStoredChains_[chain.chainId] = chain;
          event += " ec-rotated " + describeChain(chain);
          continue;
        }
        bool forceRemove = ecOp && isForceRemove(prev, chain);
        if (forceRemove) ++forceRemoves_;
        bool prevHasServing = false;
        std::map<flat::TargetId, PS> prevPs;
        for (const auto &t : prev.targets) {
          prevPs[t.targetId] = t.publicState;
          prevHasServing |= t.publicState == PS::SERVING;
        }
        // Membership changes come only from UpdateChain REMOVE (an OFFLINE target), ADD and FORCE_ADD
        // (a target joining OFFLINE), and the EC worker's FORCE_REMOVE (any state).
        for (const auto &[tid, ps] : prevPs) {
          bool kept =
              std::any_of(chain.targets.begin(), chain.targets.end(), [&](auto &t) { return t.targetId == tid; });
          if (!kept && ps != PS::OFFLINE && !forceRemove)
            violate(fmt::format("stored target {} left its chain while {}: {} -> {} (commit by mgmtd {})",
                                tid.toUnderType(),
                                magic_enum::enum_name(ps),
                                describeChain(prev),
                                describeChain(chain),
                                writer));
          if (!kept) ++targetsRemoved_;
        }
        for (const auto &t : chain.targets) {
          auto p = prevPs.find(t.targetId);
          if (p == prevPs.end()) {
            ++targetsAdded_;
            if (t.publicState != PS::OFFLINE)
              violate(fmt::format("stored target {} joined its chain as {}: {} -> {} (commit by mgmtd {})",
                                  t.targetId.toUnderType(),
                                  magic_enum::enum_name(t.publicState),
                                  describeChain(prev),
                                  describeChain(chain),
                                  writer));
            continue;
          }
          if (!allowedTransition(p->second, t.publicState))
            violate(fmt::format("stored target {} jumped {} -> {}: {} -> {} (commit by mgmtd {})",
                                t.targetId.toUnderType(),
                                magic_enum::enum_name(p->second),
                                magic_enum::enum_name(t.publicState),
                                describeChain(prev),
                                describeChain(chain),
                                writer));
          if (p->second == PS::SYNCING && t.publicState == PS::SERVING && !prevHasServing)
            violate(fmt::format("stored target {} finished SYNCING with no SERVING source: {} -> {}",
                                t.targetId.toUnderType(),
                                describeChain(prev),
                                describeChain(chain)));
        }
      }
      if (auto it2 = lastStoredChains_.find(chain.chainId);
          it2 == lastStoredChains_.end() || it2->second.chainVersion != chain.chainVersion)
        event += " " + describeChain(chain);
      lastStoredChains_[chain.chainId] = chain;
    }
    {
      std::scoped_lock lock(violationMu_);
      recentCommits_.push_back(std::move(event));
      if (recentCommits_.size() > 40) recentCommits_.pop_front();
    }
  }

  // ---- observation checks ----
  void observe(Observer &o, std::shared_ptr<flat::RoutingInfo> info, size_t from) {
    if (!info) return;
    auto v = info->routingInfoVersion;
    if (v < o.version) {
      violate(fmt::format("{} saw routing info version go back {} -> {} (from mgmtd {})",
                          o.name,
                          o.version.toUnderType(),
                          v.toUnderType(),
                          from + 1));
      return;
    }
    checkContent(o.name, *info, from);
    o.version = v;
    o.info = std::move(info);
  }

  void checkContent(const String &who, const flat::RoutingInfo &info, size_t from) {
    auto v = info.routingInfoVersion;
    if (auto r = testing::MgmtdTestHelper::checkDataIntegrity(info,
                                                              /*uniformReplicaCount=*/false,
                                                              /*allowEmptyChains=*/true);
        r.hasError())
      violate(fmt::format("{} got corrupted routing info v{}: {}", who, v.toUnderType(), r.error().message()));
    for (const auto &[id, chain] : info.chains)
      if (auto err = chainStateError(chain); !err.empty())
        violate(fmt::format("{} got invalid chain {} in v{}: {}", who, describeChain(chain), v.toUnderType(), err));
    std::scoped_lock lock(contentMu_);
    auto content = chainContent(info);
    auto [it, inserted] = contentByVersion_.try_emplace(v, content, from);
    if (!inserted && it->second.first != content)
      violate(fmt::format("routing info v{} has different chains when served by mgmtd {} and mgmtd {}",
                          v.toUnderType(),
                          it->second.second + 1,
                          from + 1));
  }

  // Every config a node is handed for one version must have the same content.
  void observeConfig(const String &who, const flat::ConfigInfo &cfg) {
    std::scoped_lock lock(configMu_);
    auto [it, inserted] = configByVersion_.try_emplace(cfg.configVersion, cfg.content, who);
    if (!inserted && it->second.first != cfg.content)
      violate(fmt::format("STORAGE config v{} has content '{}' ({}) and '{}' ({})",
                          cfg.configVersion.toUnderType(),
                          it->second.first,
                          it->second.second,
                          cfg.content,
                          who));
  }

  // ---- admin writes ----
  // One admin write to the mgmtd the admin believes is primary; the router may drop it.
  template <typename Rsp, typename Tool>
  CoTryTask<Rsp> toolCall(Tool &tool, std::string_view op, auto &&call) {
    size_t idx = pickMgmtdFor(tool);
    auto *m = route(tool.id, mgmtds_[idx]->addr);
    Result<Rsp> res = makeError(RPCCode::kTimeout, "chaos: link cut or peer down");
    if (m) res = co_await call(*m);
    auto &st = tool.stats[String(op)];
    if (res) {
      ++st.first;
    } else {
      ++st.second;
      learnPrimary(tool, res.error());
    }
    co_return res;
  }
  template <typename Rsp>
  CoTryTask<Rsp> adminCall(std::string_view op, auto &&call) {
    co_return co_await toolCall<Rsp>(*admin_, op, call);
  }
  template <typename Rsp>
  CoTryTask<Rsp> ecCall(std::string_view op, auto &&call) {
    co_return co_await toolCall<Rsp>(*ec_, op, call);
  }

  CoTask<void> doAdmin(int which) {
    auto &a = *admin_;
    auto user = flat::UserInfo{};
    auto n = ++a.seq;
    switch (which) {
      case 0: {
        AdminWrite w{fmt::format("cfg-{}", n)};
        auto res = co_await adminCall<SetConfigRsp>("setConfig", [&](MgmtdOperator &op) {
          return op.setConfig(SetConfigReq::create(String(kClusterId), flat::NodeType::STORAGE, w.value, "", user),
                              net::PeerInfo{"admin"});
        });
        if (res) {
          w.acked = true;
          w.version = res->configVersion;
          for (auto it = a.configWrites.rbegin(); it != a.configWrites.rend(); ++it)
            if (it->acked) {
              if (it->version >= w.version)
                violate(fmt::format("setConfig acked v{} after an earlier setConfig was acked with v{}",
                                    w.version.toUnderType(),
                                    it->version.toUnderType()));
              break;
            }
          observeConfig(fmt::format("setConfig #{} ack", n), flat::ConfigInfo::create(w.version, w.value, ""));
        }
        a.configWrites.push_back(std::move(w));
        break;
      }
      case 1: {
        AdminWrite w{fmt::format("u-{}", n)};
        auto res = co_await adminCall<SetUniversalTagsRsp>("setUniversalTags", [&](MgmtdOperator &op) {
          return op.setUniversalTags(
              SetUniversalTagsReq::create(String(kClusterId),
                                          String(kChaosUniversalId),
                                          std::vector<flat::TagPair>{flat::TagPair(String(kChaosTagKey), w.value)},
                                          flat::SetTagMode::REPLACE,
                                          user),
              net::PeerInfo{"admin"});
        });
        w.acked = res.hasValue();
        a.universalTagWrites.push_back(std::move(w));
        break;
      }
      case 2: {
        auto nodeId = storages_[rand(storages_.size())]->id;
        AdminWrite w{fmt::format("n-{}", n)};
        auto res = co_await adminCall<SetNodeTagsRsp>("setNodeTags", [&](MgmtdOperator &op) {
          return op.setNodeTags(
              SetNodeTagsReq::create(String(kClusterId),
                                     nodeId,
                                     std::vector<flat::TagPair>{flat::TagPair(String(kChaosTagKey), w.value)},
                                     flat::SetTagMode::REPLACE,
                                     user),
              net::PeerInfo{"admin"});
        });
        w.acked = res.hasValue();
        a.nodeTagWrites[nodeId].push_back(std::move(w));
        break;
      }
      case 3: {
        auto chainId = flat::ChainId(1 + rand(opts_.chains));
        rotatingChain_ = chainId.toUnderType();
        co_await adminCall<RotateLastSrvRsp>("rotateLastSrv", [&](MgmtdOperator &op) {
          return op.rotateLastSrv(RotateLastSrvReq::create(String(kClusterId), chainId, user, std::nullopt),
                                  net::PeerInfo{"admin"});
        });
        rotatingChain_ = 0;
        break;
      }
      default: {
        auto &st = *storages_[rand(storages_.size())];
        auto tid = st.targets[rand(st.targets.size())].id;
        auto ts = globalNow();
        co_await adminCall<DisableTargetRsp>("disableTarget", [&](MgmtdOperator &op) {
          return op.disableTarget(DisableTargetReq::create(String(kClusterId), user, tid, ts), net::PeerInfo{"admin"});
        });
        break;
      }
    }
  }

  // One admin step of the replacement in progress. REMOVE and ADD are retried until they succeed or
  // are found already applied (an error leaves the outcome unknown).
  CoTask<void> doReplacementStep() {
    auto &r = *admin_->replacement;
    auto user = flat::UserInfo{};
    if (r.phase == Replacement::kRemove) {
      auto res = co_await adminCall<UpdateChainRsp>("updateChain.remove", [&](MgmtdOperator &op) {
        return op.updateChain(
            UpdateChainReq::create(String(kClusterId), user, r.chainId, r.oldId, UpdateChainReq::Mode::REMOVE),
            net::PeerInfo{"admin"});
      });
      if (res || res.error().code() == MgmtdCode::kTargetNotFound) {
        r.phase = Replacement::kSwap;
      } else if (++r.attempts > 8) {
        r.phase = Replacement::kDone;  // never went OFFLINE in time: give up, the disk came back
      }
    } else if (r.phase == Replacement::kAdd) {
      auto res = co_await adminCall<UpdateChainRsp>("updateChain.add", [&](MgmtdOperator &op) {
        return op.updateChain(
            UpdateChainReq::create(String(kClusterId), user, r.chainId, r.newId, UpdateChainReq::Mode::ADD),
            net::PeerInfo{"admin"});
      });
      if (res || res.error().code() == MgmtdCode::kTargetExisted) {
        r.phase = Replacement::kDone;
        ++replacements_;
      }
    }
  }

  // Scheduler side of a replacement: start one for a target whose disk failed, and swap the target on
  // the storage node once it is removed from its chain (only while the node's round is not running).
  void advanceReplacement() {
    auto &a = *admin_;
    if (a.busy) return;
    if (a.replacement && a.replacement->phase == Replacement::kDone) a.replacement.reset();
    if (!a.replacement) {
      for (size_t i = 0; i < storages_.size() && !a.replacement; ++i)
        for (auto &t : storages_[i]->targets)
          if (t.kind == StorageTarget::kReplicated && t.offlineSteps > 4 && chance(opts_.rates.replaceStart)) {
            a.replacement =
                Replacement{Replacement::kRemove, i, t.chainId, t.id, flat::TargetId(10000 + ++nextTargetSeq_)};
            break;
          }
      return;
    }
    auto &r = *a.replacement;
    if (r.phase == Replacement::kSwap) {
      auto &s = *storages_[r.storage];
      if (s.busy) return;
      std::erase_if(s.targets, [&](auto &t) { return t.id == r.oldId; });
      s.targets.push_back(StorageTarget{r.newId, r.chainId, LS::ONLINE, 0, 0});
      r.phase = Replacement::kAdd;
    }
  }

  // ---- chains and the chain table set by the admin ----
  static constexpr flat::ChainTableId kAdminTable{3};
  static constexpr size_t kMaxNewChains = 4;

  // Scheduler side of a SetChains admin turn: plan a new chain, create its targets on the storage
  // nodes (only while their rounds are not running), then issue SetChains for it. Once enough chains
  // exist, resubmit one of them, which must not change anything.
  void adminSetChains() {
    auto &a = *admin_;
    if (a.busy) return;
    if (!a.newChain && a.createdChains.size() < kMaxNewChains) {
      auto k = a.createdChains.size() + 1;
      NewChain nc;
      nc.setting.chainId = flat::ChainId(200 + k);
      for (size_t i = 0; i < storages_.size(); ++i)
        nc.setting.targets.push_back(flat::ChainTargetSetting::create(flat::TargetId(20000 + k * 10 + i)));
      a.newChain = std::move(nc);
      return;
    }
    if (a.newChain && !a.newChain->created) {
      createNewChainTargets();
      return;
    }
    if (a.newChain) {
      launchExclusive("admin", a.busy, doSetChains(a.newChain->setting, true));
    } else if (!a.createdChains.empty()) {
      launchExclusive("admin", a.busy, doSetChains(a.createdChains[rand(a.createdChains.size())], false));
    }
  }

  void createNewChainTargets() {
    auto &nc = *admin_->newChain;
    for (auto &s : storages_)
      if (s->busy) return;
    for (size_t i = 0; i < storages_.size(); ++i)
      storages_[i]->targets.push_back(
          StorageTarget{nc.setting.targets[i].targetId, nc.setting.chainId, LS::UPTODATE, 0, 0});
    nc.created = true;
  }

  CoTask<void> doSetChains(flat::ChainSetting setting, bool isNew) {
    auto res = co_await adminCall<SetChainsRsp>(isNew ? "setChains" : "setChains.again", [&](MgmtdOperator &op) {
      return op.setChains(
          SetChainsReq::create(String(kClusterId), std::vector<flat::ChainSetting>{setting}, flat::UserInfo{}),
          net::PeerInfo{"admin"});
    });
    if (res && isNew) {
      admin_->createdChains.push_back(std::move(setting));
      admin_->newChain.reset();
    }
  }

  // A SetChainTable of the admin table: a random non-empty subset of the replicated chains (it fails
  // while a replacement leaves them with different target counts).
  void adminSetChainTable() {
    auto &a = *admin_;
    if (a.busy) return;
    std::vector<flat::ChainId> pool;
    for (int c = 1; c <= opts_.chains; ++c) pool.push_back(flat::ChainId(c));
    for (const auto &s : a.createdChains) pool.push_back(s.chainId);
    ChainTableWrite w;
    for (auto c : pool)
      if (chance(500)) w.chains.push_back(c);
    if (w.chains.empty()) w.chains.push_back(pool[rand(pool.size())]);
    w.desc = chance(500) ? "a" : "b";
    launchExclusive("admin", a.busy, doSetChainTable(std::move(w)));
  }

  CoTask<void> doSetChainTable(ChainTableWrite w) {
    auto &a = *admin_;
    auto res = co_await adminCall<SetChainTableRsp>("setChainTable", [&](MgmtdOperator &op) {
      return op.setChainTable(
          SetChainTableReq::create(String(kClusterId), kAdminTable, w.chains, w.desc, flat::UserInfo{}),
          net::PeerInfo{"admin"});
    });
    if (res) {
      w.acked = true;
      w.version = res->chainTableVersion;
      // Against the last acked write: a later version, or the same one for the same content (an
      // unacked write in between may have been applied, which only makes the version larger).
      for (auto it = a.tableWrites.rbegin(); it != a.tableWrites.rend(); ++it)
        if (it->acked) {
          if (w.version < it->version || (w.version == it->version && w.content() != it->content()))
            violate(fmt::format("setChainTable acked v{} ('{}') after an earlier one was acked with v{} ('{}')",
                                w.version.toUnderType(),
                                w.content(),
                                it->version.toUnderType(),
                                it->content()));
          break;
        }
    }
    a.tableWrites.push_back(std::move(w));
  }

  // ---- EC resync ----
  StorageTarget *findTarget(flat::TargetId id, size_t *storage = nullptr) {
    for (size_t i = 0; i < storages_.size(); ++i)
      for (auto &t : storages_[i]->targets)
        if (t.id == id) {
          if (storage) *storage = i;
          return &t;
        }
    return nullptr;
  }

  // Start a resync of an EC chain that, as the EC worker sees it, has no SERVING target and whose
  // head's disk has been gone a while; its targets are retired. Chains grow by one target per
  // resync (the old ones stay OFFLINE), so a chain is resynced at most three times.
  void maybeStartEcResync() {
    auto &w = *ec_;
    for (auto &s : storages_)
      if (s->busy) return;
    for (int k = 1; k <= opts_.ecChains; ++k) {
      auto it = w.info->chains.find(flat::ChainId(500 + k));
      if (it == w.info->chains.end()) continue;
      const auto &chain = it->second;
      if (chain.targets.empty() || chain.targets.size() >= 4) continue;
      if (std::any_of(chain.targets.begin(), chain.targets.end(), [](auto &t) { return t.publicState == PS::SERVING; }))
        continue;
      auto *head = findTarget(chain.targets[0].targetId);
      if (!head || head->offlineSteps <= 4) continue;
      EcResync r;
      r.ecChain = chain.chainId;
      r.ecChainVersion = chain.chainVersion;
      for (const auto &t : chain.targets) {
        r.ecTargets.push_back(t.targetId);
        if (auto *st = findTarget(t.targetId)) st->retired = true;
      }
      w.resync = std::move(r);
      ++w.started;
      return;
    }
  }

  void restartEcCreate(EcResync &r) {
    if (r.backupTarget != 0) ec_->abandoned.push_back(r.backupTarget);
    r.phase = EcResync::kDisable;
    r.disabled = 0;
    r.backupTarget = flat::TargetId(0);
    ++ec_->restarts;
  }
  void restartEcEnable(EcResync &r) {
    r.phase = EcResync::kForceRemove;
    ++ec_->restarts;
  }

  // Storage-side enable with a move into another chain (TargetMap::enableTarget): a disabled target
  // is enabled and moved; one not disabled (the disable not adopted yet) is accepted only if it is
  // already in that chain.
  bool storageEnable(StorageTarget &t, flat::ChainId moveTo) {
    if (!t.disabled) return t.chainId == moveTo;
    enableTarget(t, /*byEcWorker=*/true);
    t.chainId = moveTo;
    t.kind = StorageTarget::kEc;
    return true;
  }

  // Scheduler side of the EC worker; with `heal`, drives the resync in progress synchronously.
  void advanceEc(bool heal = false) {
    auto &w = *ec_;
    if (w.busy) return;
    // A restarted resync leaves its backup target behind (on the storage node, maybe in a chain).
    for (auto tid : std::exchange(w.abandoned, {}))
      if (auto *t = findTarget(tid); t && t->kind == StorageTarget::kBackup) t->kind = StorageTarget::kEc;
    if (w.resync && w.resync->phase == EcResync::kDone) {
      w.completed.push_back(*w.resync);
      w.resync.reset();
    }
    if (!w.resync) {
      if (heal) return;
      if (w.info && chance(opts_.rates.ecStart)) maybeStartEcResync();
      if (!w.resync && chance(300)) launchExclusive("ec_worker", w.busy, doFetchRoutingInfo(w, pickMgmtdFor(w), false));
      return;
    }
    auto &r = *w.resync;
    switch (r.phase) {
      case EcResync::kCreate: {
        auto idx = rand(storages_.size());
        auto &s = *storages_[idx];
        if (s.busy || !s.alive) return;
        auto seq = ++nextTargetSeq_;
        r.storage = idx;
        r.backupTarget = flat::TargetId(30000 + seq);
        r.backupChain = flat::ChainId(kBackupChainBase + seq);
        StorageTarget t{r.backupTarget, r.backupChain, LS::UPTODATE, 0, 0};
        t.kind = StorageTarget::kBackup;
        s.targets.push_back(t);
        r.phase = EcResync::kSetChains;
        return;
      }
      case EcResync::kReconstruct:
        if (heal || --r.waitSteps <= 0) r.phase = EcResync::kForceRemove;
        return;
      case EcResync::kEnable: {
        auto &s = *storages_[r.storage];
        if (s.busy) return;
        auto *t = findTarget(r.backupTarget);
        if (s.alive && t && storageEnable(*t, r.ecChain)) {
          r.phase = EcResync::kForceAdd;
        } else {
          if (s.alive && t) ++w.enableRejected;
          restartEcEnable(r);
        }
        return;
      }
      default:
        if (heal)
          folly::coro::blockingWait(doEcStep());
        else if (chance(opts_.rates.ecStep))
          launchExclusive("ec_worker", w.busy, doEcStep());
    }
  }

  // One mgmtd call of the resync in progress.
  CoTask<void> doEcStep() {
    auto &w = *ec_;
    auto &r = *w.resync;
    auto user = flat::UserInfo{};
    auto peer = net::PeerInfo{"ec_worker"};
    switch (r.phase) {
      case EcResync::kDisable: {
        auto tid = r.ecTargets[r.disabled];
        auto ts = globalNow();
        auto res = co_await ecCall<DisableTargetRsp>("disableTarget", [&](MgmtdOperator &op) {
          return op.disableTarget(DisableTargetReq::create(String(kClusterId), user, tid, ts), peer);
        });
        if (!res)
          restartEcCreate(r);
        else if (++r.disabled == r.ecTargets.size())
          r.phase = EcResync::kCreate;
        break;
      }
      case EcResync::kSetChains: {
        flat::ChainSetting setting;
        setting.chainId = r.backupChain;
        setting.targets.push_back(flat::ChainTargetSetting::create(r.backupTarget));
        auto res = co_await ecCall<SetChainsRsp>("setChains", [&](MgmtdOperator &op) {
          return op.setChains(SetChainsReq::create(String(kClusterId), std::vector<flat::ChainSetting>{setting}, user),
                              peer);
        });
        if (!res) {
          restartEcCreate(r);
        } else {
          r.phase = EcResync::kReconstruct;
          r.waitSteps = 4;
        }
        break;
      }
      case EcResync::kForceRemove: {
        // enableRecoveryTarget starts from a fresh routing info and resyncs from scratch when the
        // backup target is missing from it: a new primary only loads the targets that are in chains,
        // so it forgets one between FORCE_REMOVE and FORCE_ADD.
        // A view older than the backup chain (the fetch failed or hit a stale mgmtd) is retried: the
        // real reconstruction takes long enough for the worker's routing info to catch up.
        co_await doFetchRoutingInfo(w, w.believedPrimary, false);
        if (!w.info || !w.info->chains.contains(r.backupChain)) {
          restartEcEnable(r);
          break;
        }
        if (!w.info->targets.contains(r.backupTarget)) {
          ++w.lostBackups;
          restartEcCreate(r);
          break;
        }
        ecOpChain_ = r.backupChain.toUnderType();
        auto res = co_await ecCall<UpdateChainRsp>("updateChain.forceRemove", [&](MgmtdOperator &op) {
          return op.updateChain(UpdateChainReq::create(String(kClusterId),
                                                       user,
                                                       r.backupChain,
                                                       r.backupTarget,
                                                       UpdateChainReq::Mode::FORCE_REMOVE),
                                peer);
        });
        ecOpChain_ = 0;
        if (res) r.phase = EcResync::kDisableBackup;
        break;
      }
      case EcResync::kDisableBackup: {
        auto ts = globalNow();
        auto res = co_await ecCall<DisableTargetRsp>("disableTarget.backup", [&](MgmtdOperator &op) {
          return op.disableTarget(DisableTargetReq::create(String(kClusterId), user, r.backupTarget, ts), peer);
        });
        if (res)
          r.phase = EcResync::kEnable;
        else
          restartEcEnable(r);
        break;
      }
      case EcResync::kForceAdd: {
        auto res = co_await ecCall<UpdateChainRsp>("updateChain.forceAdd", [&](MgmtdOperator &op) {
          return op.updateChain(UpdateChainReq::create(String(kClusterId),
                                                       user,
                                                       r.ecChain,
                                                       r.backupTarget,
                                                       UpdateChainReq::Mode::FORCE_ADD),
                                peer);
        });
        if (res)
          r.phase = EcResync::kRotate;
        else
          restartEcEnable(r);
        break;
      }
      case EcResync::kRotate: {
        ecOpChain_ = r.ecChain.toUnderType();
        auto res = co_await ecCall<RotateLastSrvRsp>("rotateLastSrv.first", [&](MgmtdOperator &op) {
          return op.rotateLastSrv(RotateLastSrvReq::create(String(kClusterId), r.ecChain, user, r.backupTarget), peer);
        });
        ecOpChain_ = 0;
        if (res)
          r.phase = EcResync::kVerify;
        else
          restartEcEnable(r);
        break;
      }
      case EcResync::kVerify: {
        co_await doFetchRoutingInfo(w, w.believedPrimary, false);
        const flat::ChainInfo *chain = nullptr;
        if (w.info)
          if (auto it = w.info->chains.find(r.ecChain); it != w.info->chains.end()) chain = &it->second;
        if (chain && chain->chainVersion > r.ecChainVersion)
          r.phase = EcResync::kClearMark;
        else
          restartEcEnable(r);
        break;
      }
      case EcResync::kClearMark: {
        // Errors are only logged by the EC worker.
        co_await ecCall<SetUniversalTagsRsp>("setUniversalTags.clearMark", [&](MgmtdOperator &op) {
          return op.setUniversalTags(SetUniversalTagsReq::create(String(kClusterId),
                                                                 flat::resyncMarkTagKey(r.ecChain),
                                                                 std::vector<flat::TagPair>{},
                                                                 flat::SetTagMode::REPLACE,
                                                                 user),
                                     peer);
        });
        r.phase = EcResync::kDone;
        break;
      }
      default:
        break;
    }
  }

  // Storage-side enable (admin_cli enable-target goes to the storage node): a newer timestamp than
  // any disable it has adopted.
  void enableTarget(StorageTarget &t, bool byEcWorker = false) {
    if (!t.disabled || t.retired || (t.kind == StorageTarget::kBackup && !byEcWorker)) return;
    t.disabled = false;
    // Strictly after any disable issued so far (they use globalNow()).
    t.disabledTs =
        UtcTime::fromMicroseconds(std::max(globalNow().toMicroseconds() + 1, t.disabledTs.toMicroseconds() + 1));
    t.local = LS::ONLINE;
    t.syncSteps = 0;
  }

  // The final value must be the last acked write's, or that of an unacked write issued after it (its
  // outcome is unknown). With no acked write, `initial` is allowed too.
  static std::set<String> allowedFinal(const std::vector<AdminWrite> &writes, std::optional<String> initial) {
    std::set<String> allowed;
    auto lastAck = std::find_if(writes.rbegin(), writes.rend(), [](const auto &w) { return w.acked; });
    if (lastAck == writes.rend() && initial) allowed.insert(*initial);
    for (auto it = writes.rbegin(); it != lastAck && it != writes.rend(); ++it) allowed.insert(it->value);
    if (lastAck != writes.rend()) allowed.insert(lastAck->value);
    return allowed;
  }

  static String tagValue(const std::vector<flat::TagPair> &tags) {
    for (const auto &t : tags)
      if (t.key == kChaosTagKey) return t.value;
    return "";
  }

  // After healing: acked admin writes are durable and the final values are allowed ones.
  void checkAdminWrites(MgmtdOperator &primary, const flat::RoutingInfo &info) {
    auto &a = *admin_;
    // Every acked config version still has its content; the latest is an allowed one.
    for (const auto &w : a.configWrites) {
      if (!w.acked) continue;
      auto res = folly::coro::blockingWait(primary.getConfig(
          GetConfigReq::create(String(kClusterId), flat::NodeType::STORAGE, w.version, true, flat::UserInfo{}),
          net::PeerInfo{"admin"}));
      if (!res || !res->info)
        violate(fmt::format("acked STORAGE config v{} ('{}') missing after healing: {}",
                            w.version.toUnderType(),
                            w.value,
                            res ? String("not found") : res.error().describe()));
      else
        observeConfig("heal getConfig", *res->info);
    }
    if (!a.configWrites.empty()) {
      auto latest = folly::coro::blockingWait(primary.getConfig(GetConfigReq::create(String(kClusterId),
                                                                                     flat::NodeType::STORAGE,
                                                                                     flat::ConfigVersion(0),
                                                                                     false,
                                                                                     flat::UserInfo{}),
                                                                net::PeerInfo{"admin"}));
      if (latest && latest->info) {
        observeConfig("heal latest getConfig", *latest->info);
        bool fromChaos = latest->info->content.starts_with("cfg-");
        auto allowed = allowedFinal(a.configWrites, std::nullopt);
        bool anyAck = std::any_of(a.configWrites.begin(), a.configWrites.end(), [](auto &w) { return w.acked; });
        if ((fromChaos || anyAck) && !allowed.contains(latest->info->content))
          violate(fmt::format("latest STORAGE config v{} is '{}', not the last acked write or a later one",
                              latest->info->configVersion.toUnderType(),
                              latest->info->content));
      }
    }
    if (!a.universalTagWrites.empty()) {
      auto res = folly::coro::blockingWait(primary.getUniversalTags(
          GetUniversalTagsReq::create(String(kClusterId), String(kChaosUniversalId), flat::UserInfo{}),
          net::PeerInfo{"admin"}));
      auto allowed = allowedFinal(a.universalTagWrites, String(""));
      auto value = res ? tagValue(res->tags) : String("<error>");
      if (!allowed.contains(value))
        violate(fmt::format("universal tag is '{}' after healing, allowed: {}", value, fmt::join(allowed, ",")));
    }
    // Acked chains exist; acked chain table versions keep their content; the latest version is an
    // allowed one.
    for (const auto &setting : a.createdChains)
      if (!info.chains.contains(setting.chainId))
        violate(
            fmt::format("chain {} created by an acked SetChains missing after healing", setting.chainId.toUnderType()));
    if (!a.tableWrites.empty()) {
      const flat::RoutingInfo::ChainTableVersionMap *versions = nullptr;
      if (auto it = info.chainTables.find(kAdminTable); it != info.chainTables.end()) versions = &it->second;
      auto contentOf = [](const flat::ChainTable &t) { return ChainTableWrite{t.chains, t.desc}.content(); };
      for (const auto &w : a.tableWrites) {
        if (!w.acked) continue;
        const flat::ChainTable *t = nullptr;
        if (versions)
          if (auto it = versions->find(w.version); it != versions->end()) t = &it->second;
        if (!t || contentOf(*t) != w.content())
          violate(fmt::format("acked chain table v{} ('{}') is '{}' after healing",
                              w.version.toUnderType(),
                              w.content(),
                              t ? contentOf(*t) : String("<missing>")));
      }
      std::vector<AdminWrite> writes;
      for (const auto &w : a.tableWrites) writes.push_back(AdminWrite{w.content(), w.acked});
      auto latest = versions && !versions->empty() ? contentOf(versions->rbegin()->second) : String("");
      auto allowed = allowedFinal(writes, String(""));
      if (!allowed.contains(latest))
        violate(fmt::format("latest admin chain table is '{}' after healing, allowed: {}",
                            latest,
                            fmt::join(allowed, " ")));
    }
    for (const auto &[nodeId, writes] : a.nodeTagWrites) {
      auto it = info.nodes.find(nodeId);
      auto value = it == info.nodes.end() ? String("<missing>") : tagValue(it->second.tags);
      auto allowed = allowedFinal(writes, String(""));
      if (!allowed.contains(value))
        violate(fmt::format("node {} tag is '{}' after healing, allowed: {}",
                            nodeId.toUnderType(),
                            value,
                            fmt::join(allowed, ",")));
    }
  }

  // ---- actions ----
  CoTask<void> doExtendLease(SimMgmtd &m) {
    ++m.extendingLease;
    ++trustEpoch_;
    auto guard = folly::makeGuard([&] { --m.extendingLease; });
    // Fault: a primary whose ExtendLease task hung for 62s: the round does nothing while the
    // task is stuck. Its own lease in the store runs out meanwhile, which is what makes this fault
    // the one the fix is about: the node stops being able to answer, and neither does anybody else
    // until a new primary takes over.
    if (nodeNow(m).toMicroseconds() < m.stallLeaseUntilUs.load()) {
      if (!m.stallLeaseLost.load()) {
        auto txn = store_->createReadWriteTransaction();
        auto stored = co_await MgmtdStore().loadMgmtdLeaseInfo(*txn);
        if (stored && *stored && (*stored)->primary.nodeId == m.id && (*stored)->leaseEnd <= nodeNow(m)) {
          m.stallLeaseLost = true;
          ++stallLeaseLostLeases_;
        }
      }
      co_return;
    }
    co_await testing::MgmtdTestHelper(*m.op).extendLease();
  }
  CoTask<void> doUpdateChains(SimMgmtd &m) {
    co_await testing::MgmtdTestHelper(*m.op).updateChains(m.lastChainsUpdateTs);
  }
  CoTask<void> doBackground(SimMgmtd &m, int which) {
    testing::MgmtdTestHelper h(*m.op);
    switch (which) {
      case 0:
        co_await h.checkHeartbeat();
        break;
      case 1:
        co_await h.bumpRoutingInfoVersion();
        break;
      case 2:
        co_await h.persistTargetInfo();
        break;
      case 3:
        co_await h.loadTargetInfo();
        break;
      default:
        co_await h.checkNewBornChains();
        break;
    }
  }

  size_t pickMgmtdFor(Observer &o) {
    // Mostly the believed primary, sometimes any mgmtd (stale beliefs).
    if (chance(700)) return o.believedPrimary;
    return rand(mgmtds_.size());
  }

  void learnPrimary(Observer &o, const Status &err) {
    if (err.code() != MgmtdCode::kNotPrimary) {
      o.believedPrimary = rand(mgmtds_.size());
      return;
    }
    auto hint = folly::tryTo<uint32_t>(err.message());
    if (hint && *hint >= 1 && *hint <= mgmtds_.size()) {
      o.believedPrimary = *hint - 1;
    } else {
      o.believedPrimary = rand(mgmtds_.size());
    }
  }

  CoTask<void> doFetchRoutingInfo(Observer &o, size_t idx, bool force) {
    auto &m = *mgmtds_[idx];
    if (!m.alive()) {
      o.believedPrimary = rand(mgmtds_.size());
      co_return;
    }
    auto req = GetRoutingInfoReq::create(String(kClusterId), force ? flat::RoutingInfoVersion(0) : o.version);
    auto res = co_await m.op->getRoutingInfo(req, net::PeerInfo{o.name});
    if (res.hasError()) {
      if (res.error().code() == MgmtdCode::kInvalidRoutingInfoVersion) {
        // A mgmtd answering as primary is behind what this observer already holds: only possible
        // while two mgmtds trust themselves as primary.
        ++staleAnswers_;
        if (!opts_.wildSkew)
          violate(fmt::format("{} holds v{} but mgmtd {} answered as primary with an older version: {}",
                              o.name,
                              o.version.toUnderType(),
                              idx + 1,
                              res.error().message()));
      }
      learnPrimary(o, res.error());
      co_return;
    }
    observe(o, std::move(res->info), idx);
  }

  // Storage node: report targets, then refresh routing info and update local states from it.
  CoTask<void> doStorageRound(SimStorage &s) {
    size_t idx = pickMgmtdFor(s);
    auto &m = *mgmtds_[idx];
    if (m.alive()) {
      flat::StorageHeartbeatInfo shb;
      for (auto &t : s.targets) {
        flat::LocalTargetInfo lti;
        lti.targetId = t.id;
        lti.chainId = t.chainId;
        lti.localState = t.offlineSteps > 0 || t.disabled || t.retired ? LS::OFFLINE : t.local;
        lti.diskIndex = 0;
        lti.disabled = t.disabled;
        lti.disabledTimestamp = t.disabledTs;
        if (s.info) {
          if (auto it = s.info->chains.find(t.chainId); it != s.info->chains.end())
            lti.chainVersion = it->second.chainVersion;
        }
        shb.targets.push_back(lti);
      }
      flat::HeartbeatInfo hb;
      hb.app.nodeId = s.id;
      hb.app.hostname = s.name;
      hb.hbVersion = s.hbVersion;
      hb.configVersion = s.configVersion;
      hb.set(std::move(shb));
      auto res = co_await m.op->heartbeat(HeartbeatReq::create(String(kClusterId), hb, globalNow()), {});
      if (res) {
        s.hbVersion = flat::HeartbeatVersion(s.hbVersion + 1);
        if (res->config) {
          observeConfig(fmt::format("{} heartbeat via mgmtd {}", s.name, idx + 1), *res->config);
          s.configVersion = res->config->configVersion;
        }
      } else if (res.error().code() == MgmtdCode::kHeartbeatVersionStale) {
        auto server = folly::tryTo<uint64_t>(res.error().message());
        s.hbVersion = flat::HeartbeatVersion(server ? *server + 1 : s.hbVersion + 1);
      } else {
        learnPrimary(s, res.error());
      }
    }
    co_await doFetchRoutingInfo(s, pickMgmtdFor(s), /*force=*/s.version == 0);
    // Local state machine: SYNCING finishes after a few rounds; a target the chain still lists as
    // serving stays UPTODATE; others wait ONLINE for a resync.
    if (!s.info) co_return;
    for (auto &t : s.targets) {
      // Like TargetMap::updateRouting: adopt a newer disable state; a disabled target goes OFFLINE.
      if (auto ti = s.info->targets.find(t.id);
          ti != s.info->targets.end() && t.disabledTs < ti->second.disabledTimestamp) {
        t.disabled = ti->second.disabled;
        t.disabledTs = ti->second.disabledTimestamp;
      }
      if (t.offlineSteps > 0 || t.disabled || t.retired) continue;
      auto it = s.info->chains.find(t.chainId);
      if (it == s.info->chains.end()) continue;
      PS ps = PS::INVALID;
      for (const auto &cti : it->second.targets)
        if (cti.targetId == t.id) ps = cti.publicState;
      switch (ps) {
        case PS::SERVING:
          t.local = LS::UPTODATE;
          t.syncSteps = 0;
          break;
        case PS::LASTSRV:
          break;
        case PS::SYNCING:
          if (++t.syncSteps >= 3) t.local = LS::UPTODATE;
          break;
        default:
          t.local = LS::ONLINE;
          t.syncSteps = 0;
          break;
      }
    }
  }

  // Client: one refresh through the real MgmtdClient, either the auto refresh (which asks a follower
  // first) or one that only asks the primary; its answers are checked in checkClientAnswer.
  CoTask<void> doClientRefresh(SimClient &c, bool force, bool autoRefresh = false) {
    auto res = autoRefresh ? co_await c.client->autoRefreshRoutingInfoForTest()
                           : co_await c.client->refreshRoutingInfo(force, "chaos");
    ++c.refreshes;
    if (res.hasError()) ++c.refreshErrors[res.error().code()];
  }

  // The probe: one request that a follower may answer, to any mgmtd, carrying the version the probe
  // got from such requests before. Unlike a client it also asks mgmtds that the routing info does not
  // show as connected followers (a primary just deposed, a follower not heard of yet), and no
  // cooldown holds it back.
  CoTask<void> doRelayProbe(size_t idx) {
    auto &o = relayProbe_;
    // Version 0 would be a force refresh, which no follower answers.
    auto held = std::max(o.version, flat::RoutingInfoVersion(1));
    auto req = GetRoutingInfoReq::create(String(kClusterId), held, flat::UserInfo{}, /*allowFollower=*/true);
    auto sentAt = SteadyClock::now();
    auto res = co_await routeGetRoutingInfo(kRelayProbeId, mgmtds_[idx]->addr, req);
    if (res.hasError()) co_return;
    observe(o, std::move(res->info), idx);
    checkStaleness(o.name, std::max(o.version, held), idx, sentAt);
  }

  // Follower mgmtd: one heartbeat to the primary it believes in, like MgmtdHeartbeater::send.
  CoTask<void> doMgmtdHeartbeat(SimMgmtd &m) {
    auto lease = co_await testing::MgmtdTestHelper(*m.op).getState().currentLease(nodeNow(m));
    if (!lease || lease->primary.nodeId == m.id) co_return;
    auto pidx = lease->primary.nodeId.toUnderType() - 1;
    if (pidx >= mgmtds_.size()) co_return;
    auto *op = route(m.id, mgmtds_[pidx]->addr);
    if (!op) co_return;
    flat::HeartbeatInfo hb(m.env->appInfo(), flat::MgmtdHeartbeatInfo{});
    hb.hbVersion = m.hbVersion;
    auto res = co_await op->heartbeat(HeartbeatReq::create(String(kClusterId), hb, nodeNow(m)),
                                      net::PeerInfo{fmt::format("mgmtd-{}", m.id.toUnderType())});
    if (res) {
      m.hbVersion = flat::HeartbeatVersion(m.hbVersion + 1);
    } else if (res.error().code() == MgmtdCode::kHeartbeatVersionStale) {
      auto server = folly::tryTo<uint64_t>(res.error().message());
      m.hbVersion = flat::HeartbeatVersion(server ? *server + 1 : m.hbVersion + 1);
    }
  }

  // ---- lease safety, sampled at barriers ----
  void checkLeases() {
    std::vector<flat::NodeId> selfPrimaries;
    auto now = SteadyClock::now();
    for (size_t i = 0; i < mgmtds_.size(); ++i) {
      auto &m = mgmtds_[i];
      if (!m->alive()) continue;
      auto h = testing::MgmtdTestHelper(*m->op);
      auto cur = folly::coro::blockingWait(h.getState().currentLease(nodeNow(*m)));
      if (cur && cur->primary.nodeId == m->id) {
        selfPrimaries.push_back(m->id);
        std::scoped_lock lock(sampleMu_);
        primarySamples_.push_back({now, i, h.getState().loadData()->routingInfo.routingInfoVersion});
      }
    }
    singlePrimaryId_ = selfPrimaries.size() == 1 ? selfPrimaries.front().toUnderType() : 0;
    if (selfPrimaries.size() > 1) {
      ++dualPrimarySamples_;
      if (!opts_.wildSkew) {
        String ids;
        for (auto id : selfPrimaries) ids += fmt::format(" {}", id.toUnderType());
        violate(fmt::format("mgmtds{} all trust themselves as primary with skew <= {}us", ids, maxSkewUs()));
      }
    }
  }

  // ---- the scheduler ----
  void chaosStep() {
    // Time moves 0-3s per step, so a lease (10s) can change hands while a writer that hit a
    // transaction error sleeps its 1s before retrying. Storage and client clocks are the global clock.
    ++trustEpoch_;
    virtualUs_ += rand(3000) * 1000;
    pruneDone();
    checkLeases();

    // Faults change while actions are in flight; only crashes wait for them (a killed operator
    // must not be referenced by a running action).
    if (chance(300)) mutateFaults();
    if (chance(opts_.rates.crash) || inflight_.size() > 64) crashPhase();

    // Background rounds on each live mgmtd.
    for (auto &mp : mgmtds_) {
      auto &m = *mp;
      if (!m.alive()) continue;
      if (chance(450)) launchExclusive(fmt::format("extendLease@{}", m.id.toUnderType()), m.busy[5], doExtendLease(m));
      if (chance(350))
        launchExclusive(fmt::format("updateChains@{}", m.id.toUnderType()), m.busy[6], doUpdateChains(m));
      if (chance(500)) {
        int which = rand(5);
        launchExclusive(fmt::format("bg{}@{}", which, m.id.toUnderType()), m.busy[which], doBackground(m, which));
      }
      if (chance(300)) launchExclusive(fmt::format("heartbeat@{}", m.id.toUnderType()), m.busy[7], doMgmtdHeartbeat(m));
    }
    // Storage nodes and clients.
    for (auto &s : storages_) {
      if (!s->alive) continue;
      if (chance(600)) launchExclusive(fmt::format("{}-round", s->name), s->busy, doStorageRound(*s));
    }
    for (auto &c : clients_) {
      if (!chance(opts_.rates.clientRefresh)) continue;
      bool force = chance(50);
      bool autoRefresh = !force && chance(700);
      launchExclusive(fmt::format("{}-refresh", c->name), c->busy, doClientRefresh(*c, force, autoRefresh));
    }
    if (chance(500)) launchExclusive("relay-probe", relayProbe_.busy, doRelayProbe(rand(mgmtds_.size())));
    advanceReplacement();
    advanceEc();
    if (chance(opts_.rates.admin)) {
      auto &r = admin_->replacement;
      if (r && (r->phase == Replacement::kRemove || r->phase == Replacement::kAdd) && chance(opts_.rates.replaceStep))
        launchExclusive("admin", admin_->busy, doReplacementStep());
      else if (auto which = pickWeighted(opts_.rates.adminOps); which == 5)
        adminSetChains();
      else if (which == 6)
        adminSetChainTable();
      else
        launchExclusive("admin", admin_->busy, doAdmin(which));
    }
    // Real time passes too: heartbeat timeouts use the steady clock.
    std::this_thread::sleep_for(std::chrono::milliseconds(rand(15)));
  }

  void mutateFaults() {
    for (auto &mp : mgmtds_) {
      auto &m = *mp;
      auto &f = m.kv->faults();
      // KV faults come and go.
      if (chance(150)) {
        f.readErrorPermille = chance(500) ? rand(150) : 0;
        f.commitErrorPermille = chance(500) ? rand(200) : 0;
        f.maybeCommittedPermille = chance(500) ? rand(150) : 0;
      }
      if (f.partitioned ? chance(250) : chance(40)) f.partitioned = !f.partitioned;
      // Clock skew drifts within the mode's bound.
      if (chance(100)) {
        auto bound = maxSkewUs();
        ++trustEpoch_;
        m.skewUs = static_cast<int64_t>(rand(2 * bound + 1)) - bound;
      }
      // Answering as a follower is switched off for a while, and so is getting full routing info.
      bool relayOn = m.config.routing_info_relay_upstream_timeout() > 0_s;
      if (relayOn ? chance(30) : chance(300))
        m.config.set_routing_info_relay_upstream_timeout(relayOn ? 0_s : kRelayTimeout);
      if (m.dropFullFetch ? chance(300) : chance(30)) m.dropFullFetch = !m.dropFullFetch;
      // A stuck ExtendLease task, long enough that the lease in the store runs out (a step is 0-3s
      // of virtual time). Clearing the lease of the node, not just stopping to extend, is what makes
      // the window: a new primary takes over and this node's slot stays expired.
      if (chance(20)) {
        m.stallLeaseUntilUs =
            nodeNow(m).toMicroseconds() + std::chrono::microseconds(leaseLength()).count() + rand(5'000'000);
        m.stallLeaseLost = false;
      }
    }
    // Clients stop asking followers for a while.
    for (auto &c : clients_) {
      bool relayOn = c->config.routing_info_relay_timeout() > 0_s;
      if (relayOn ? chance(30) : chance(300)) c->config.set_routing_info_relay_timeout(relayOn ? 0_s : kRelayTimeout);
    }
    // Links between mgmtds, and between clients and mgmtds.
    {
      std::scoped_lock lock(linkMu_);
      if (!cutLinks_.empty() && chance(300)) cutLinks_.clear();
      if (chance(60)) {
        auto a = mgmtds_[rand(mgmtds_.size())]->id;
        auto b = mgmtds_[rand(mgmtds_.size())]->id;
        if (a != b) cutLinks_.insert({a, b});
      }
      if (chance(60)) cutLinks_.insert({clients_[rand(clients_.size())]->id, mgmtds_[rand(mgmtds_.size())]->id});
    }
    // Storage nodes crash, restart, lose disks (not while their round is running).
    for (auto &s : storages_) {
      if (s->busy) continue;
      if (s->alive && chance(20)) {
        s->alive = false;
        s->downSteps = 0;
      } else if (!s->alive && ++s->downSteps > 3 && chance(300)) {
        s->alive = true;
        for (auto &t : s->targets) t.local = LS::ONLINE;
        if (chance(300)) s->hbVersion = flat::HeartbeatVersion(1);  // restarted process
      }
      for (auto &t : s->targets) {
        if (t.disabled && chance(150)) enableTarget(t);
        if (t.offlineSteps > 0) {
          if (--t.offlineSteps == 0) t.local = LS::ONLINE;
        } else if (chance(opts_.rates.diskFail)) {
          // Mostly short outages; some disks stay dead long enough to be replaced.
          t.offlineSteps = chance(opts_.rates.longOutage) ? 20 + rand(20) : 2 + rand(6);
        }
      }
    }
  }

  void crashPhase() {
    drain();
    for (auto &mp : mgmtds_) {
      auto &m = *mp;
      if (m.alive() && chance(opts_.rates.kill) && aliveMgmtds() > 1) {
        kill(m);
        ++kills_;
      } else if (!m.alive() && chance(500)) {
        start(m);
      }
    }
  }

  void pruneDone() {
    std::erase_if(inflight_, [](auto &p) { return p.second.isReady(); });
  }

  size_t aliveMgmtds() const {
    size_t n = 0;
    for (auto &m : mgmtds_) n += m->alive();
    return n;
  }

  // ---- healing and convergence ----
  void heal() {
    drain();
    if (admin_->replacement && admin_->replacement->phase == Replacement::kSwap) advanceReplacement();
    if (admin_->newChain && !admin_->newChain->created) createNewChainTargets();
    for (auto &m : mgmtds_) {
      m->kv->faults().clear();
      ++trustEpoch_;
      m->skewUs = 0;
      m->dropFullFetch = false;
      // The deadline of a stuck ExtendLease task is in the node's clock, so with the skew gone it
      // could outlast the faults by up to the skew and cost the primary its lease after them.
      m->stallLeaseUntilUs = 0;
      m->stallLeaseLost = false;
      m->config.set_routing_info_relay_upstream_timeout(kRelayTimeout);
      if (!m->alive()) start(*m);
    }
    for (auto &c : clients_) c->config.set_routing_info_relay_timeout(kRelayTimeout);
    {
      std::scoped_lock lock(linkMu_);
      cutLinks_.clear();
    }
    for (auto &s : storages_) {
      s->alive = true;
      for (auto &t : s->targets) t.offlineSteps = 0;
    }

    // Let the old lease run out if needed and the cluster settle.
    std::optional<size_t> primary;
    for (int round = 0; round < 200; ++round) {
      ++trustEpoch_;
      virtualUs_ += 1'000'000;
      for (auto &m : mgmtds_) folly::coro::blockingWait(doExtendLease(*m));
      for (auto &s : storages_) {
        folly::coro::blockingWait(doStorageRound(*s));
        for (auto &t : s->targets) enableTarget(t);
      }
      for (auto &m : mgmtds_) {
        folly::coro::blockingWait(doUpdateChains(*m));
        for (int which = 0; which < 5; ++which) folly::coro::blockingWait(doBackground(*m, which));
        folly::coro::blockingWait(doMgmtdHeartbeat(*m));
      }
      for (auto &c : clients_) folly::coro::blockingWait(doClientRefresh(*c, false));
      // A chain the admin was creating is finished (SetChains is retried until acked), and so is an
      // EC resync in progress.
      if (admin_->newChain) folly::coro::blockingWait(doSetChains(admin_->newChain->setting, true));
      for (int i = 0; i < 3; ++i) advanceEc(/*heal=*/true);
      std::this_thread::sleep_for(5ms);
      primary = agreedPrimary();
      if (primary && round > 20 && !admin_->newChain && !ec_->resync && allServing()) break;
    }
    if (!primary) {
      violate("no single agreed primary after faults stopped");
      return;
    }
    if (!allServing()) {
      auto txn = store_->createReadWriteTransaction();
      MgmtdStore store;
      auto chains = folly::coro::blockingWait(store.loadAllChains(*txn));
      String detail;
      if (chains)
        for (const auto &c : *chains) detail += " " + describeChain(c);
      for (auto &s : storages_)
        for (auto &t : s->targets)
          if (t.local != LS::UPTODATE && !t.retired)
            detail += fmt::format(" local[{}]={}", t.id.toUnderType(), magic_enum::enum_name(t.local));
      auto &pm = *mgmtds_[*primary];
      auto mem = folly::coro::blockingWait(
          pm.op->getRoutingInfo(GetRoutingInfoReq::create(String(kClusterId), flat::RoutingInfoVersion(0)), {}));
      if (mem && mem->info) {
        detail +=
            fmt::format(" | primary {} memory v{}:", pm.id.toUnderType(), mem->info->routingInfoVersion.toUnderType());
        for (const auto &[id, c] : mem->info->chains) detail += " " + describeChain(c);
        for (const auto &[id, t] : mem->info->targets)
          if (t.localState != LS::UPTODATE)
            detail += fmt::format(" mlocal[{}]={}", id.toUnderType(), magic_enum::enum_name(t.localState));
      }
      violate("chains did not all return to SERVING after faults stopped:" + detail);
    }

    // The primary's memory matches the store.
    auto &p = *mgmtds_[*primary];
    auto mem = folly::coro::blockingWait(
        p.op->getRoutingInfo(GetRoutingInfoReq::create(String(kClusterId), flat::RoutingInfoVersion(0)), {}));
    if (!mem || !mem->info) {
      violate("primary did not serve routing info after healing");
      return;
    }
    auto txn = store_->createReadWriteTransaction();
    MgmtdStore store;
    auto chains = folly::coro::blockingWait(store.loadAllChains(*txn));
    auto version = folly::coro::blockingWait(store.loadRoutingInfoVersion(*txn));
    if (chains && version) {
      if (mem->info->routingInfoVersion > *version)
        violate(fmt::format("primary memory version {} ahead of stored {}",
                            mem->info->routingInfoVersion.toUnderType(),
                            version->toUnderType()));
      for (const auto &c : *chains) {
        auto it = mem->info->chains.find(c.chainId);
        if (it == mem->info->chains.end() || serde::serialize(it->second) != serde::serialize(c))
          violate(fmt::format("primary memory chain {} differs from stored {}",
                              it == mem->info->chains.end() ? String("<missing>") : describeChain(it->second),
                              describeChain(c)));
      }
    }
    checkAdminWrites(*p.op, *mem->info);
    if (ec_->resync)
      violate(fmt::format("EC resync of chain {} stuck in phase {} after faults stopped",
                          ec_->resync->ecChain.toUnderType(),
                          magic_enum::enum_name(ec_->resync->phase)));
    // A completed resync left its backup target in the EC chain and the backup chain empty.
    for (const auto &r : ec_->completed) {
      const auto &chains = mem->info->chains;
      auto ec = chains.find(r.ecChain);
      auto backup = chains.find(r.backupChain);
      bool inEc = ec != chains.end() && std::any_of(ec->second.targets.begin(), ec->second.targets.end(), [&](auto &t) {
                    return t.targetId == r.backupTarget;
                  });
      if (!inEc || backup == chains.end() || !backup->second.targets.empty())
        violate(fmt::format("EC resync of chain {} completed but EC chain is {} and backup chain is {}",
                            r.ecChain.toUnderType(),
                            ec == chains.end() ? String("<missing>") : describeChain(ec->second),
                            backup == chains.end() ? String("<missing>") : describeChain(backup->second)));
    }
    for (const auto &[tid, ts] : lastStoredDisable_) {
      auto it = mem->info->targets.find(tid);
      if (it != mem->info->targets.end() && it->second.disabledTimestamp < ts)
        violate(fmt::format("primary memory has disable timestamp {} for target {}, older than stored {}",
                            it->second.disabledTimestamp.toMicroseconds() - baseUs_,
                            tid.toUnderType(),
                            ts.toMicroseconds() - baseUs_));
    }
    // Every client catches up with the primary through its normal refresh, and so does a forced one.
    auto target = mem->info->routingInfoVersion;
    for (auto &c : clients_) {
      for (int round = 0; round < 10 && c->held() != target; ++round)
        folly::coro::blockingWait(doClientRefresh(*c, false));
      if (c->held() != target)
        violate(fmt::format("{} stuck at v{} after faults stopped, primary has v{}",
                            c->name,
                            c->held().toUnderType(),
                            target.toUnderType()));
      auto forced = folly::coro::blockingWait(c->client->refreshRoutingInfo(true, "chaos-heal"));
      if (forced.hasError() || c->held() != target)
        violate(fmt::format("{} forced refresh after faults stopped: {}, holds v{}, primary has v{}",
                            c->name,
                            forced.hasError() ? forced.error().describe() : String("ok"),
                            c->held().toUnderType(),
                            target.toUnderType()));
    }
    // Every follower answers what the primary has, to a requester behind and to one up to date.
    for (size_t i = 0; i < mgmtds_.size(); ++i) {
      if (i == *primary) continue;
      for (auto held : {flat::RoutingInfoVersion(1), target}) {
        auto req = GetRoutingInfoReq::create(String(kClusterId), held, flat::UserInfo{}, /*allowFollower=*/true);
        auto res = folly::coro::blockingWait(routeGetRoutingInfo(kRelayProbeId, mgmtds_[i]->addr, req));
        String got = "no change";
        if (res.hasError()) {
          got = res.error().describe();
        } else if (res->info) {
          got = fmt::format("v{}", res->info->routingInfoVersion.toUnderType());
        }
        if (got != (held == target ? String("no change") : fmt::format("v{}", target.toUnderType())))
          violate(
              fmt::format("follower mgmtd {} answered '{}' to a request holding v{} after faults stopped, "
                          "primary has v{}",
                          i + 1,
                          got,
                          held.toUnderType(),
                          target.toUnderType()));
      }
    }
    // The auto refresh, which asks a follower first, keeps every client caught up as well.
    auto answersBefore = followerAnswers_.load();
    for (auto &c : clients_) {
      for (int round = 0; round < 3; ++round) {
        auto res = folly::coro::blockingWait(c->client->autoRefreshRoutingInfoForTest());
        if (res.hasError() || c->held() != target)
          violate(fmt::format("{} auto refresh after faults stopped: {}, holds v{}, primary has v{}",
                              c->name,
                              res.hasError() ? res.error().describe() : String("ok"),
                              c->held().toUnderType(),
                              target.toUnderType()));
      }
    }
    if (followerAnswers_ == answersBefore) violate("no follower mgmtd answered an auto refresh after faults stopped");
  }

  std::optional<size_t> agreedPrimary() {
    std::optional<size_t> self;
    std::set<uint32_t> seen;
    for (size_t i = 0; i < mgmtds_.size(); ++i) {
      auto h = testing::MgmtdTestHelper(*mgmtds_[i]->op);
      auto cur = folly::coro::blockingWait(h.getState().currentLease(nodeNow(*mgmtds_[i])));
      if (!cur) return std::nullopt;
      seen.insert(cur->primary.nodeId.toUnderType());
      if (cur->primary.nodeId == mgmtds_[i]->id) self = i;
    }
    if (seen.size() != 1 || !self) return std::nullopt;
    return self;
  }

  // Every chain serves and every target except the retired EC ones is SERVING.
  bool allServing() {
    auto txn = store_->createReadWriteTransaction();
    MgmtdStore store;
    auto chains = folly::coro::blockingWait(store.loadAllChains(*txn));
    if (!chains) return false;
    for (const auto &c : *chains) {
      if (c.targets.empty()) {
        if (c.chainId.toUnderType() < kBackupChainBase) return false;
        continue;
      }
      bool serving = false;
      for (const auto &t : c.targets) {
        auto *st = findTarget(t.targetId);
        if (st && st->retired) continue;
        if (t.publicState != PS::SERVING) return false;
        serving = true;
      }
      if (!serving) return false;
    }
    return true;
  }

  void report() {
    uint64_t kvReadErr = 0, kvCommitErr = 0, kvMaybe = 0, kvPart = 0;
    for (auto &m : mgmtds_) {
      const auto &st = m->kv->stats();
      kvReadErr += st.readErrors;
      kvCommitErr += st.commitErrors;
      kvMaybe += st.maybeCommitted;
      kvPart += st.partitionErrors;
    }
    String versions;
    for (auto &s : storages_) versions += fmt::format(" {}=v{}", s->name, s->version.toUnderType());
    versions += fmt::format(
        " rollbackAnswers {} adminRotations {} targets added {} removed {} replacements {} chains created {}; admin",
        rollbackAnswers_.load(),
        adminRotations_,
        targetsAdded_,
        targetsRemoved_,
        replacements_,
        admin_->createdChains.size());
    for (const auto &[op, st] : admin_->stats) versions += fmt::format(" {}={}/{}", op, st.first, st.first + st.second);
    versions +=
        fmt::format("; ec resyncs {}/{} restarts {} enableRejected {} lostBackups {} forceRemoves {} rotations {}",
                    ec_->completed.size(),
                    ec_->started,
                    ec_->restarts,
                    ec_->enableRejected,
                    ec_->lostBackups,
                    forceRemoves_,
                    ecRotations_);
    for (const auto &[op, st] : ec_->stats) versions += fmt::format(" {}={}/{}", op, st.first, st.first + st.second);
    for (auto &c : clients_) {
      String errors;
      for (auto [code, n] : c->refreshErrors) errors += fmt::format(" {}:{}", StatusCode::toString(code), n);
      versions += fmt::format(" {}=v{}(refresh {}, failed{})", c->name, c->held().toUnderType(), c->refreshes, errors);
    }
    XLOGF(CRITICAL,
          "chaos seed {} steps {}{} profile {}: commits {} leaseEpochs {} storedVersion {} kills {} dualPrimarySamples "
          "{} kv faults "
          "read {} commit {} maybeCommitted {} partitioned {}; staleAnswers {}; client answers {}; "
          "follower answers {}/{}; staleSlot asked {} answered {} refused {}; untrustedSlot asked {} answered {}; "
          "stallLease lost leases {};{} "
          "violations {}",
          opts_.seed,
          step_.load(),
          opts_.wildSkew ? " (wild skew)" : "",
          magic_enum::enum_name(opts_.profile),
          commits_,
          leaseEpochs_,
          lastStoredVersion_.toUnderType(),
          kills_,
          dualPrimarySamples_,
          kvReadErr,
          kvCommitErr,
          kvMaybe,
          kvPart,
          staleAnswers_.load(),
          clientAnswers_.load(),
          followerAnswers_.load(),
          followerAsked_.load(),
          staleSlotAsked_.load(),
          staleSlotAnswered_.load(),
          staleSlotRefused_.load(),
          untrustedSlotAsked_.load(),
          untrustedSlotAnswered_.load(),
          stallLeaseLostLeases_.load(),
          versions,
          violations_.size());
  }

  Options opts_;
  std::mt19937_64 rng_;
  std::atomic<int> step_{0};
  int64_t baseUs_ = 0;
  std::atomic<int64_t> virtualUs_{0};

  CPUExecutorGroup executor_{8, "chaos"};
  std::shared_ptr<kv::MemKVEngine> store_;
  std::shared_ptr<CommitHook> hook_;
  std::vector<std::unique_ptr<SimMgmtd>> mgmtds_;
  std::vector<std::unique_ptr<SimStorage>> storages_;
  std::vector<std::unique_ptr<SimClient>> clients_;
  std::unique_ptr<SimAdmin> admin_;
  std::unique_ptr<SimEcWorker> ec_;
  Observer relayProbe_;
  std::vector<std::pair<String, folly::SemiFuture<folly::Unit>>> inflight_;

  std::mutex linkMu_;
  std::set<std::pair<flat::NodeId, flat::NodeId>> cutLinks_;

  // Commit checker state; guarded by the commit hook mutex.
  flat::RoutingInfoVersion lastStoredVersion_{0};
  std::map<flat::ChainId, flat::ChainInfo> lastStoredChains_;
  uint64_t commits_ = 0;
  uint64_t leaseEpochs_ = 0;
  std::pair<flat::NodeId, UtcTime> lastLeaseEpoch_{};

  std::mutex contentMu_;
  std::map<flat::RoutingInfoVersion, std::pair<String, size_t>> contentByVersion_;

  std::mutex violationMu_;
  std::vector<Violation> violations_;
  std::deque<String> recentCommits_;
  bool dumpedCommits_ = false;
  String currentCommit_;
  uint64_t kills_ = 0;
  uint64_t dualPrimarySamples_ = 0;
  std::atomic<uint64_t> staleAnswers_{0};
  std::atomic<uint64_t> clientAnswers_{0};
  std::atomic<uint64_t> rollbackAnswers_{0};

  // Bumped before anything that can change whether a mgmtd trusts itself primary: time moving on, a
  // clock skew change, the start of an ExtendLease round. See routeGetRoutingInfo.
  std::atomic<uint64_t> trustEpoch_{0};
  std::atomic<uint64_t> followerAnswers_{0};  // answers a mgmtd gave while not trusting itself primary
  std::atomic<uint64_t> followerAsked_{0};    // requests it got then that it may answer
  // The single mgmtd that trusted itself primary at the last barrier, 0 if none or several.
  std::atomic<uint32_t> singlePrimaryId_{0};
  // Requests to a follower whose own lease slot had expired while a single primary existed, and how
  // they ended: the window the stored-lease read is about.
  std::atomic<uint64_t> staleSlotAsked_{0};
  std::atomic<uint64_t> staleSlotAnswered_{0};
  std::atomic<uint64_t> staleSlotRefused_{0};
  std::atomic<uint64_t> untrustedSlotAsked_{0};
  std::atomic<uint64_t> untrustedSlotAnswered_{0};
  std::atomic<uint64_t> stallLeaseLostLeases_{0};  // stalls that made the node lose its lease
  std::mutex servedMu_;
  std::set<flat::RoutingInfoVersion> primaryServed_;  // versions of the snapshots primaries answered with

  std::map<flat::TargetId, UtcTime> lastStoredDisable_;           // guarded by the commit hook mutex
  std::map<std::pair<uint32_t, uint32_t>, String> storedTables_;  // guarded by the commit hook mutex
  std::atomic<uint32_t> rotatingChain_{0};                        // chain of the admin rotateLastSrv in flight
  std::atomic<uint32_t> ecOpChain_{0};  // chain of the EC worker's FORCE_REMOVE or RotateLastSrv in flight
  uint64_t forceRemoves_ = 0;
  uint64_t ecRotations_ = 0;
  uint64_t targetsAdded_ = 0;
  uint64_t targetsRemoved_ = 0;
  uint64_t replacements_ = 0;
  uint32_t nextTargetSeq_ = 0;
  uint64_t adminRotations_ = 0;
  std::mutex configMu_;
  std::map<flat::ConfigVersion, std::pair<String, String>> configByVersion_;

  std::mutex sampleMu_;
  std::deque<PrimarySample> primarySamples_;
};

MgmtdOperator *SimStub::route() { return cluster_.route(from_, to_); }

CoTryTask<GetRoutingInfoRsp> PeerStub::getRoutingInfo(const GetRoutingInfoReq &req, bool) {
  co_return co_await cluster_.routeGetRoutingInfo(from_, to_, req);
}

CoTryTask<GetRoutingInfoRsp> PeerStub::getRoutingInfoForRelay(const GetRoutingInfoReq &req, bool) {
  auto res = co_await cluster_.routeGetRoutingInfo(from_, to_, req, /*forRelay=*/true);
  if (res && res->info && cluster_.dropsFullFetch(from_))
    co_return makeError(RPCCode::kTimeout, "chaos: full routing info lost");
  co_return res;
}

CoTryTask<GetRoutingInfoRsp> ClientStub::getRoutingInfo(const GetRoutingInfoReq &req, bool) {
  auto sentAt = SteadyClock::now();
  auto res = co_await cluster_.routeGetRoutingInfo(client_.id, to_, req);
  co_return co_await cluster_.checkClientAnswer(client_, req, to_, sentAt, std::move(res));
}

void setProfile(Options &opts, Profile p) {
  opts.profile = p;
  opts.rates = ratesFor(p);
  if (p == Profile::Routing) opts.clients = 8;
}

// MGMTD_CHAOS_PROFILE=<mixed|routing|admin|replace|failover|chains|ec> overrides the profile of a test.
void runSeeds(Options base, std::vector<uint64_t> defaultSeeds) {
  base.steps = envOr("MGMTD_CHAOS_STEPS", base.steps);
  if (const char *name = std::getenv("MGMTD_CHAOS_PROFILE"); name && *name) {
    auto p = profileFromName(name);
    ASSERT_TRUE(p.has_value()) << "unknown MGMTD_CHAOS_PROFILE " << name;
    setProfile(base, *p);
  }
  for (auto seed : seedsFromEnv(defaultSeeds)) {
    auto opts = base;
    opts.seed = seed;
    Cluster cluster(opts);
    cluster.run();
    for (const auto &v : cluster.violations())
      ADD_FAILURE() << fmt::format("seed {} step {}: {}", seed, v.step, v.what);
  }
}

TEST(MgmtdChaos, BoundedSkew) { runSeeds(Options{}, {1, 2, 3}); }

TEST(MgmtdChaos, WildSkew) {
  Options opts;
  opts.wildSkew = true;
  runSeeds(opts, {101});
}

// One short seed of each focused profile per pipeline; the nightly job runs many of each.
TEST(MgmtdChaos, FocusedProfiles) {
  for (auto *env : {"MGMTD_CHAOS_SEEDS", "MGMTD_CHAOS_PROFILE"})
    if (const char *v = std::getenv(env); v && *v) GTEST_SKIP() << env << " is set: run BoundedSkew with a profile";
  uint64_t seed = 11;
  for (auto p : {Profile::Routing, Profile::Admin, Profile::Replace, Profile::Failover, Profile::Chains, Profile::Ec}) {
    Options opts;
    setProfile(opts, p);
    runSeeds(opts, {seed++});
  }
}

}  // namespace
}  // namespace hf3fs::mgmtd::chaos
