#include "Stat.h"

#include <cstdlib>
#include <fmt/chrono.h>
#include <folly/Conv.h>
#include <folly/experimental/coro/Collect.h>
#include <folly/experimental/coro/Sleep.h>
#include <folly/json.h>
#include <folly/logging/xlog.h>
#include <fstream>
#include <iostream>
#include <mutex>
#include <ostream>

#include "AdminEnv.h"
#include "client/cli/common/Dispatcher.h"
#include "client/cli/common/Utils.h"
#include "client/storage/StorageClient.h"
#include "client/storage/blob/StorageClientBlobImpl.h"
#include "common/serde/Serde.h"
#include "common/utils/Result.h"
#include "common/utils/Status.h"
#include "common/utils/StringUtils.h"
#include "common/utils/Transform.h"
#include "fbs/meta/Common.h"
#include "fbs/meta/FileOperation.h"
#include "fbs/meta/Schema.h"
#include "fbs/mgmtd/MgmtdTypes.h"
#include "fmt/core.h"
#include "scn/scan/scan.h"
#include "scn/tuple_return/tuple_return.h"

namespace hf3fs::client::cli {
namespace {
struct StatOpts {
  bool displayLayout = true;
  bool displayChainList = false;
  bool displayChunks = false;
  bool displayAllChunks = false;
  bool displayBlobs = false;
};

auto getParser() {
  argparse::ArgumentParser parser("stat");
  parser.add_argument("path");
  parser.add_argument("-L", "--follow-link").default_value(false).implicit_value(true);
  parser.add_argument("--display-layout")
      .default_value(true)
      .implicit_value(true)
      .help("Show stored layout parameters (default; kept for compatibility); does not resolve chains");
  parser.add_argument("--no-display-layout")
      .default_value(false)
      .implicit_value(true)
      .help("Hide stored layout parameters; independent of --display-chain-list");
  parser.add_argument("--display-chain-list")
      .default_value(false)
      .implicit_value(true)
      .help("Expand and resolve actual chain IDs using routing info (off by default)");
  parser.add_argument("--display-chunks").default_value(false).implicit_value(true);
  parser.add_argument("--display-all-chunks").default_value(false).implicit_value(true);
  parser.add_argument("--display-blobs").default_value(false).implicit_value(true);
  parser.add_argument("--inode").default_value(false).implicit_value(true);
  parser.add_argument("-o", "--output");
  parser.add_argument("-r", "--recursive").default_value(false).implicit_value(true);
  parser.add_argument("-t", "--threads").default_value(uint32_t(16)).scan<'u', uint32_t>();
  parser.add_argument("-c", "--concurrency").default_value(uint32_t(2048)).scan<'u', uint32_t>();
  return parser;
}

auto format(auto v) { return fmt::format("{}", v); }

void printLayout(Dispatcher::OutputTable &table, const meta::Layout &layout) {
  table.push_back({"Layout-ChainTable", std::to_string(layout.tableId)});
  table.push_back({"Layout-ChainTableVersion", std::to_string(layout.tableVersion)});
  table.push_back({"Layout-ChunkSize", std::to_string(layout.chunkSize)});
  table.push_back({"Layout-StripeSize", std::to_string(layout.stripeSize)});
  table.push_back({"Layout-StripeQuotaChunks", std::to_string(layout.stripeQuotaChunks)});
  table.push_back({"Layout-StripeGrowthFactor", std::to_string(layout.stripeGrowthFactor)});
  table.push_back({"Layout-Type", std::string(magic_enum::enum_name(layout.type()))});
  // Count stored descriptors without expanding a ChainRange's shuffled array.
  const auto *list = std::get_if<meta::Layout::ChainList>(&layout.chains);
  const size_t count = list ? list->chainIndexes.size() : (layout.empty() ? 0 : layout.stripeSize);
  table.push_back({"Layout-ChainCount", std::to_string(count)});
}

Result<Void> printChainList(Dispatcher::OutputTable &table, const flat::RoutingInfo &ri, const meta::Layout &layout) {
  std::vector<String> chains;
  for (auto index : layout.getChainIndexList()) {
    auto cid = ri.getChainId({layout.tableId, layout.tableVersion, index});
    if (!cid) return makeError(MgmtdClientCode::kRoutingInfoNotReady);
    chains.push_back(fmt::format("{}", *cid));
  }
  table.push_back({"Layout-Chains", fmt::format("[{}]", fmt::join(chains, ", "))});
  return Void{};
}

Result<Void> printChunks(Dispatcher::OutputTable &table,
                         const flat::RoutingInfo &ri,
                         const meta::Layout &layout,
                         std::map<flat::ChainId, meta::FileOperation::QueryResult> chunks,
                         bool displayAllChunks) {
  size_t totalLength = 0;
  size_t totalChunkLength = 0;
  table.push_back({"Chain", "last chunk", "last chunk len", "last offset"});
  if (displayAllChunks) {
    table.push_back({"total chunks", "total chunks len"});
  }
  const auto &chainIndexes = layout.getChainIndexList();
  for (auto index : chainIndexes) {
    auto cid = ri.getChainId({layout.tableId, layout.tableVersion, index});
    if (!cid) {
      return makeError(MgmtdClientCode::kRoutingInfoNotReady);
    }
    if (chunks.contains(*cid)) {
      auto chunk = chunks.find(*cid)->second;
      table.push_back({format(*cid), format(chunk.lastChunk), format(chunk.lastChunkLen), format(chunk.length)});
      if (displayAllChunks) {
        table.push_back({format(chunk.totalNumChunks), format(chunk.totalChunkLen)});
      }
      totalChunkLength += chunk.totalChunkLen;
      totalLength = std::max(chunk.length, totalLength);
    } else {
      table.push_back({format(*cid), "0", "0", "0"});
      if (displayAllChunks) {
        table.push_back({"0", "0"});
      }
    }
  }

  if (displayAllChunks) {
    table.push_back({"total",
                     format(totalLength),
                     format(totalChunkLength),
                     format((int64_t)totalLength - (int64_t)totalChunkLength)});
  } else {
    table.push_back({"total", format(totalLength)});
  }

  return Void{};
}

// Count CR vs EC blobs of a file by listing all blobs along its chains.
CoTryTask<std::pair<size_t, size_t>> countBlobs(AdminEnv &env, const flat::RoutingInfo &ri, const meta::Inode &o) {
  std::vector<flat::ChainId> chains;
  auto chainIndexList = o.asFile().layout.getChainIndexList();
  for (auto chainIndex : chainIndexList) {
    auto ref = flat::ChainRef(o.asFile().layout.tableId, o.asFile().layout.tableVersion, chainIndex);
    auto cid = ri.getChainId(ref);
    if (!cid) {
      auto msg = fmt::format("Cannot find ChainId by {}", ref);
      XLOG(ERR, msg);
      co_return makeError(MgmtdClientCode::kRoutingInfoNotReady, msg);
    }
    chains.push_back(*cid);
  }

  auto client = std::dynamic_pointer_cast<storage::client::blob::StorageClientBlobImpl>(env.storageClientGetter());
  if (!client) {
    co_return makeError(StatusCode::kInvalidArg, "not blob client");
  }

  size_t numEC = 0;
  size_t numCR = 0;
  for (auto chain : chains) {
    auto range = meta::ChunkId::range(o.id, o.asFile().layout.version);
    auto blobIdRange = storage::ChunkIdRange{storage::ChunkId(range->first), storage::ChunkId(range->second), 128};
    while (true) {
      auto blobs =
          co_await client->listBlobs(chain, blobIdRange.begin, blobIdRange.end, blobIdRange.maxNumChunkIdsToProcess);
      CO_RETURN_ON_ERROR(blobs);
      for (auto &blob : blobs->blobs) {
        if (blob.blobMeta) {
          numEC++;
        }
        if (blob.data) {
          numCR++;
        }
      }
      if (blobs->nextRange) {
        blobIdRange = *blobs->nextRange;
      } else {
        break;
      }
    }
  }
  co_return std::make_pair(numEC, numCR);
}

// Build a structured JSON object for a single inode, honoring the same display
// options as the table output. The base fields come from the serde form of the
// inode. Stored layout metadata needs no routing; only explicit chain/chunk/blob
// options perform routing resolution or storage IO.
CoTryTask<folly::dynamic> buildStatJson(AdminEnv &env,
                                        const flat::RoutingInfo *ri,
                                        const meta::Inode &o,
                                        const Path &path,
                                        const StatOpts &opts) {
  folly::dynamic obj = folly::parseJson(serde::toJsonString(o));
  if (!path.empty()) {
    obj["path"] = path.native();
  }
  const auto *layout = o.isFile() ? &o.asFile().layout : (o.isDirectory() ? &o.asDirectory().layout : nullptr);
  if (layout && opts.displayLayout) {
    // Preserve the stored layout before replacing serde's type/value envelope.
    // Moving it avoids serializing the layout (including pinned indices) twice.
    auto layoutJson = std::move(obj["type"]["value"]["layout"]);
    obj["layout"] = std::move(layoutJson);
  }
  obj["type"] = std::string(magic_enum::enum_name(o.getType()));
  obj["inode"] = o.id.toHexString();

  if ((opts.displayChainList || opts.displayChunks || opts.displayAllChunks || opts.displayBlobs) && !ri) {
    co_return makeError(MgmtdClientCode::kRoutingInfoNotReady);
  }
  if (layout && opts.displayChainList) {
    folly::dynamic chains = folly::dynamic::array;
    for (auto index : layout->getChainIndexList()) {
      auto cid = ri->getChainId({layout->tableId, layout->tableVersion, index});
      if (!cid) co_return makeError(MgmtdClientCode::kRoutingInfoNotReady);
      chains.push_back((int64_t)cid->toUnderType());
    }
    obj["chains"] = std::move(chains);
  }
  if (o.isFile()) {
    const auto &layout = o.asFile().layout;
    if (opts.displayChunks || opts.displayAllChunks) {
      meta::FileOperation fop(*env.storageClientGetter(), *ri, env.userInfo, o);
      auto result = co_await fop.queryChunksByChain(opts.displayAllChunks, false);
      CO_RETURN_ON_ERROR(result);
      folly::dynamic chunks = folly::dynamic::array;
      for (auto index : layout.getChainIndexList()) {
        auto cid = ri->getChainId({layout.tableId, layout.tableVersion, index});
        if (!cid) {
          co_return makeError(MgmtdClientCode::kRoutingInfoNotReady);
        }
        folly::dynamic c = folly::dynamic::object();
        c["chainId"] = (int64_t)cid->toUnderType();
        if (result->contains(*cid)) {
          const auto &chunk = result->find(*cid)->second;
          c["lastChunk"] = (int64_t)chunk.lastChunk;
          c["lastChunkLen"] = (int64_t)chunk.lastChunkLen;
          c["length"] = (int64_t)chunk.length;
          if (opts.displayAllChunks) {
            c["totalNumChunks"] = (int64_t)chunk.totalNumChunks;
            c["totalChunkLen"] = (int64_t)chunk.totalChunkLen;
          }
        }
        chunks.push_back(std::move(c));
      }
      obj["chunks"] = std::move(chunks);
    }
    if (opts.displayBlobs) {
      auto counts = co_await countBlobs(env, *ri, o);
      CO_RETURN_ON_ERROR(counts);
      auto [numEC, numCR] = *counts;
      folly::dynamic blobs = folly::dynamic::object();
      blobs["ec"] = (int64_t)numEC;
      blobs["total"] = (int64_t)(numEC + numCR);
      obj["blobs"] = std::move(blobs);
    }
  }
  co_return obj;
}

// Concurrently walk a directory tree, writing one JSON object per inode (JSONL)
// to the provided output stream. Mirrors the executor + semaphore structure of
// RecursiveChownTask.
class RecursiveStatTask {
 public:
  RecursiveStatTask(AdminEnv &env,
                    const flat::RoutingInfo *ri,
                    Path path,
                    StatOpts opts,
                    std::ostream &out,
                    uint32_t threadsNum,
                    uint32_t concurrency)
      : env_(env),
        ri_(ri),
        path_(std::move(path)),
        opts_(opts),
        out_(out),
        exec_(threadsNum),
        listSemaphore_(concurrency),
        statSemaphore_(concurrency) {}

