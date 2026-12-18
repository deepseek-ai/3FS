#include "ControlStore.h"

#include <memory>
#include <set>

#include "common/monitor/Recorder.h"
#include "common/utils/MagicEnum.hpp"
#include "fdb/FDBTransaction.h"

namespace hf3fs::meta_cache_directory {
namespace {

// This node's latest view of the whole shard set, refreshed by every readAll():
// the mode of each shard as instance = shard, tag = Control::Mode name, value 1.
// The gauge resets on collection, so a mode that is no longer observed simply
// stops being reported; per-mode totals are a sum over the tag.
monitor::ValueRecorder observedShardMode("meta_cache_directory.control.shard_mode");

void reportObserved(const std::vector<std::optional<Control>> &controls) {
  for (uint32_t shard = 0; shard < controls.size(); ++shard) {
    // An absent record is implicit BYPASS.
    const auto mode = controls[shard] ? controls[shard]->mode : Control::Mode::Bypass;
    observedShardMode.set(1,
                          monitor::TagSet{{monitor::TagKey::kInstance, std::to_string(shard)},
                                          {monitor::TagKey::kTag, String(magic_enum::enum_name(mode))}});
  }
}

Result<Void> sameInstance(const std::optional<Control> &control, const ShardDescriptor &descriptor) {
  if (!control || control->descriptor != descriptor) {
    return makeError(StatusCode::kInvalidArg, "Cache control instance or descriptor changed");
  }
  return Void{};
}

bool serving(Control::Mode mode) { return mode == Control::Mode::Active || mode == Control::Mode::WriteOnly; }

}  // namespace

CoTryTask<std::vector<std::optional<Control>>> ControlStore::readAll(kv::IReadOnlyTransaction &txn) {
  auto listed = co_await kv::TransactionHelper::listByPrefix(txn, kControlPrefix, {});
  CO_RETURN_ON_ERROR(listed);
  std::vector<std::optional<Control>> controls(Layout::shardCount());
  for (auto &kv : *listed) {
    // Only exact control keys carry records; foreign keys under the prefix are
    // ignored, exactly as per-shard point reads would.
    if (kv.key.size() != kControlPrefix.size() + 1) continue;
    const auto shard = static_cast<uint8_t>(kv.key.back());
    if (shard >= Layout::shardCount()) continue;
    controls[shard] = Control::decode(shard, kv.value);
  }
  reportObserved(controls);
  co_return controls;
}

CoTryTask<std::optional<Control>> ControlStore::read(kv::IReadWriteTransaction &txn, uint32_t shard) {
  // ControlKeys::control rejects a shard outside the layout.
  auto value = co_await txn.get(ControlKeys::control(shard));
  CO_RETURN_ON_ERROR(value);
  if (!value->has_value()) co_return std::nullopt;
  co_return Control::decode(shard, value->value());
}

CoTryTask<std::optional<Control>> ControlStore::read(uint32_t shard) {
  auto result = co_await withTransaction([&](Txn &txn) { return read(txn.native, shard); });
  CO_RETURN_ON_ERROR(result);
  co_return std::move(result->first);
}

ControlStore::TransactionFactory ControlStore::fromDatabase(kv::fdb::DB &db) {
  XLOGF_IF(FATAL, !db, "Cache control database is unavailable: {}", kv::fdb::DB::errorMsg(db.error()));
  // A native creation error is reported by the first operation on the wrapper.
  return [&db] { return std::make_unique<kv::FDBTransaction>(kv::fdb::Transaction(db)); };
}

ControlStore::TransactionFactory ControlStore::fromEngine(kv::IKVEngine &engine) {
  return [&engine] { return engine.createReadWriteTransaction(); };
}

CoTryTask<void> ControlStore::write(Txn &txn, uint32_t shard, const Control &control, bool versionstamped) {
  const auto key = ControlKeys::control(shard);
  const auto encoded = control.encode();
  txn.dirty = true;
  if (!versionstamped) co_return co_await txn.native.set(key, encoded);
  // The versionstamp occupies the last ten bytes of the encoded value.
  co_return co_await txn.native.setVersionstampedValue(
      key,
      encoded,
      static_cast<uint32_t>(encoded.size() - Control::kVersionstampSize));
}

CoTryTask<void> ControlStore::fenceKey(Txn &txn, const String &key) {
  txn.dirty = true;
  co_return co_await txn.native.addWriteConflictRange(key, kv::TransactionHelper::keyAfter(key));
}

CoTryTask<std::optional<Control>> ControlStore::tryInstall(Startup &startup) {
  const auto &descriptor = startup.descriptor;
  descriptor.check();
  if (startup.retired) co_return makeError(StatusCode::kInvalidArg, "candidate is retired");

  auto installed = co_await withTransaction([&](Txn &txn) -> CoTryTask<std::optional<Control>> {
    auto old = co_await read(txn.native, descriptor.shard);
    CO_RETURN_ON_ERROR(old);
    Control current;
    current.mode = Control::Mode::Bypass;
    current.descriptor.shard = descriptor.shard;
    if (*old) current = **old;

    // The record already names this instance. Whatever context asks, it is a
    // confirmation after a lost response, never a reinitialization: a serving
    // record is simply confirmed, and a BYPASS record means the instance was
    // retired, which burns its identity for good (its earlier read permits may
    // still be in flight, so a fresh generation under the same id is unsafe).
    if (*old && current.descriptor.instanceId == descriptor.instanceId) {
      if (current.descriptor != descriptor)
        co_return makeError(StatusCode::kInvalidArg, "Cache instance identity was reused with another descriptor");
      if (current.mode == Control::Mode::Bypass) {
        startup.retired = true;
        co_return makeError(StatusCode::kInvalidArg, "candidate was retired");
      }
      co_return std::nullopt;
    }

    // The baseline is the instance observed first. Any other instance means a
    // competing candidate installed since: it owns the shard now, or it was
    // retired after serving, and either way this candidate stands down.
    if (!startup.baseInstance) startup.baseInstance = current.descriptor.instanceId;
    if (current.descriptor.instanceId != *startup.baseInstance) {
      startup.retired = true;
      co_return makeError(StatusCode::kInvalidArg, "candidate was superseded");
    }

    // Another instance serves or drains: the caller retires it first.
    if (current.mode != Control::Mode::Bypass) co_return current;

    current.mode = Control::Mode::WriteOnly;
    current.descriptor = descriptor;
    current.floorVersion = 0;
    CO_RETURN_ON_ERROR(co_await write(txn, descriptor.shard, current));
    co_return std::nullopt;
  });
  CO_RETURN_ON_ERROR(installed);
  co_return std::move(installed->first);
}

CoTryTask<Control> ControlStore::activate(ShardDescriptor descriptor) {
  Activation activation(std::move(descriptor));
  while (true) {
    auto result = co_await tryActivate(activation);
    CO_RETURN_ON_ERROR(result);
    if (*result) co_return std::move(**result);
    co_await waitTransition(*activation.readyAt_, 0_ns);
  }
}

CoTryTask<std::optional<Control>> ControlStore::tryActivate(Activation &activation) {
  const auto &descriptor = activation.descriptor_;
  descriptor.check();
  if (!activation.readyAt_) {
    auto initial = co_await read(descriptor.shard);
    CO_RETURN_ON_ERROR(initial);
    CO_RETURN_ON_ERROR(sameInstance(*initial, descriptor));
    if ((*initial)->mode == Control::Mode::Active) co_return **initial;
    if ((*initial)->mode != Control::Mode::WriteOnly)
      co_return makeError(StatusCode::kInvalidArg, "activation requires WRITE_ONLY");
    // Drain every BYPASS permit issued before this WRITE_ONLY was observed.
    activation.readyAt_ = BootClock::now() + std::chrono::nanoseconds(transitionWait_);
  }
  if (!activation.ready()) co_return std::nullopt;

  auto activated = co_await withTransaction([&](Txn &txn) -> CoTryTask<Control> {
    auto current = co_await read(txn.native, descriptor.shard);
    CO_RETURN_ON_ERROR(current);
    CO_RETURN_ON_ERROR(sameInstance(*current, descriptor));
    if ((*current)->mode == Control::Mode::Active) co_return **current;
    if ((*current)->mode != Control::Mode::WriteOnly)
      co_return makeError(StatusCode::kInvalidArg, "WRITE_ONLY changed while waiting");
    Control next = **current;
    next.mode = Control::Mode::Active;
    next.floorVersion = 0;
    // The engine fills the floor with the commit version of this same attempt.
    CO_RETURN_ON_ERROR(co_await write(txn, descriptor.shard, next, /*versionstamped=*/true));
    co_return next;
  });
  CO_RETURN_ON_ERROR(activated);
  auto &[next, version] = *activated;
  // No version: the record was already ACTIVE and nothing was written.
  if (!version) co_return next;
  next.floorVersion = requireCacheVersion(*version);

  auto confirmed = co_await read(descriptor.shard);
  CO_RETURN_ON_ERROR(confirmed);
  CO_RETURN_ON_ERROR(sameInstance(*confirmed, descriptor));
  if ((*confirmed)->mode != Control::Mode::Active || (*confirmed)->floorVersion != next.floorVersion)
    co_return makeError(StatusCode::kInvalidArg, "activation changed before confirmation");
  co_return **confirmed;
}

CoTryTask<Control> ControlStore::retireToBypass(Txn &txn, Control next, uint32_t shard) {
  next.mode = Control::Mode::Bypass;
  CO_RETURN_ON_ERROR(co_await write(txn, shard, next));
  co_return next;
}

CoTryTask<Control> ControlStore::drain(const ShardDescriptor &descriptor) {
  descriptor.check();
  auto drained = co_await withTransaction([&](Txn &txn) -> CoTryTask<Control> {
    auto current = co_await read(txn.native, descriptor.shard);
    CO_RETURN_ON_ERROR(current);
    CO_RETURN_ON_ERROR(sameInstance(*current, descriptor));
    auto next = current->value();
    if (!serving(next.mode)) co_return next;
    // WRITE_ONLY never issued cache-read permits: nothing to drain.
    if (next.mode == Control::Mode::WriteOnly) co_return co_await retireToBypass(txn, next, descriptor.shard);
    next.mode = Control::Mode::Drain;
    CO_RETURN_ON_ERROR(co_await write(txn, descriptor.shard, next));
    co_return next;
  });
  CO_RETURN_ON_ERROR(drained);
  co_return std::move(drained->first);
}

CoTryTask<Control> ControlStore::deactivate(const ShardDescriptor &descriptor) {
  Deactivation deactivation(descriptor);
  while (true) {
    auto result = co_await tryDeactivate(deactivation);
    CO_RETURN_ON_ERROR(result);
    if (*result) co_return std::move(**result);
    // The nonblocking step arms this deadline only after confirming DRAIN.
    co_await waitTransition(*deactivation.readyAt_, 0_ns);
  }
}

CoTryTask<std::optional<Control>> ControlStore::tryDeactivate(Deactivation &deactivation) {
  const auto &descriptor = deactivation.descriptor_;
  descriptor.check();
  if (!deactivation.readyAt_) {
    auto current = co_await read(descriptor.shard);
    CO_RETURN_ON_ERROR(current);
    CO_RETURN_ON_ERROR(sameInstance(*current, descriptor));
    if ((*current)->mode == Control::Mode::Bypass) co_return **current;
    if ((*current)->mode != Control::Mode::Drain)
      co_return makeError(StatusCode::kInvalidArg, "expected matching DRAIN");
    // A fresh confirmation starts this instance's full safety wait. DRAIN is
    // irreversible for an instance, so retries can retain the confirmation.
    deactivation.readyAt_ = BootClock::now() + std::chrono::nanoseconds(transitionWait_);
  }
  if (!deactivation.ready()) co_return std::nullopt;

  auto retired = co_await withTransaction([&](Txn &txn) -> CoTryTask<Control> {
    auto latest = co_await read(txn.native, descriptor.shard);
    CO_RETURN_ON_ERROR(latest);
    CO_RETURN_ON_ERROR(sameInstance(*latest, descriptor));
    auto next = latest->value();
    if (next.mode == Control::Mode::Bypass) co_return next;
    if (next.mode != Control::Mode::Drain)
      co_return makeError(StatusCode::kInvalidArg, "Cache drain state changed before deactivation");
    co_return co_await retireToBypass(txn, next, descriptor.shard);
  });
  if (retired) co_return std::move(retired->first);
  if (retired.error().code() != TransactionCode::kConflict) co_return makeError(std::move(retired.error()));
  // Several helpers (meta controllers, the directory itself) may complete the
  // same retirement; the one that lost the race confirms the other's result.
  auto after = co_await read(descriptor.shard);
  CO_RETURN_ON_ERROR(after);
  CO_RETURN_ON_ERROR(sameInstance(*after, descriptor));
  if ((*after)->mode == Control::Mode::Bypass) co_return **after;
  co_return makeError(std::move(retired.error()));
}

CoTryTask<void> ControlStore::retireUnconfirmed(const ShardDescriptor &descriptor) {
  Retirement retirement(descriptor);
  while (true) {
    auto result = co_await tryRetire(retirement);
    CO_RETURN_ON_ERROR(result);
    if (*result) co_return Void{};
    co_await waitTransition(*retirement.deactivation_->readyAt_, 0_ns);
  }
}

CoTryTask<bool> ControlStore::tryRetire(Retirement &retirement) {
  const auto &descriptor = retirement.descriptor_;
  descriptor.check();
  if (retirement.complete_) co_return true;
  // Install/activation read this control key. This path may not need to change
  // the control value, so it declares the exact-key write conflict explicitly:
  // the commit is a barrier that fences every such earlier attempt still in
  // flight, including ones with unknown results. The record is read in the
  // same transaction so that its read conflict joins the barrier commit, and a
  // failure (including an unknown commit) never authorizes retiring anything.
  std::optional<Control> current;
  if (!retirement.fenced_) {
    auto fenced = co_await withTransaction([&](Txn &txn) -> CoTryTask<std::optional<Control>> {
      auto record = co_await read(txn.native, descriptor.shard);
      CO_RETURN_ON_ERROR(record);
      if (*record && (*record)->descriptor.instanceId == descriptor.instanceId && (*record)->descriptor != descriptor) {
        co_return makeError(StatusCode::kInvalidArg, "Cache instance identity was reused with another descriptor");
      }
      CO_RETURN_ON_ERROR(co_await fenceKey(txn, ControlKeys::control(descriptor.shard)));
      co_return record;
    });
    CO_RETURN_ON_ERROR(fenced);
    retirement.fenced_ = true;
    current = std::move(fenced->first);
  } else {
    auto observed = co_await read(descriptor.shard);
    CO_RETURN_ON_ERROR(observed);
    current = std::move(*observed);
  }

  if (current && current->descriptor.instanceId == descriptor.instanceId)
    CO_RETURN_ON_ERROR(sameInstance(current, descriptor));
  if (!current || current->descriptor.instanceId != descriptor.instanceId || current->mode == Control::Mode::Bypass) {
    retirement.complete_ = true;
    co_return true;
  }
  if (current->mode != Control::Mode::Drain) {
    auto drained = co_await drain(descriptor);
    CO_RETURN_ON_ERROR(drained);
    if (drained->mode == Control::Mode::Bypass) {
      retirement.complete_ = true;
      co_return true;
    }
  }
  if (!retirement.deactivation_) retirement.deactivation_.emplace(descriptor);
  auto retired = co_await tryDeactivate(*retirement.deactivation_);
  CO_RETURN_ON_ERROR(retired);
  retirement.complete_ = retired->has_value();
  co_return retirement.complete_;
}

CoTryTask<uint64_t> ControlStore::fenceTokens(std::span<const uint32_t> tokens) {
  if (tokens.empty()) co_return makeError(StatusCode::kInvalidArg, "empty recovery token batch");
  std::set<String> keys;
  for (auto token : tokens) {
    if (token >= kFenceTokenCount) co_return makeError(StatusCode::kInvalidArg, "invalid recovery token");
    keys.insert(ControlKeys::fence(token));
  }

  // The barrier commit bounds all attempts that declared a read conflict on
  // these keys at an older version.
  auto barrier = co_await withTransaction([&](Txn &txn) -> CoTryTask<void> {
    auto readVersion = co_await txn.native.getReadVersion();
    CO_RETURN_ON_ERROR(readVersion);
    (void)requireCacheVersion(*readVersion);
    for (const auto &key : keys) CO_RETURN_ON_ERROR(co_await fenceKey(txn, key));
    co_return Void{};
  });
  CO_RETURN_ON_ERROR(barrier);
  if (!barrier->second)
    co_return makeError(StatusCode::kDataCorruption, "token fence barrier has no committed version");
  co_return requireCacheVersion(*barrier->second);
}

}  // namespace hf3fs::meta_cache_directory
