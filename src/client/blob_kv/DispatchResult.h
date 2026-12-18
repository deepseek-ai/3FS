#pragma once

#include <folly/logging/xlog.h>
#include <utility>

#include "common/utils/Status.h"

namespace hf3fs::blob_kv {

/// Strong dispatch boundary for batched operations.
///
/// resolved() means every covered item has a terminal per-item result, whether
/// successful or failed. notDispatched(error) proves that no covered item was
/// submitted. Outcome-unknown execution is intentionally not representable;
/// add an explicit state before using this type with a lower layer that cannot
/// make one of these two guarantees.
class DispatchResult {
 public:
  enum class State {
    kResolved,
    kNotDispatched,
  };

  static DispatchResult resolved() { return DispatchResult(State::kResolved, Status::OK); }

  static DispatchResult notDispatched(Status error) {
    XLOGF_IF(FATAL, error.isOK(), "DispatchResult::notDispatched requires an error");
    return DispatchResult(State::kNotDispatched, std::move(error));
  }

  bool isResolved() const { return state_ == State::kResolved; }
  bool isNotDispatched() const { return state_ == State::kNotDispatched; }

  const Status &error() const {
    XLOGF_IF(FATAL, !isNotDispatched(), "resolved dispatch has no batch error");
    return status_;
  }

 private:
  DispatchResult(State state, Status status)
      : state_(state),
        status_(std::move(status)) {}

  State state_;
  Status status_;
};

}  // namespace hf3fs::blob_kv