  ~RecursiveStatTask() { exec_.join(); }

  CoTryTask<Dispatcher::OutputTable> run() {
    auto res = co_await env_.metaClientGetter()->stat(env_.userInfo, env_.currentDirId, path_, false);
    CO_RETURN_ON_ERROR(res);

    ++statTasks_;
    co_await statSemaphore_.co_wait();
    statInode(res.value(), path_).scheduleOn(&exec_).start();

    if (res->isDirectory()) {
      ++listTasks_;
      co_await listSemaphore_.co_wait();
      listDir(TaskArg{.ino = res->id, .path = path_}).scheduleOn(&exec_).start();
    }

    for (;;) {
      auto listTasks = listTasks_.load(std::memory_order_acquire);
      auto listDone =
          listTasksSuccess_.load(std::memory_order_acquire) + listTasksFailed_.load(std::memory_order_acquire);
      auto statTasks = statTasks_.load(std::memory_order_acquire);
      auto statDone =
          statTasksSuccess_.load(std::memory_order_acquire) + statTasksFailed_.load(std::memory_order_acquire);
      if (listTasks == listDone && statTasks == statDone) {
        break;
      }
      co_await folly::coro::sleep(std::chrono::seconds(1));
    }

    out_.flush();

    Dispatcher::OutputTable table;
    table.push_back({"listTasks", "listFailed", "statTasks", "statSuccess", "statFailed"});
    table.push_back({std::to_string(listTasks_.load()),
                     std::to_string(listTasksFailed_.load()),
                     std::to_string(statTasks_.load()),
                     std::to_string(statTasksSuccess_.load()),
                     std::to_string(statTasksFailed_.load())});
    co_return table;
  }

