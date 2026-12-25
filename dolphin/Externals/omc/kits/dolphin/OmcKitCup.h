// Cup handoff between Find, the game-owned code box and the OMC0 link.
// SPDX-License-Identifier: MIT OR Apache-2.0
#pragma once

#include "OmcKitSet.h"

#include <cstdint>
#include <vector>

namespace OmcKit::Cup
{
// Only YouGame judges a code's length: six letters with an account, eight without. Its own entry and the
// field "cup" make it a match code, never its length.
inline std::string Normalize(std::string_view input)
{
  constexpr std::string_view letters = "BCDFGHJKLMNPQRSTVWXZ";
  std::string code;
  for (char c : input)
  {
    if (c == ' ' || c == '-')
      continue;
    if (c >= 'a' && c <= 'z')
      c -= 'a' - 'A';
    if (code.size() == 12 || letters.find(c) == letters.npos)
      return {};
    code += c;
  }
  return code.size() >= 6 ? code : std::string{};
}

// As it is read aloud: KFQ-BTX, KFQB-TXWZ.
inline std::string Grouped(std::string_view code)
{
  const size_t group = code.size() == 6 ? 3 : 4;
  std::string out;
  for (size_t i = 0; i < code.size(); ++i)
  {
    if (i && i % group == 0)
      out += '-';
    out += code[i];
  }
  return out;
}

struct State
{
  uint64_t generation = 0;
  std::string id, text;
  std::array<std::string, 2> names;
  std::array<unsigned, 2> wins{};
  unsigned required = 0;
  int last_winner = -1;
  bool failed = false, terminal = false;
  bool rejoining = false;  // the link is gone and the time to come back is running
  bool organizer = false;  // decided while a game ran: the finished set still goes to the organizer
  std::string ended;       // why the link ended, for the way back

  bool Complete() const { return required && (wins[0] == required || wins[1] == required); }

