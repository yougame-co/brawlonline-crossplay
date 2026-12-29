// Private two-seat searches from BO's existing keypad.
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "BrawlOnlineSearch.h"

#include <algorithm>
#include <chrono>
#include <mutex>
#include <string_view>
#include <utility>

namespace OmcKit::PPOM
{
inline constexpr std::string_view RoomLetters = "BCDFGHJKLMNPQRSTVWXZ";

// Only this path accepts Y. The BO server, launcher, rulesets and parties
// continue to use their own parsers.
inline std::string SharedRoomCode(std::u16string_view typed)
{
  if (typed.size() != 4)
    return {};
  std::string code;
  for (char16_t c : typed)
  {
    if (c >= 0xff01 && c <= 0xff5e)
      c -= 0xfee0;
    if (c >= 'a' && c <= 'z')
      c -= 'a' - 'A';
    if (c > 127 || (code.empty() ? c != 'Y' : RoomLetters.find(char(c)) == RoomLetters.npos))
      return {};
    code += char(c);
  }
  return code;
}

// BO normalizes keypad input first. Only canonical codes can be copied
// verbatim to JSON. There is no ordinary queue target for Direct. While
// its route is off there is no target, so neither code leaves the game.
inline SharedTarget DirectTarget(uint64_t generation, const std::string& peer,
                                 const std::string& local, const SearchRoute& route)
{
  const auto valid = [](std::string_view code) {
    const auto hash = code.find('#');
    return code.size() <= 8 && hash >= 2 && hash <= 4 && code.size() > hash + 1 &&
           code.size() <= hash + 5 && code[hash + 1] != '0' &&
           code.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ") == hash &&
           code.find_first_not_of("0123456789", hash + 1) == code.npos;
  };
  if (!route.enabled || !generation || !valid(peer) || !valid(local) || peer == local)
    return {};
  auto json = route.Json();
  json.pop_back();
  json += R"(,"direct":")" + peer + R"(","connect_code":")" + local + R"("})";
  return {generation, route.mode, route.seats, peer, std::move(json), local};
}

inline SharedTarget DirectTarget(uint64_t generation, const std::string& peer,
                                 const std::string& local)
{
  for (const auto& route : routes)
    if (route.mode == Online::Matchmaking::Mode::Direct)
      return DirectTarget(generation, peer, local, route);
  return {};
}

// The same gfPadSystem press edge the room menu uses (online_menu.cpp,
// pressedPort). Ignore the held field so a B carried from another scene
// cannot leave the room. Read only the game's eight menu pads.
inline bool RoomBackPressed(auto read_word, uint32_t pad_system)
{
  for (uint32_t port = 0; port < 8; ++port)
    if (read_word(pad_system + 0x244 + 0x40 * port + 0x0c) & 0x0200)
      return true;
  return false;
}

// Keep the server's guest label out of BO's room panels and match
// display. Never change the name in HELLO or the signed player data.
inline std::string RoomDisplayName(std::string_view name)
{
  constexpr std::string_view suffix = " \xC2\xB7 Cross-play";
  if (name.ends_with(suffix))
    name.remove_suffix(suffix.size());
  return std::string(name);
}

// Only these refusals are safe to display. The server's free-form text
// never reaches a BO menu. None of these conditions clears with a retry.
inline const char* BuildRefusal(std::string_view code)
{
  if (code == "missing_fingerprint")
    return "Couldn't check your game files. Try again.";
  if (code == "unsupported_version")
    return "Update your game to play this mode.";
  if (code == "build_mismatch")
    return "Your game version differs from the host's.";
  if (code == "update_required")
    return "This version is out of date.";
  return nullptr;
}

// Find runs on the UI thread. The game may read its own server's failure
// much later, after Find has already retired the private search.
class DirectRefusal
{
public:
  void Remember(uint64_t generation, std::string_view code)
  {
    std::lock_guard lock(mutex_);
    generation_ = generation;
    asking_ = code == "choose_opponent_game";
    line_ = code == "code_required" ? "Open your connect code first." :
            code == "direct_sign_in" ? "One of you has to sign in to YouGame first." : BuildRefusal(code);
  }