 private:
  struct TaskArg {
    meta::InodeId ino;
    Path path;
  };

  void writeLine(const folly::dynamic &obj) {
    auto line = folly::toJson(obj);
    std::lock_guard<std::mutex> lock(writeMutex_);
    out_ << line << '\n';
  }

  CoTask<void> statInode(meta::Inode inode, Path path) {
    SCOPE_EXIT { statSemaphore_.signal(); };
    auto res = co_await buildStatJson(env_, ri_, inode, path, opts_);
    if (res.hasError()) {
      XLOGF(ERR, "stat inode {} {} failed: {}", inode.id, path, res.error());
      ++statTasksFailed_;
      co_return;
    }
    writeLine(res.value());
    ++statTasksSuccess_;
  }

  CoTask<void> listDir(TaskArg arg) {
    SCOPE_EXIT { listSemaphore_.signal(); };
    std::list<TaskArg> pending;
    co_await listDir(arg, pending);
    co_await listDir(pending);
  }

  CoTask<void> listDir(std::list<TaskArg> &pending) {
    while (!pending.empty()) {
      auto &arg = pending.front();
      if (listSemaphore_.try_wait()) {
        listDir(std::move(arg)).scheduleOn(&exec_).start();
      } else {
        co_await listDir(arg, pending);
      }
      pending.pop_front();
    }
  }