  // The same snapshot drives the first CSS and the driver's first proposal,
  // including a fresh link halfway through a set. Slot zero always hosts.
  template <class Lobby>
  void Restore(Lobby& lobby) const
  {
    lobby.game = 1 + wins[0] + wins[1];
    lobby.last_winner = last_winner < 0 ? 0xff : static_cast<uint8_t>(last_winner);
    lobby.stage_pickers = last_winner < 0 ? 0 : 1u << (1 - last_winner);
    for (int i = 0; i != 2; ++i)
      lobby.session_wins[i] = static_cast<uint8_t>(wins[i]);
  }
};
inline std::mutex mutex;
inline State state;
// Match codes stay in memory, never part of a log, file, receipt or player name.
inline std::string app_code;   // from the app, for the next code box
inline std::string open_code;  // the set the player entered, for as long as they can go back into it
inline std::string app_given;  // the app's last one: its hello can bring the same code again
inline bool app_done = false;  // that one's match is decided

// The game's line when the 5 minutes are over. The code box after it has the code filled in.
inline constexpr char RETURN_OVER[] = "Couldn't rejoin. Try your match code again.";

inline void SetAppCode(std::string_view input)
{
  auto code = Normalize(input);
  if (code.empty())
    return;
  std::lock_guard guard(mutex);
  if (code == app_given && (app_done || (!open_code.empty() && open_code != code)))
    return;  // nothing new, and the player is past it
  app_given = code;
  app_done = false;
  app_code = std::move(code);
}

// What the next code box will start with. It stays there.
inline std::string NextCode()
{
  std::lock_guard guard(mutex);
  return app_code.empty() ? open_code : app_code;
}

// What the code box starts with: a new code from the app once, else the one of the set still open.
inline std::string TakeAppCode()
{
  std::lock_guard guard(mutex);
  return app_code.empty() ? open_code : std::exchange(app_code, {});
}

// The player entered this code. It takes the place of the last one.
inline void Keep(std::string_view input)
{
  auto code = Normalize(input);
  if (code.empty())
    return;
  std::lock_guard guard(mutex);
  open_code = std::move(code);
}

// This code opens nothing any more: YouGame refused it, or its match is decided. Under the lock.
inline void Drop(const std::string& code, bool decided)
{
  if (app_code == code)
    app_code.clear();
  if (decided && app_given == code)
    app_done = true;
  if (open_code == code)
    open_code.clear();
}

inline void Forget(const std::string& code, bool decided)
{
  std::lock_guard guard(mutex);
  if (!code.empty())
    Drop(code, decided);
}

// The player signed out.
inline void ForgetAll()
{
  std::lock_guard guard(mutex);
  app_code.clear();
  open_code.clear();
  app_given.clear();
  app_done = false;
}

inline void Begin(uint64_t generation)
{
  std::lock_guard guard(mutex);
  state = {};
  state.generation = generation;
}

inline State Read()
{
  std::lock_guard guard(mutex);
  return state;
}

// A set that isn't decided, also while its link is gone or the player is on the menus.
inline bool Running()
{
  std::lock_guard guard(mutex);
  return state.required && !state.failed && !state.terminal && !state.Complete();
}

// The driver's reason as the player reads it in a tournament match, where the set goes on. Empty: its own
// line fits. Only while this match is the one being played.
inline std::string Ended(std::string_view why)
{
  std::lock_guard guard(mutex);
  if (!state.required || state.terminal || state.Complete())
    return {};
  const char* const line =
      why == "desync" || why.starts_with("This match doesn't count: the two games drifted apart") ?
          "The two games drifted apart." :
      why == "left:pick-timeout" ? "The other player didn't pick in time." :
      why == "left:picks" ? "You didn't pick in time." : nullptr;
  if (!line)
    return {};
  if (state.organizer)
    return line;  // nothing to come back to
  return state.ended = std::string(line) + " Rejoining your match...";
}

// Keep the old id until a new go arrives. The organizer can decide
// the match while one player is waiting for the other to return.
inline void Rejoin(uint64_t generation)
{
  std::lock_guard guard(mutex);
  if (state.terminal || state.Complete())
    return;
  if (state.organizer)
  {
    state.terminal = true;  // nothing to come back to
    return;
  }
  state.generation = generation;
  state.text = state.ended.empty() ? "Connection lost. Rejoining your match..." : std::exchange(state.ended, {});
  state.failed = false;
  state.rejoining = true;
}

// Ask this before anything the player does ends their cup match or their wait for it: the way back to
// the menu, Stop, closing the window, another game. Null when nothing would be lost, so don't ask.
inline const char* LeaveQuestion(uint64_t generation)
{
  std::lock_guard guard(mutex);
  if (!generation || state.generation != generation || state.failed || state.terminal || state.Complete())
    return nullptr;
  if (state.id.empty())
    return "Stop waiting for your tournament match?";
  if (state.rejoining)
    return "Stop rejoining your tournament match? The score stands, but your 5 minutes to come back are "
           "already running. After that the organizer decides.";
  return "Leave this tournament match? The score stands, and you have 5 minutes to come back with your "
         "code. After that the organizer decides.";
}

inline void Notice(uint64_t generation, std::string text, bool failed)
{
  std::lock_guard guard(mutex);
  if ((generation && state.generation != generation) || state.terminal)
    return;
  state.text = std::move(text);
  state.failed = failed;
}

inline bool Arm(detail::SetReceipt receipt, unsigned best_of, unsigned wins_required,
                const std::vector<int>& games, const std::array<std::string, 2>& names)
{
  if ((best_of != 3 && best_of != 5) || wins_required != best_of / 2 + 1 ||
      games.size() >= best_of || receipt.id.empty() || !receipt.report || !receipt.abort)
    return false;
  State next;
  next.required = wins_required;
  next.names = names;
  next.id = receipt.id;
  receipt.best_of = best_of;
  receipt.cup = true;
  receipt.count = 0;
  for (int slot : games)
  {
    if ((slot != 0 && slot != 1) || ++next.wins[slot] >= wins_required)
      return false;  // A fresh go must still have a game to play.
    next.last_winner = slot;
    receipt.winners[receipt.count++] = slot;
  }
  std::lock_guard guard(mutex);
  next.generation = state.generation;
  state = std::move(next);
  detail::ArmSet(std::move(receipt));
  return true;
}

// The library knows that no verdict can come any more, because the match is gone at YouGame.
inline void Over(std::string_view id, std::string text)
{
  std::lock_guard guard(mutex);
  if (id.empty() || id != state.id || state.terminal || state.failed)
    return;
  state.terminal = true;
  state.text = std::move(text);
}

inline void Verdict(std::string_view id, std::string_view status, bool playing = false)
{
  std::lock_guard guard(mutex);
  if (id.empty() || id != state.id || state.terminal)
    return;
  if (status == "pending")
    state.text = "Waiting for the match result.";
  else if (status == "confirmed" || status == "organizer")
  {
    // Both can finish a running set. The organizer sees its report.
    state.organizer = status == "organizer";
    state.terminal = !state.organizer || !playing || state.Complete();
    state.text = status == "confirmed" ? "Match confirmed." : "The organizer will decide this match.";
  }
}

// Called only for an agreed, decisive game. Do not hold the UI lock
// across the library callback. It can publish the verdict immediately.
inline bool CountWin(int slot)
{
  State next;
  {
    std::lock_guard guard(mutex);
    if (!state.required || state.terminal || state.Complete() || slot < 0 || slot > 1)
      return false;
    ++state.wins[slot];
    state.last_winner = slot;
    if (state.Complete() && !open_code.empty())
      Drop(std::string(open_code), true);  // played: nothing to go back into
    if (state.Complete() && state.organizer)
      state.terminal = true;  // keeps the organizer's line. The report below still goes out.
    else if (state.Complete())
      state.text = "Waiting for the match result.";
    next = state;
  }
  if (!detail::SetWin(slot, next.Complete()))
  {
    Verdict(next.id, "organizer");
    return false;
  }
  return !next.Complete();
}
}  // namespace OmcKit::Cup