  bool Asking(uint64_t generation)
  {
    std::lock_guard lock(mutex_);
    return generation && generation == generation_ && asking_;
  }

  void Apply(uint64_t generation, Online::Client::MatchState& state)
  {
    if (!generation || state.match || state.state != Online::Matchmaking::State::ErrorEncountered)
      return;
    std::lock_guard lock(mutex_);
    if (generation == generation_ && line_)
      state.error = line_;
  }

private:
  std::mutex mutex_;
  uint64_t generation_ = 0;
  bool asking_ = false;
  const char* line_ = nullptr;
};
inline DirectRefusal direct_refusal;

// Unknown join errors may carry short player-facing prose. Keep identifiers,
// links, markup, product names and diagnostic text off the room screen.
inline std::string PlainRoomNotice(std::string_view text)
{
  if (text.size() < 5 || text.size() > 100 || text.front() < 'A' || text.front() > 'Z' ||
      text.find(' ') == text.npos || std::string_view(".!?").find(text.back()) == text.npos)
    return {};
  std::string letters;
  bool capital = false;
  for (size_t i = 0; i < text.size(); ++i)
  {
    const char c = text[i];
    if (c >= 'A' && c <= 'Z')
    {
      if (capital)
        return {};
      letters += char(c - 'A' + 'a');
      capital = true;
      continue;
    }
    capital = false;
    if (c >= 'a' && c <= 'z')
      letters += c;
    else if (std::string_view(" ,'-").find(c) == text.npos &&
             !(std::string_view(".!?").find(c) != text.npos && (i + 1 == text.size() || text[i + 1] == ' ')))
      return {};
  }
  for (auto excluded : {"orca", "yougame", "crossplay", "code", "http", "www", "token", "password"})
    if (letters.find(excluded) != letters.npos)
      return {};
  return std::string(text);
}

// A refused host always reads one line, also when YouGame's own words can't be shown.
inline constexpr const char* HostRefused = "The room couldn't be opened. Try again.";

// Local creates stay on the room screen. Holding B returns to the highlighted
// Create Room button. A here already edits seats and teams.
inline const char* HostRefusal(std::string_view reason)
{
  if (reason == "room_code_taken")
    return "Those letters are taken - hold B to go back.";
  if (reason == "room_host_disabled")
    return "Hosting is off right now - hold B to go back.";
  if (reason == "room_host_unavailable")
    return "This version can't host - hold B to go back.";
  if (reason == "account_required")
    return "Sign in to YouGame to host - hold B to go back.";
  if (reason == "missing_fingerprint")
    return "Couldn't check your game files - hold B to go back.";
  if (reason == "build_mismatch")
    return "Game versions don't match - hold B to go back.";
  if (reason == "update_required" || reason == "unsupported_version")
    return "Update your game to host - hold B to go back.";
  if (reason == "rate")
    return "Too many tries - wait a bit or hold B to go back.";
  if (reason == "busy")
    return "Hosting is busy - wait a bit or hold B to go back.";
  return "Couldn't open the lobby - hold B to go back.";
}

inline const char* RoomError(std::string_view reason)
{
  if (reason == "no_room")
    return "Room not found.";
  if (reason == "room_closed")
    return "The host left the room.";
  if (reason == "busy")
    return "Busy. Try again.";
  if (reason == "room_full")
    return "This room is full.";
  if (const auto* text = BuildRefusal(reason))
    return text;
  if (reason == "removed")
    return "Removed from the room.";
  if (reason == "rate")
    return "Too many tries. Wait a moment.";
  return "This room isn't available right now.";
}

// The UI follows exactly one search. Independent room generations must
// never equal a previous matchmaking ticket, including after leaving/retrying.
inline constexpr uint64_t RoomGeneration = uint64_t{1} << 63;
class RoomSearch
{
public:
  using Clock = std::chrono::steady_clock;

  // Without `any` only a code that starts with Y, as BO's own rooms never have one.
  bool Join(std::string_view code, bool any = false)
  {
    if (code.size() != 4 || (code.front() != 'Y' && (!any || RoomLetters.find(code.front()) == RoomLetters.npos)) ||
        code.find_first_not_of(RoomLetters, 1) != code.npos)
      return false;
    Close();
    Open(code, R"("room":")");
    return true;
  }