  CoTask<void> listDir(const TaskArg &arg, std::list<TaskArg> &pending) {
    auto metaClient = env_.metaClientGetter();
    String prev;
    while (true) {
      auto res = co_await metaClient->list(env_.userInfo, arg.ino, std::nullopt, prev, 0, /*needStatus=*/true);
      if (res.hasError()) {
        XLOGF(ERR, "list inode {} {} failed: {}", arg.ino, arg.path, res.error());
        ++listTasksFailed_;
        co_return;
      }

      for (size_t i = 0; i < res->entries.size(); ++i) {
        const auto &entry = res->entries[i];
        auto nextPath = arg.path / entry.name;

        if (i < res->inodes.size()) {
          ++statTasks_;
          co_await statSemaphore_.co_wait();
          statInode(res->inodes[i], nextPath).scheduleOn(&exec_).start();
        }

        if (entry.isDirectory()) {
          ++listTasks_;
          if (listSemaphore_.try_wait()) {
            listDir(TaskArg{.ino = entry.id, .path = nextPath}).scheduleOn(&exec_).start();
          } else {
            pending.push_back(TaskArg{.ino = entry.id, .path = nextPath});
          }
        }
      }

      if (res->more) {
        prev = res->entries.back().name;
      } else {
        break;
      }
    }
    ++listTasksSuccess_;
  }

