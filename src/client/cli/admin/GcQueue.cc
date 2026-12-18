#include "GcQueue.h"

#include <folly/Random.h>
#include <folly/String.h>
#include <limits>
#include <set>
#include <string>
#include <vector>

#include "AdminEnv.h"
#include "client/cli/common/Dispatcher.h"
#include "client/cli/common/Utils.h"
#include "common/kv/ITransaction.h"
#include "common/kv/WithTransaction.h"
#include "common/utils/MagicEnum.hpp"
#include "common/utils/Size.h"
#include "fdb/FDBRetryStrategy.h"
#include "meta/components/GcLegacyQueues.h"
#include "meta/components/GcQueues.h"
#include "meta/components/InodeIdAllocator.h"
#include "meta/components/MetadataWriter.h"

namespace hf3fs::client::cli {
namespace {

using meta::server::GcQueues;

kv::FDBRetryStrategy getRetryStrategy() { return kv::FDBRetryStrategy({1_s, 10, false}); }

// Keep each value below FDB's value limit and each transaction below its 10MB limit.
constexpr size_t kPaddingValueSize = 64 * 1024;
constexpr size_t kPaddingEntriesPerTxn = 64;
constexpr size_t kMaxPaddingBytes = (size_t(std::numeric_limits<uint32_t>::max()) + 1) * kPaddingValueSize;

Result<GcQueues::Type> parseType(std::string_view name) {
  for (auto type : magic_enum::enum_values<GcQueues::Type>()) {
    if (GcQueues::typeName(type) == name || magic_enum::enum_name(type) == name) return type;
  }
  std::string names;
  for (auto type : magic_enum::enum_values<GcQueues::Type>()) {
    if (!names.empty()) names += ", ";
    names += GcQueues::typeName(type);
  }
  return makeError(StatusCode::kInvalidArg, fmt::format("unknown GC queue type {}; one of {}", name, names));
}

// The queues selected by --node/--type/--shard, in key order.
Result<std::vector<GcQueues::QueueId>> selectQueues(const argparse::ArgumentParser &parser) {
  auto node = flat::NodeId(parser.get<uint32_t>("--node"));
  std::vector<GcQueues::Type> types;
  if (auto name = parser.present<std::string>("--type")) {
    auto type = parseType(*name);
    RETURN_ON_ERROR(type);
    types.push_back(*type);
  } else {
    for (auto type : magic_enum::enum_values<GcQueues::Type>()) types.push_back(type);
  }
  auto shard = parser.present<size_t>("--shard");
  std::vector<GcQueues::QueueId> ids;
  for (auto type : types) {
    for (size_t i = 0; i < GcQueues::shards(type); ++i) {
      if (!shard || *shard == i) ids.push_back({node, type, i});
    }
  }
  if (ids.empty()) return makeError(StatusCode::kInvalidArg, "no such queue shard");
  return ids;
}

void addSelectors(argparse::ArgumentParser &parser) {
  parser.add_argument("--node").required().scan<'u', uint32_t>().help("meta node that owns the queues");
  parser.add_argument("--type").help("queue type, e.g. entry-file; all types when absent");
  parser.add_argument("--shard").scan<'u', size_t>().help("shard index; all shards when absent");
}

auto listParser() {
  argparse::ArgumentParser parser("gc-queue-list");
  addSelectors(parser);
  parser.add_argument("-l", "--limit").default_value(256).scan<'i', int>();
  parser.add_argument("--prev-hex").help("continue after this task key (hex), single queue only");
  parser.add_argument("--summary").default_value(false).implicit_value(true).help("count tasks only");
  return parser;
}

struct Describe {
  std::string operator()(const meta::GcPendingFile &) const { return "pending file"; }
  std::string operator()(const meta::GcFileBatch &p) const {
    return fmt::format("{} files, priority {}", p.files.size(), p.priority);
  }
  std::string operator()(const meta::GcDirectory &p) const {
    return fmt::format("directories={}", p.directories.size());
  }
  std::string operator()(const meta::GcBlob &p) const { return p.sweepStarted ? "blob sweep-started" : "blob"; }
};

struct Representative {
  meta::InodeId operator()(const meta::GcPendingFile &p) const { return p.inode; }
  meta::InodeId operator()(const meta::GcFileBatch &p) const {
    return p.files.empty() ? meta::InodeId() : p.files.front().id;
  }
  meta::InodeId operator()(const meta::GcDirectory &p) const {
    return p.directories.empty() ? meta::InodeId() : p.directories.front().dir;
  }
  meta::InodeId operator()(const meta::GcBlob &p) const { return p.dir; }
};

// The first eight bytes of a versionstamp contain the commit version.
int64_t commitVersion(const kv::Versionstamp &stamp) {
  int64_t version = 0;
  for (size_t i = 0; i < 8; ++i) version = (version << 8) | stamp[i];
  return version;
}

CoTryTask<Dispatcher::OutputTable> handleList(IEnv &ienv,
                                              const argparse::ArgumentParser &parser,
                                              const Dispatcher::Args &args) {
  auto &env = dynamic_cast<AdminEnv &>(ienv);
  ENSURE_USAGE(args.empty());
  auto ids = selectQueues(parser);
  CO_RETURN_ON_ERROR(ids);
  auto limit = std::max(1, parser.get<int>("-l"));
  std::string prev;
  if (auto hex = parser.present<std::string>("--prev-hex")) {
    ENSURE_USAGE(ids->size() == 1, "--prev-hex needs --type and --shard");
    ENSURE_USAGE(folly::unhexlify(*hex, prev));
  }
  bool summary = parser.get<bool>("--summary");
  Dispatcher::OutputTable table;
  if (summary) {
    table.push_back({"Node", "Type", "Shard", "Tasks"});
  } else {
    table.push_back({"Type", "Shard", "Time", "Version", "Task", "Inode", "Key"});
  }
  auto engine = env.kvEngineGetter();
  for (auto id : *ids) {
    auto txn = engine->createReadonlyTransaction();
    if (summary) {
      size_t count = 0;
      bool more = false;
      std::string cursor = prev;
      while (true) {
        auto pageLimit = std::min<size_t>(1024, limit - count);
        auto page = co_await GcQueues::list(*txn, id, cursor, "", pageLimit);
        CO_RETURN_ON_ERROR(page);
        count += page->size();
        if (page->size() < pageLimit) break;
        if (count >= static_cast<size_t>(limit)) {
          more = true;
          break;
        }
        cursor = page->back().taskKey;
      }
      table.push_back({fmt::format("{}", id.node.toUnderType()),
                       std::string(GcQueues::typeName(id.type)),
                       fmt::format("{}", id.shard),
                       more ? fmt::format(">={}", count) : fmt::format("{}", count)});
      continue;
    }
    auto page = co_await GcQueues::list(*txn, id, prev, "", limit);
    CO_RETURN_ON_ERROR(page);
    for (const auto &entry : *page) {
      auto time = GcQueues::timeOf(entry);
      table.push_back({std::string(GcQueues::typeName(id.type)),
                       fmt::format("{}", id.shard),
                       time ? fmt::format("{}", *time) : "-",
                       fmt::format("{}", commitVersion(GcQueues::versionstampOf(entry))),
                       std::visit(Describe{}, entry.payload),
                       std::visit(Representative{}, entry.payload).toHexString(),
                       folly::hexlify(entry.taskKey)});
    }
    if (page->size() == static_cast<size_t>(limit)) table.push_back({"..."});
  }
  co_return table;
}

auto padParser() {
  argparse::ArgumentParser parser("gc-queue-pad");
  addSelectors(parser);
  parser.add_argument("--bytes").default_value(std::string("10MB")).help("padding per queue, e.g. 10MB");
  parser.add_argument("--clear").default_value(false).implicit_value(true).help("remove the padding instead");
  return parser;
}

auto moveParser() {
  argparse::ArgumentParser parser("gc-queue-move");
  parser.add_description(
      "Move GC records without changing their queue format. The source meta process must remain "
      "stopped; destinations must support the queue format and have GC enabled.");
  addSelectors(parser);
  parser.add_argument("--legacy-queue").help("legacy GC-Node-N[.S] directory; mutually exclusive with --type/--shard");
  parser.add_argument("--to")
      .required()
      .nargs(argparse::nargs_pattern::at_least_one)
      .scan<'u', uint32_t>()
      .help("destination meta node IDs; multiple destinations receive tasks round-robin");
  parser.add_argument("--limit").scan<'u', size_t>().help("maximum queue records to move across all queues");
  parser.add_argument("--all").default_value(false).implicit_value(true).help("drain the selected queues");
  parser.add_argument("--dry-run").default_value(false).implicit_value(true).help("scan and report without writing");
  return parser;
}

CoTryTask<void> checkMoveNodes(IMgmtdClientForAdmin &mgmtd,
                               flat::NodeId sourceId,
                               const std::vector<flat::NodeId> &targets) {
  CO_RETURN_ON_ERROR(co_await mgmtd.refreshRoutingInfo(true, "gc_queue_move"));
  auto routing = mgmtd.getRoutingInfo();
  if (!routing || !routing->raw()) co_return makeError(MgmtdClientCode::kRoutingInfoNotReady);
  if (auto source = routing->getNode(sourceId)) {
    if (source->type != flat::NodeType::META ||
        (source->status != flat::NodeStatus::HEARTBEAT_FAILED && source->status != flat::NodeStatus::DISABLED)) {
      co_return makeError(StatusCode::kInvalidArg, "source must be a stopped meta server");
    }
  }
  for (auto id : targets) {
    auto target = routing->getNode(id);
    if (!target || target->type != flat::NodeType::META || target->status != flat::NodeStatus::HEARTBEAT_CONNECTED) {
      co_return makeError(StatusCode::kInvalidArg, fmt::format("destination {} is not an active meta server", id));
    }
  }
  co_return Void{};
}

CoTryTask<Dispatcher::OutputTable> handleMove(IEnv &ienv,
                                              const argparse::ArgumentParser &parser,
                                              const Dispatcher::Args &args) {
  using meta::server::DirEntry;
  using meta::server::GcLegacyQueues;
  auto &env = dynamic_cast<AdminEnv &>(ienv);
  ENSURE_USAGE(args.empty());
  auto source = flat::NodeId(parser.get<uint32_t>("--node"));
  auto legacy = parser.present<std::string>("--legacy-queue");
  auto limit = parser.present<size_t>("--limit");
  const bool dryRun = parser.get<bool>("--dry-run");
  ENSURE_USAGE(limit.has_value() != parser.get<bool>("--all"), "specify exactly one of --limit N and --all");
  ENSURE_USAGE(source && (!limit || *limit > 0), "source and limit must be positive");
  std::vector<flat::NodeId> targets;
  std::set<flat::NodeId> unique;
  for (auto id : parser.get<std::vector<uint32_t>>("--to")) {
    auto node = flat::NodeId(id);
    ENSURE_USAGE(node && node != source && unique.insert(node).second,
                 "targets must be distinct and exclude the source");
    targets.push_back(node);
  }
  std::vector<GcQueues::QueueId> queues;
  if (legacy) {
    ENSURE_USAGE(!parser.present<std::string>("--type") && !parser.present<size_t>("--shard"),
                 "--legacy-queue cannot be combined with --type/--shard");
    ENSURE_USAGE(GcLegacyQueues::owner(*legacy) == source, "legacy queue must belong to --node");
  } else {
    auto selected = selectQueues(parser);
    CO_RETURN_ON_ERROR(selected);
    queues = std::move(*selected);
  }

  auto mgmtd = env.mgmtdClientGetter();
  CO_RETURN_ON_ERROR(co_await checkMoveNodes(*mgmtd, source, targets));
  auto engine = env.kvEngineGetter();
  std::unique_ptr<meta::server::MetadataWriter> metadata;
  size_t count = 0;
  const size_t maximum = limit.value_or(std::numeric_limits<size_t>::max());
  auto run = [&]() -> CoTryTask<void> {
    std::optional<DirEntry> legacySource;
    std::vector<DirEntry> legacyTargets;
    if (legacy) {
      if (dryRun) {
        auto txn = engine->createReadWriteTransaction();
        // Without an allocator, open only reads and validates the queue directory.
        auto entry = co_await GcLegacyQueues::open(*txn, *legacy);
        CO_RETURN_ON_ERROR(entry);
        legacySource = std::move(*entry);
      } else {
        if (!env.controlKvEngineGetter) {
          co_return makeError(StatusCode::kInvalidConfig, "legacy moves require a safe cache control engine");
        }
        metadata =
            std::make_unique<meta::server::MetadataWriter>(engine, env.controlKvEngineGetter(), env.clientGetter);
        auto allocator = meta::server::InodeIdAllocator::create(engine);
        auto open = [&](kv::IReadWriteTransaction &txn) -> CoTryTask<void> {
          CO_RETURN_ON_ERROR(co_await checkMoveNodes(*mgmtd, source, targets));
          CO_RETURN_ON_ERROR(co_await metadata->refresh());
          auto entry = co_await GcLegacyQueues::open(txn, *legacy);
          CO_RETURN_ON_ERROR(entry);
          legacySource = std::move(*entry);
          legacyTargets.clear();
          for (auto target : targets) {
            auto destination =
                co_await GcLegacyQueues::open(txn, fmt::format("GC-Node-{}.1", target.toUnderType()), allocator.get());
            CO_RETURN_ON_ERROR(destination);
            legacyTargets.push_back(std::move(*destination));
          }
          co_return Void{};
        };
        CO_RETURN_ON_ERROR(co_await kv::WithTransaction(getRetryStrategy()).run(metadata->createTransaction(), open));
      }
    }

    // The queue classes own all key manipulation. This loop only selects a queue and
    // commits a bounded batch; unknown commit outcomes stop instead of selecting extra tasks.
    const size_t queueCount = legacy ? 1 : queues.size();
    for (size_t i = 0; i < queueCount && count < maximum; ++i) {
      std::string cursor;
      while (count < maximum) {
        const size_t batchLimit = std::min(GcQueues::kMoveBatchSize, maximum - count);
        if (dryRun) {
          auto read = [&](kv::IReadOnlyTransaction &txn) -> CoTryTask<size_t> {
            CO_RETURN_ON_ERROR(co_await checkMoveNodes(*mgmtd, source, targets));
            auto page = legacy ? co_await GcLegacyQueues::listRaw(txn, *legacySource, batchLimit, cursor)
                               : co_await GcQueues::listRaw(txn, queues[i], batchLimit, cursor);
            CO_RETURN_ON_ERROR(page);
            if (!page->kvs.empty()) cursor = page->kvs.back().key;
            co_return page->kvs.size();
          };
          auto scanned =
              co_await kv::WithTransaction(getRetryStrategy()).run(engine->createReadonlyTransaction(), read);
          CO_RETURN_ON_ERROR(scanned);
          if (!*scanned) break;
          count += *scanned;
        } else {
          auto move = [&](kv::IReadWriteTransaction &txn) -> CoTryTask<size_t> {
            CO_RETURN_ON_ERROR(co_await checkMoveNodes(*mgmtd, source, targets));
            if (metadata) {
              CO_RETURN_ON_ERROR(co_await metadata->refresh());
              co_return co_await GcLegacyQueues::move(txn, *legacySource, legacyTargets, batchLimit, count);
            }
            co_return co_await GcQueues::move(txn, queues[i], targets, batchLimit, count);
          };
          auto moved = co_await kv::WithTransaction(getRetryStrategy())
                           .run(metadata ? metadata->createTransaction() : engine->createReadWriteTransaction(), move);
          CO_RETURN_ON_ERROR(moved);
          if (!*moved) break;
          count += *moved;
        }
      }
    }
    co_return Void{};
  };
  auto result = co_await run();
  if (metadata) {
    co_await metadata->stop();
  }
  if (!result) {
    auto message = fmt::format("GC move stopped after {} {} records: {}",
                               count,
                               dryRun ? "previewed" : "confirmed",
                               result.error().describe());
    if (result.error().code() == TransactionCode::kMaybeCommitted) {
      message += "; the last batch may already have moved; inspect the remaining source queue before resuming";
    }
    co_return makeError(result.error().code(), std::move(message));
  }
  Dispatcher::OutputTable table{{"Source", "Format", "Target", dryRun ? "Would move" : "Moved"}};
  for (size_t i = 0; i < targets.size(); ++i) {
    table.push_back({fmt::format("{}", source.toUnderType()),
                     legacy ? "legacy" : "v2",
                     fmt::format("{}", targets[i].toUnderType()),
                     fmt::format("{}", count / targets.size() + (i < count % targets.size()))});
  }
  co_return table;
}

CoTryTask<void> writePadding(kv::IKVEngine &engine, GcQueues::QueueId id, size_t bytes) {
  auto entries = bytes / kPaddingValueSize + (bytes % kPaddingValueSize != 0);
  for (size_t begin = 0; begin < entries; begin += kPaddingEntriesPerTxn) {
    auto end = std::min(entries, begin + kPaddingEntriesPerTxn);
    auto handler = [&](kv::IReadWriteTransaction &txn) -> CoTryTask<void> {
      for (size_t i = begin; i < end; ++i) {
        auto size = std::min(bytes - i * kPaddingValueSize, kPaddingValueSize);
        // Random bytes keep compression from shrinking the padding.
        std::string value(size, '\0');
        folly::Random::secureRandom(value.data(), value.size());
        CO_RETURN_ON_ERROR(co_await txn.set(GcQueues::paddingKey(id, static_cast<uint32_t>(i)), value));
      }
      co_return Void{};
    };
    CO_RETURN_ON_ERROR(
        co_await kv::WithTransaction(getRetryStrategy()).run(engine.createReadWriteTransaction(), std::move(handler)));
  }
  co_return Void{};
}

CoTryTask<void> clearPadding(kv::IKVEngine &engine, GcQueues::QueueId id) {
  auto prefix = GcQueues::paddingPrefix(id);
  auto end = kv::TransactionHelper::prefixListEndKey(prefix);
  while (true) {
    auto handler = [&](kv::IReadWriteTransaction &txn) -> CoTryTask<bool> {
      auto page = co_await txn.snapshotGetRange({prefix, true}, {end, false}, kPaddingEntriesPerTxn);
      CO_RETURN_ON_ERROR(page);
      for (const auto &kv : page->kvs) CO_RETURN_ON_ERROR(co_await txn.clear(kv.key));
      co_return page->kvs.empty();
    };
    auto done =
        co_await kv::WithTransaction(getRetryStrategy()).run(engine.createReadWriteTransaction(), std::move(handler));
    CO_RETURN_ON_ERROR(done);
    if (*done) co_return Void{};
  }
}

CoTryTask<Dispatcher::OutputTable> handlePad(IEnv &ienv,
                                             const argparse::ArgumentParser &parser,
                                             const Dispatcher::Args &args) {
  auto &env = dynamic_cast<AdminEnv &>(ienv);
  ENSURE_USAGE(args.empty());
  auto ids = selectQueues(parser);
  CO_RETURN_ON_ERROR(ids);
  auto bytes = Size::from(parser.get<std::string>("--bytes"));
  CO_RETURN_ON_ERROR(bytes);
  bool clear = parser.get<bool>("--clear");
  ENSURE_USAGE(clear || (*bytes > 0 && *bytes <= kMaxPaddingBytes),
               "--bytes must be positive and fit the 32-bit padding key index");
  auto engine = env.kvEngineGetter();
  Dispatcher::OutputTable table{{"Node", "Type", "Shard", "Requested Padding", "Action"}};
  for (auto id : *ids) {
    if (clear) {
      CO_RETURN_ON_ERROR(co_await clearPadding(*engine, id));
    } else {
      CO_RETURN_ON_ERROR(co_await writePadding(*engine, id, *bytes));
    }
    table.push_back({fmt::format("{}", id.node.toUnderType()),
                     std::string(GcQueues::typeName(id.type)),
                     fmt::format("{}", id.shard),
                     clear ? "-" : fmt::format("{}", *bytes),
                     clear ? "cleared" : "written"});
  }
  co_return table;
}

}  // namespace

CoTryTask<void> registerGcQueueHandlers(Dispatcher &dispatcher) {
  constexpr auto listUsage =
      "Usage: gc-queue-list --node N [--type T] [--shard S] [-l limit] [--prev-hex key] [--summary]";
  CO_RETURN_ON_ERROR(co_await dispatcher.registerHandler(listUsage, listUsage, listParser, handleList));
  constexpr auto padUsage = "Usage: gc-queue-pad --node N [--type T] [--shard S] [--bytes 10MB] [--clear]";
  CO_RETURN_ON_ERROR(co_await dispatcher.registerHandler(padUsage, padUsage, padParser, handlePad));
  co_return co_await dispatcher.registerHandler(moveParser, handleMove);
}

}  // namespace hf3fs::client::cli
