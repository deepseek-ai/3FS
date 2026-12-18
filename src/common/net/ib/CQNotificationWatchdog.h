#pragma once

#include <cstddef>

namespace hf3fs::net {

// Used only by the CQ polling thread. A CQE without an event can be a normal race;
// require several consecutive productive periodic polls (each finding completions
// before rearming, with no channel event in between) before retiring the CQ.
class CQNotificationWatchdog {
 public:
  // `required` consecutive productive periodic polls retire the connection; values
  // below kMinPolls (including zero) disable detection.
  bool observe(size_t required, bool receivedEvent, bool periodicPoll, bool hadCompletions) {
    if (required < kMinPolls || receivedEvent) {
      reset();
      return false;
    }
    if (!periodicPoll) {
      return false;
    }
    if (!hadCompletions) {
      reset();
      return false;
    }
    if (polls_ < required) {
      ++polls_;
    }
    return polls_ >= required;
  }

 private:
  void reset() { polls_ = 0; }

  static constexpr size_t kMinPolls = 2;
  size_t polls_ = 0;
};

}  // namespace hf3fs::net