  AdminEnv &env_;
  const flat::RoutingInfo *ri_;
  Path path_;
  StatOpts opts_;
  std::ostream &out_;
  std::mutex writeMutex_;

  folly::CPUThreadPoolExecutor exec_;
  folly::fibers::Semaphore listSemaphore_;
  folly::fibers::Semaphore statSemaphore_;

  std::atomic<int64_t> listTasks_ = 0;
  std::atomic<int64_t> listTasksSuccess_ = 0;
  std::atomic<int64_t> listTasksFailed_ = 0;
  std::atomic<int64_t> statTasks_ = 0;
  std::atomic<int64_t> statTasksSuccess_ = 0;
  std::atomic<int64_t> statTasksFailed_ = 0;
};

CoTryTask<Dispatcher::OutputTable> handleStat(IEnv &ienv,
                                              const argparse::ArgumentParser &parser,
                                              const Dispatcher::Args &args) {
  auto &env = dynamic_cast<AdminEnv &>(ienv);
  ENSURE_USAGE(args.empty());
  Dispatcher::OutputTable table;

  auto path = parser.get<std::string>("path");
  auto followLastSymlink = parser.get<bool>("-L");
  auto displayLayout = parser.get<bool>("--display-layout") && !parser.get<bool>("--no-display-layout");
  auto displayChainList = parser.get<bool>("--display-chain-list");
  auto displayChunks = parser.get<bool>("--display-chunks");
  auto displayAllChunks = parser.get<bool>("--display-all-chunks");
  auto displayBlobs = parser.get<bool>("--display-blobs");
  auto inode = parser.get<bool>("--inode");
  auto output = parser.present<std::string>("--output");
  auto recursive = parser.get<bool>("--recursive");
  auto threadsNum = parser.get<uint32_t>("-t");
  auto concurrency = parser.get<uint32_t>("-c");

  StatOpts opts{
      .displayLayout = displayLayout,
      .displayChainList = displayChainList,
      .displayChunks = displayChunks,
      .displayAllChunks = displayAllChunks,
      .displayBlobs = displayBlobs,
  };

  std::shared_ptr<const flat::RoutingInfo> routingInfo;
  if (displayChainList || displayChunks || displayAllChunks || displayBlobs) {
    auto mgmtd = env.mgmtdClientGetter();
    if (!mgmtd) co_return makeError(MgmtdClientCode::kRoutingInfoNotReady);
    CO_RETURN_ON_ERROR(co_await mgmtd->refreshRoutingInfo(/*force=*/true));
    auto snapshot = mgmtd->getRoutingInfo();
    routingInfo = snapshot ? snapshot->raw() : nullptr;
    if (!routingInfo) co_return makeError(MgmtdClientCode::kRoutingInfoNotReady);
  }

  if (recursive) {
    ENSURE_USAGE(!inode, "--recursive cannot be combined with --inode");
    std::optional<std::ofstream> file;
    if (output) {
      file.emplace(*output);
      if (!file->is_open()) {
        co_return makeError(StatusCode::kInvalidArg, fmt::format("failed to open output file: {}", *output));
      }
    }
    std::ostream &out = output ? static_cast<std::ostream &>(*file) : std::cout;
    auto task =
        std::make_unique<RecursiveStatTask>(env, routingInfo.get(), Path(path), opts, out, threadsNum, concurrency);
    co_return co_await task->run();
  }

  Result<meta::Inode> res = makeError(StatusCode::kInvalidArg);
  if (inode) {
    auto [r, v] = scn::scan_tuple<uint64_t>(path, "{:i}");
    if (!r) co_return makeError(StatusCode::kInvalidArg, fmt::format("invalid inodeid: {}", r.error().msg()));
    res = co_await env.metaClientGetter()->stat(env.userInfo, meta::InodeId(v), std::nullopt, followLastSymlink);
  } else {
    res = co_await env.metaClientGetter()->stat(env.userInfo, env.currentDirId, Path(path), followLastSymlink);
  }
  CO_RETURN_ON_ERROR(res);

  const auto &o = res.value();

  if (output) {
    auto json = co_await buildStatJson(env, routingInfo.get(), o, Path(path), opts);
    CO_RETURN_ON_ERROR(json);
    std::ofstream file(*output);
    if (!file.is_open()) {
      co_return makeError(StatusCode::kInvalidArg, fmt::format("failed to open output file: {}", *output));
    }
    file << folly::toJson(*json) << '\n';
  }

  // table.push_back({"Path", path});
  table.push_back({String("Type"), String(magic_enum::enum_name(o.getType()))});
  table.push_back({"Inode", o.id.toHexString()});
  table.push_back({"NLink", folly::to<std::string>(o.nlink)});
  table.push_back({"Permission", fmt::format("{:04o}", o.acl.perm.toUnderType())});
  table.push_back({"IFlags", fmt::format("0x{:08x}", o.acl.iflags.toUnderType())});
  table.push_back({"Uid", std::to_string(o.acl.uid)});
  table.push_back({"Gid", std::to_string(o.acl.gid)});
  if (o.originalOwner) table.push_back({"OriginalOwner", std::to_string(*o.originalOwner)});
  table.push_back({"Access", o.atime.YmdHMS()});
  table.push_back({"Change", o.ctime.YmdHMS()});
  table.push_back({"Modified", o.mtime.YmdHMS()});
  switch (o.getType()) {
    case meta::InodeType::File: {
      table.push_back({"Length", fmt::format("{}@{}", o.asFile().length, o.asFile().truncateVer)});
      table.push_back({"DynamicStripe", fmt::format("{}", o.asFile().dynStripe)});
      if (displayLayout) printLayout(table, o.asFile().layout);
      if (displayChainList) CO_RETURN_ON_ERROR(printChainList(table, *routingInfo, o.asFile().layout));
      if (displayChunks || displayAllChunks) {
        meta::FileOperation fop(*env.storageClientGetter(), *routingInfo, env.userInfo, o);
        auto result = co_await fop.queryChunksByChain(displayAllChunks, false);
        CO_RETURN_ON_ERROR(result);
        CO_RETURN_ON_ERROR(printChunks(table, *routingInfo, o.asFile().layout, *result, displayAllChunks));
      }
      if (displayBlobs) {
        auto counts = co_await countBlobs(env, *routingInfo, o);
        CO_RETURN_ON_ERROR(counts);
        auto [numEC, numCR] = *counts;
        table.push_back({"EC", fmt::format("{}/{}", numEC, numEC + numCR)});
      }
      break;
    }
    case meta::InodeType::Directory:
      table.push_back({"ParentInode", o.asDirectory().parent.toHexString()});
      if (displayLayout) printLayout(table, o.asDirectory().layout);
      if (displayChainList) CO_RETURN_ON_ERROR(printChainList(table, *routingInfo, o.asDirectory().layout));
      break;
    case meta::InodeType::Symlink:
      table.push_back({"Target", o.asSymlink().target.native()});
      break;
    case meta::InodeType::Special:
      table.push_back({"Kind", String(magic_enum::enum_name(o.asSpecial().kind))});
      break;
  }
  co_return table;
}
}  // namespace

CoTryTask<void> registerStatHandler(Dispatcher &dispatcher) {
  co_return co_await dispatcher.registerHandler(getParser, handleStat);
}
}  // namespace hf3fs::client::cli
