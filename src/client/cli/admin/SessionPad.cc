#include "client/cli/admin/SessionPad.h"

#include <algorithm>
#include <folly/Random.h>
#include <folly/String.h>

#include "AdminEnv.h"
#include "client/cli/common/Dispatcher.h"
#include "client/cli/common/Utils.h"
#include "common/kv/WithTransaction.h"
#include "common/utils/Size.h"
#include "fdb/FDBRetryStrategy.h"
#include "meta/store/FileSession.h"

namespace hf3fs::client::cli {
namespace {
using meta::server::FileSession;
kv::FDBRetryStrategy getRetryStrategy() { return kv::FDBRetryStrategy({1_s, 10, false}); }
constexpr size_t kPaddingValueSize = 16 * 1024;
constexpr size_t kPaddingEntriesPerTxn = 32;
constexpr size_t kMaxPaddingBytes = 200 * 1024 * 1024;

auto getParser() {
  argparse::ArgumentParser parser("session-pad");
  parser.add_description(
      "Pad reserved file-session boundaries; does not force FDB physical shard splits. "
      "Rerun with fewer bytes retains trailing padding; clear first to shrink.");
  parser.add_argument("--boundaries").scan<'u', size_t>().help("number of evenly spaced boundaries, 1..256");
  parser.add_argument("--shard").scan<'u', size_t>().help("one boundary, 0..255; exclusive with --boundaries");
  parser.add_argument("--bytes").default_value(std::string("10MB")).help("value bytes per boundary, at most 200MB");
  parser.add_argument("--clear").default_value(false).implicit_value(true).help(
      "clear padding; all boundaries by default");
  parser.add_argument("--dry-run")
      .default_value(false)
      .implicit_value(true)
      .help("show selected boundaries without writing");
  return parser;
}

CoTryTask<void> writePadding(kv::IKVEngine &engine, size_t shard, size_t bytes) {
  auto entries = bytes / kPaddingValueSize + (bytes % kPaddingValueSize != 0);
  for (size_t begin = 0; begin < entries; begin += kPaddingEntriesPerTxn) {
    auto end = std::min(entries, begin + kPaddingEntriesPerTxn);
    std::vector<std::string> values;
    for (size_t i = begin; i < end; ++i) {
      auto size = std::min(bytes - i * kPaddingValueSize, kPaddingValueSize);
      // Random bytes keep compression from shrinking the padding.
      std::string value(size, '\0');
      folly::Random::secureRandom(value.data(), value.size());
      values.push_back(std::move(value));
    }
    auto handler = [&](kv::IReadWriteTransaction &txn) -> CoTryTask<void> {
      for (size_t i = begin; i < end; ++i) {
        CO_RETURN_ON_ERROR(
            co_await txn.set(FileSession::paddingKey(shard, static_cast<uint32_t>(i)), values[i - begin]));
      }
      co_return Void{};
    };
    CO_RETURN_ON_ERROR(
        co_await kv::WithTransaction(getRetryStrategy()).run(engine.createReadWriteTransaction(), std::move(handler)));
  }
  co_return Void{};
}

CoTryTask<void> clearPadding(kv::IKVEngine &engine, size_t shard) {
  auto prefix = FileSession::paddingPrefix(shard);
  auto end = kv::TransactionHelper::prefixListEndKey(prefix);
  while (true) {
    auto handler = [&](kv::IReadWriteTransaction &txn) -> CoTryTask<bool> {
      auto page = co_await txn.snapshotGetRange({prefix, true}, {end, false}, 8);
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
  auto count = parser.present<size_t>("--boundaries");
  auto shard = parser.present<size_t>("--shard");
  bool clear = parser.get<bool>("--clear");
  bool dryRun = parser.get<bool>("--dry-run");
  ENSURE_USAGE(!(count && shard), "--boundaries and --shard are mutually exclusive");
  ENSURE_USAGE(!count || (*count > 0 && *count <= FileSession::kShard), "--boundaries must be 1..256");
  ENSURE_USAGE(!shard || *shard < FileSession::kShard, "--shard must be 0..255");
  ENSURE_USAGE(clear || count || shard, "specify --boundaries or --shard when filling");
  ENSURE_USAGE(!clear || !parser.is_used("--bytes"), "--clear and --bytes are mutually exclusive");
  auto bytes = Size::from(parser.get<std::string>("--bytes"));
  CO_RETURN_ON_ERROR(bytes);
  ENSURE_USAGE(clear || (*bytes > 0 && *bytes <= kMaxPaddingBytes), "padding size must be between 1 byte and 200MB");
  std::vector<size_t> shards;
  if (shard) {
    shards.push_back(*shard);
  } else {
    auto n = count.value_or(FileSession::kShard);
    for (size_t i = 0; i < n; ++i) shards.push_back(i * FileSession::kShard / n);
  }
  Dispatcher::OutputTable table{{"Shard", "Padding prefix (hex)", "Requested bytes", "Action", "Requested entries"}};
  for (auto s : shards) {
    if (!dryRun) {
      auto engine = env.kvEngineGetter();
      auto result = clear ? co_await clearPadding(*engine, s) : co_await writePadding(*engine, s, *bytes);
      if (!result) {
        co_return makeError(
            result.error().code(),
            fmt::format(
                "shard {} failed after {} of {} boundaries completed; failed boundary may be partially processed: {}",
                s,
                table.size() - 1,
                shards.size(),
                result.error()));
      }
    }
    table.push_back({fmt::format("{}", s),
                     folly::hexlify(FileSession::paddingPrefix(s)),
                     clear ? "-" : fmt::format("{}", *bytes),
                     dryRun ? (clear ? "would clear" : "would write") : (clear ? "cleared" : "written"),
                     clear ? "-" : fmt::format("{}", (*bytes + kPaddingValueSize - 1) / kPaddingValueSize)});
  }
  table.push_back(
      {"Total",
       "-",
       clear ? "-" : fmt::format("{}", *bytes * shards.size()),
       dryRun ? "preview" : "completed",
       clear ? "-" : fmt::format("{}", ((*bytes + kPaddingValueSize - 1) / kPaddingValueSize) * shards.size())});
  co_return table;
}
}  // namespace

CoTryTask<void> registerSessionPadHandler(Dispatcher &dispatcher) {
  co_return co_await dispatcher.registerHandler(getParser, handlePad);
}
}  // namespace hf3fs::client::cli
