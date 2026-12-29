// One room set on the kit's single OMC0 link. Native owns delivery and reconnects.
// SPDX-License-Identifier: MIT OR Apache-2.0
#pragma once

#include <array>
#include <atomic>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>

namespace OmcKit::detail
{
struct SetReceipt
{
  std::string id;
  int (*report)(const char*, const int*, size_t) = nullptr;
  int (*abort)(const char*) = nullptr;
  void (*log)(const std::string&) = nullptr;
  std::array<int, 5> winners{};
  size_t count = 0;
  unsigned best_of = 3;
  bool cup = false;
};
inline std::mutex set_lock;
inline SetReceipt receipt;
inline std::atomic<bool> awaiting_verdict{false};
inline std::atomic<bool> report_refused{false};

inline void ArmSet(SetReceipt set)
{
  std::lock_guard guard(set_lock);
  awaiting_verdict = false;
  report_refused = false;
  receipt = std::move(set);
}

// Only an agreed placement can enter this list. Draws and restarts have no slot.
inline bool SetWin(int port, bool complete)
{
  SetReceipt done;
  {
    std::lock_guard guard(set_lock);
    if (!receipt.report || receipt.count >= receipt.best_of || receipt.count >= receipt.winners.size() ||
        port < 0 || port > 1)
      return false;
    receipt.winners[receipt.count++] = port;
    done = complete ? std::exchange(receipt, {}) : receipt;
  }
  if (done.log)
    done.log(port == 0 ? "shared set: agreed P1 win" : "shared set: agreed P2 win");
  if (!complete)
    return true;
  // Future rating integration point. This is only the room's ordered game result.
  const bool taken = done.report(done.id.c_str(), done.winners.data(), done.count) == 1;
  if (done.log)
    done.log(taken ? "shared set: report accepted by library" : "shared set: report refused by library");
  if (!taken && !done.cup)
    report_refused = true;
  awaiting_verdict = taken;
  return taken;
}

inline void EndSet(std::string_view reason)
{
  SetReceipt done;
  {
    std::lock_guard guard(set_lock);
    done = std::exchange(receipt, {});
  }
  // A lost link (even permanent) expires naturally. Never abort on a timeout,
  // room status change or transport failure. A completed set has been consumed.
  if (done.abort && (reason == "You left the match" ||
                     (!done.cup && (reason == "left:quit" || reason == "desync" || reason == "cancel"))))
  {
    const bool taken = done.abort(done.id.c_str()) == 1;
    if (done.log)
      done.log(taken ? "shared set: abort accepted by library" : "shared set: abort refused by library");
  }
  else if (done.log)
    done.log("shared set: link ended without a report");
}
}  // namespace OmcKit::detail