  bool Hosting() const { return !host_.empty(); }

  // Native retries a dropped socket itself. Keep only the confirmed id
  // for this BO membership in case that retry window runs out.
  void Confirm(std::string_view id)
  {
    if (!Hosting() || !wait_.generation ||
        (!room_id_.empty() && (!returning_ || room_id_ != id)) ||
        id.size() < 6 || id.size() > 12 ||
        id.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789") != id.npos)
      return;
    room_id_ = id;
    until_ = {};
    backoff_ = 0;
  }

  // A native member or changed rules invalidate even an offer in HELLO.
  // A later vacancy under the same code gets a fresh generation.
  void Mirror(std::string_view code, Clock::time_point now, std::string_view mode = "unranked",
              bool guest = false)
  {
    if (code.size() != 4 || code.find_first_not_of(RoomLetters) != code.npos)
    {
      if (Hosting())
        Close();
      return;
    }
    if (code != host_ || mode != mode_ || guest != guest_)
    {
      Close();
      host_ = code;
      mode_ = mode;
      guest_ = guest;
    }
    // Native already spent up to 20 seconds recovering its socket. Bound
    // the entire return here, including pending Finds and their busy waits.
    if (Expired(now))
    {
      wait_ = {};
      return;
    }
    // A host's normal game pings extend the same code. There is
    // no local expiry timer for that socket, even before the first ping.
    if (now < next_ || wait_.generation || (!guest_ && room_id_.empty() && now < create_after_))
      return;
    // A drop before the first ping suspends the four letters.
    returning_ = !room_id_.empty();
    if (returning_)
      Open(room_id_, R"("room":")");
    else
      Open(host_, guest ? R"("room":")" : R"("room_code":")");
  }

  bool Expired(Clock::time_point now) const
  {
    return until_ != Clock::time_point{} && now >= until_;
  }

  bool ShowTimeout(Clock::time_point now) const
  {
    return Expired(now) && now < until_ + std::chrono::seconds(5);
  }

  void Retry(Clock::time_point now, std::string_view reason = {}, int64_t retry_after_ms = 0)
  {
    if (returning_ && !guest_ && reason == "no_room")
    {
      room_id_.clear();
      until_ = {};
      backoff_ = 0;
    }
    else if (!room_id_.empty() && until_ == Clock::time_point{})
      until_ = now + std::chrono::seconds(45);
    wait_ = {};
    next_ = now + std::chrono::seconds(2 << backoff_);
    if ((reason == "busy" || reason == "rate") && retry_after_ms > 0)
    {
      const auto deadline = now + std::chrono::milliseconds(retry_after_ms);
      next_ = std::max(next_, deadline);
      // Leaving cancels the request, but changing letters or seats cannot
      // shorten a server delay on creates. Joins don't use this deadline.
      if (Hosting() && !guest_ && room_id_.empty())
        create_after_ = deadline;
    }
    if (backoff_ < 5)
      ++backoff_;
  }

  void Close()
  {
    host_.clear();
    room_id_.clear();
    returning_ = false;
    mode_ = "unranked";
    guest_ = false;
    wait_ = {};
    backoff_ = 0;
    next_ = {};
    until_ = {};
  }
  const SharedTarget& Wait() const { return wait_; }
  bool Matches(uint64_t generation) const
  {
    return generation && generation == wait_.generation;
  }

private:
  void Open(std::string_view code, std::string_view field)
  {
    for (const auto& route : routes)
    {
      if (mode_ != route.name)
        continue;
      auto json = route.Json();
      json.back() = ',';
      json += field;
      json += code;
      json += R"("})";
      // BO compares and displays its four letters even on a return.
      wait_ = {++generation_, Online::Matchmaking::Mode::Teams, route.seats,
               Hosting() ? host_ : std::string(code), std::move(json)};
      return;
    }
  }

  std::string host_, room_id_, mode_ = "unranked";
  bool guest_ = false, returning_ = false;
  Clock::time_point next_{}, until_{}, create_after_{};
  unsigned backoff_ = 0;
  uint64_t generation_ = RoomGeneration;
  SharedTarget wait_;
};
}  // namespace OmcKit::PPOM
