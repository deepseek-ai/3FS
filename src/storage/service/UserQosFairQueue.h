#pragma once

#include <cstdint>
#include <folly/Function.h>
#include <memory>
#include <optional>
#include <vector>

#include "common/utils/Coroutine.h"
#include "common/utils/Duration.h"

namespace hf3fs::storage {

// Equal-share fair queue for low-priority disk IO. All operations on the same
// physical disk share its service clock and in-flight IO budget.
class UserQosFairQueue {
  struct State;

 public:
  struct Charge {
    uint32_t diskIndex{};
    uint64_t cost{};  // estimated disk service time, in a common unit for reads and writes
    uint64_t ios{1};  // number of physical IOs submitted together
  };

  class Permit {
   public:
    Permit() = default;
    Permit(const Permit &) = delete;
    Permit &operator=(const Permit &) = delete;
    Permit(Permit &&) noexcept = default;
    Permit &operator=(Permit &&other) noexcept;
    ~Permit();

   private:
    friend class UserQosFairQueue;
    Permit(std::shared_ptr<State> state, std::vector<Charge> charges);

    std::shared_ptr<State> state_;
    std::vector<Charge> charges_;
  };

  UserQosFairQueue();
  UserQosFairQueue(const UserQosFairQueue &) = delete;
  UserQosFairQueue &operator=(const UserQosFairQueue &) = delete;

  // One charge per participating disk. A permit reserves all disks together and
  // returns their slots on destruction. An indivisible batch larger than a disk's
  // depth occupies it alone. Zero depth disables scheduling; zero wait is try-only.
  // Invoke onQueued only when the request must wait, outside the scheduler lock.
  CoTask<std::optional<Permit>> acquire(uint32_t uid,
                                        std::vector<Charge> charges,
                                        uint32_t maxInFlight,
                                        uint32_t maxPendingPerUid,
                                        Duration maxWait,
                                        folly::Function<void() noexcept> onQueued = {});

 private:
  std::shared_ptr<State> state_;
};

}  // namespace hf3fs::storage
